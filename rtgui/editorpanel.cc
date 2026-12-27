/*
 *  This file is part of RawTherapee.
 *
 *  Copyright (c) 2004-2010 Gabor Horvath <hgabor@rawtherapee.com>
 *  Copyright (c) 2010 Oliver Duis <www.oliverduis.de>
 *
 *  RawTherapee is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  RawTherapee is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with RawTherapee.  If not, see <https://www.gnu.org/licenses/>.
 */
#include "editorpanel.h"
#include "../rtengine/opentrace.h"
#include "shortcutdigit.h"
#include "editorvisibility.h"
#include "editactivity.h"
#include "workerpriority.h"
#include "exportfile.h"
#include <map>

#include "rtengine/edittrace.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <iterator>
#include <list>
#include <mutex>
#include <string>
#include <thread>

#ifdef _OPENMP
#include <omp.h>
#endif

#include "rtengine/array2D.h"
#include "rtengine/imagesource.h"
#include "rtengine/rawpipeline.h"
#include "rtengine/fullqualitytwin.h"
#include "rtengine/procparams.h"
#include "rtengine/iccstore.h"
#include "rtengine/previewquality.h"
#include "rtengine/profilerefresh.h"
#include "rtengine/memguard.h"
#include "rtengine/aidenoise.h"

namespace rtengine
{
// Defined in rtengine/improccoordinator.cc (declared in improccoordinator.h,
// which is too heavy to pull in here): a preview pass is running or queued.
bool isPreviewPassBusy(StagedImageProcessor* processor);
}
#include "batchqueue.h"
#include "batchqueueentry.h"
#include "soundman.h"
#include "rtimage.h"
#include "filecatalog.h"
#include "filepanel.h"
#include "filebrowserentry.h"
#include "filethumbnailbuttonset.h"
#include "guiutils.h"
#include "motion.h"
#include "options.h"
#include "dirbrowser.h"
#include "navigator.h"
#include "previewwindow.h"
#include "progressconnector.h"
#include "procparamchangers.h"
#include "placesbrowser.h"
#include "recentbrowser.h"
#include "dircleanupwindow.h"
#include "pathutils.h"
#include "cachemanager.h"
#include "rawloadactivity.h"
#include "thumbnail.h"
#include "autolookpreview.h"
#include "toolpanelcoord.h"
#include "clipboard.h"
#include "paramsedited.h"

#include "widgets/basic/popupbutton.h"
#include "windows/rtappchooserdialog.h"
#include "windows/rtwindow.h"
#include "mcp/mcpserver.h"

#ifdef _WIN32
#include "rtengine/leanwindows.h"
#include "rtengine/winutils.h"
#endif

using namespace rtengine::procparams;

using ScopeType = Options::ScopeType;

namespace
{

// 20px icons for the filmstrip action bar: MENU (16) reads too small on a
// large display, LARGE_TOOLBAR (24) crowds the strip.
Gtk::IconSize filmstripIconSize()
{
    static const Gtk::IconSize size = Gtk::IconSize::register_new("steep-filmstrip", 20, 20);
    return size;
}

// The rating palette's stars: a step under the other filmstrip icons.
Gtk::IconSize filmstripStarIconSize()
{
    static const Gtk::IconSize size = Gtk::IconSize::register_new("steep-filmstrip-star", 16, 16);
    return size;
}

static bool editorOpenLogEnabled()
{
    static const bool enabled = std::getenv("STEEP_FILESEL_LOG") != nullptr;
    return enabled;
}

static long long editorOpenDurationMs(
    const std::chrono::steady_clock::time_point& from,
    const std::chrono::steady_clock::time_point& to)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
}

static double previewScaleFromFullSize(
    const Glib::RefPtr<Gdk::Pixbuf>& pixbuf,
    int fullW,
    int fullH,
    double fallbackScale)
{
    if (!pixbuf || pixbuf->get_width() <= 0 || pixbuf->get_height() <= 0 || fullW <= 0 || fullH <= 0) {
        return fallbackScale > 0.0 ? fallbackScale : 1.0;
    }

    const double scaleW = static_cast<double>(fullW) / static_cast<double>(pixbuf->get_width());
    const double scaleH = static_cast<double>(fullH) / static_cast<double>(pixbuf->get_height());
    const double scale = std::max(scaleW, scaleH);
    return scale > 0.0 ? scale : (fallbackScale > 0.0 ? fallbackScale : 1.0);
}

constexpr unsigned int kEditorDirSyncAfterOpenDelayMs = 1250;
constexpr unsigned int kEditorDirSyncAfterRealizeDelayMs = 500;
constexpr unsigned int kEditorDirSyncAfterAspectDelayMs = 500;
constexpr int kEditorDirSyncForegroundQuietMs = 2000;
constexpr unsigned int kEditorDirSyncQuietRetryMs = 250;
constexpr unsigned int kEditorPhaseBDelayMs = 50;
constexpr unsigned int kFilmstripEditIntervalMs = 100;

bool refineRawOnOpen(Thumbnail* tmb)
{
    return tmb && tmb->getType() == FT_Raw && App::get().options().prevdemo == PD_Sidecar;
}

// Upper bound on how long the detail crop stays disabled when the engine's
// first preview frame never arrives (see EditorPanel::enableDeferredCropWindow).
constexpr unsigned int kEditorCropEnableFallbackMs = 450;
// The before/after pane's rebuild only needs to get off the phase-B stack, not
// to wait anything out. Scrubbing is already covered without a long delay here:
// this timer is session-guarded, and close() cancels an in-flight load on every
// switch, which drops it out of the RawLoadGate wait before it decodes.
constexpr unsigned int kBeforePaneRebuildDelayMs = 20;
// Poll cadence and bound for holding the before pane's pipeline back until
// the edited image has its first frame. Bounded on purpose: an unbounded
// wait here would strand the pane empty forever if that frame never lands.
constexpr unsigned int kBeforePaneAttachPollMs = 15;
constexpr int kBeforePaneAttachMaxPolls = 60;
constexpr int kEditorPhaseBRawForegroundQuietMs = 40;
constexpr unsigned int kEditorHighDetailDelayMs = 250;
constexpr unsigned int kEditorOpenHighDetailDelayMs = 35;

static void editorOpenLog(const char* fmt, ...)
{
    static std::mutex logMu;
    std::lock_guard<std::mutex> lk(logMu);
    static FILE* f = nullptr;
    if (!f) {
        f = rtengine::openSelectionTrace();
    }
    if (!f) {
        return;
    }

    using clk = std::chrono::steady_clock;
    static auto base = clk::now();
    const long long tms = editorOpenDurationMs(base, clk::now());
    std::fprintf(f, "[t=%lldms] ", tms);
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(f, fmt, ap);
    va_end(ap);
    std::fflush(f);
}

static void lowerEditorCleanupThreadPriority()
{
    steep::setWorkerPriority(steep::WorkerPriority::Background);
}

enum class SaveRequest { Profile, Render, ProfileAndRender, ChangedOnClose };

class EditorCleanupExecutor final
{
public:
    static EditorCleanupExecutor& instance()
    {
        static EditorCleanupExecutor* executor = new EditorCleanupExecutor();
        return *executor;
    }

    void enqueue(std::function<void()> work)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.push_back(std::move(work));
            rtengine::MemGuard::setCountGauge("editorCleanupQueue", static_cast<long long>(queue_.size()));
        }
        ready_.notify_one();
    }

    // The writer reads the current thumbnail under its own lock. A request
    // that arrives after dequeue must schedule a new pass, even if a write
    // of this same thumbnail is in progress.
    void save(Thumbnail* thm, SaveRequest request)
    {
        const bool profile = request != SaveRequest::Render;
        const bool render = request != SaveRequest::Profile;
        const bool confirmed = request == SaveRequest::ChangedOnClose;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (deleting_.count(thm->getFileName().raw())) {
                return;
            }
            const auto it = pending_.find(thm);
            if (it != pending_.end()) {
                Save& job = *it->second;
                job.profile |= profile;
                job.render |= render;
                job.sourceConfirmed |= confirmed;
                return;
            }

            writes_.push_back({thm, thm->getFileName(), profile, render, confirmed});
            pending_.emplace(thm, std::prev(writes_.end()));
            thm->increaseRef();
            updateSaveGauge();
        }
        savesReady_.notify_one();
    }

    bool savesPending()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return writing_ || !writes_.empty();
    }

    void prepareDeletion(const std::vector<Glib::ustring>& files)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& file : files) {
                deleting_.insert(file.raw());
            }
        }
        // A retry cannot slip in between draining and unlinking the source.
        drain();
    }

    void finishDeletion(const Glib::ustring& file, bool removed)
    {
        std::vector<Thumbnail*> release;
        if (removed) {
            std::lock_guard<std::mutex> lock(failureMutex_);
            for (auto it = failed_.begin(); it != failed_.end();) {
                if (it->second == file) {
                    release.push_back(it->first);
                    it = failed_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (auto* thm : release) {
            thm->decreaseRef();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        deleting_.erase(file.raw());
    }

    void waitFor(Thumbnail* thm, bool changingName)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        const auto it = pending_.find(thm);
        if (it != pending_.end()) {
            writes_.splice(writes_.begin(), writes_, it->second);
        }
        // For destructive moves also let old processors release file handles.
        // Neither case needs to drain a folder of unrelated sidecar writes.
        idle_.wait(lock, [this, thm, changingName]() {
            return writing_ != thm && pending_.count(thm) == 0
                && (!changingName || (queue_.empty() && !working_));
        });
    }

    // Hold a reference only for failed writes. A retry reads the thumbnail's
    // latest revision, never the snapshot from a previous editor session.
    void recordSave(Thumbnail* thm)
    {
        bool release = false;
        {
            std::lock_guard<std::mutex> lock(failureMutex_);
            if (thm->profileErrors()) {
                const auto inserted = failed_.emplace(thm, thm->getFileName());
                if (inserted.second) {
                    thm->increaseRef();
                } else {
                    inserted.first->second = thm->getFileName();
                }
            } else {
                release = failed_.erase(thm) != 0;
            }
        }
        if (release) {
            thm->decreaseRef();
        }
    }

    int firstFailure(Glib::ustring& name)
    {
        std::lock_guard<std::mutex> lock(failureMutex_);
        for (const auto& pair : failed_) {
            if (const int errors = pair.first->profileErrors()) {
                name = Glib::path_get_basename(pair.second);
                return errors;
            }
        }
        return 0;
    }

    void retryFirst(Thumbnail* current)
    {
        Thumbnail* retry = nullptr;
        {
            std::lock_guard<std::mutex> lock(failureMutex_);
            for (const auto& pair : failed_) {
                if (pair.first->profileErrors()) {
                    if (pair.first != current) {
                        retry = pair.first;
                        retry->increaseRef();
                    }
                    break;
                }
            }
        }
        if (retry) {
            queueThumbnailParamsFlush(retry);
            retry->decreaseRef();
        }
    }

    // Blocks until every queued job has finished. Called before process exit
    // so a deferred sidecar/cache write cannot be torn by the shutdown.
    void drain()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        idle_.wait(lock, [this]() {
            return queue_.empty() && !working_ && writes_.empty() && !writing_;
        });
    }

private:
    struct Save {
        Thumbnail* thumbnail;
        Glib::ustring file;
        bool profile;
        bool render;
        bool sourceConfirmed;
    };

    EditorCleanupExecutor()
    {
        std::thread([this]() { run(); }).detach();
        std::thread([this]() { runSaves(); }).detach();
    }

    void updateSaveGauge() const
    {
        rtengine::MemGuard::setCountGauge("editorSaveQueue", static_cast<long long>(writes_.size()) + (writing_ ? 1 : 0));
    }

    // One serial writer keeps PP3/cache/XMP ordering independent of potentially
    // long stopProcessing() calls. Slow drives cannot hold up RAW reclamation.
    void runSaves()
    {
        lowerEditorCleanupThreadPriority();
#ifdef _OPENMP
        omp_set_num_threads(1);
#endif
        while (true) {
            Save job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                savesReady_.wait(lock, [this]() { return !writes_.empty(); });
                job = std::move(writes_.front());
                writes_.pop_front();
                writing_ = job.thumbnail;
                pending_.erase(writing_);
                updateSaveGauge();
            }

            Thumbnail* const thm = job.thumbnail;
            // close() has already verified the source. Other profile writes
            // must still guard against a deleted photo, off the GUI thread.
            if (!job.profile || job.sourceConfirmed || Glib::file_test(job.file, Glib::FILE_TEST_EXISTS)) {
                if (job.profile) {
                    thm->flushProcParamsToDisk();
                    recordSave(thm);
                }
                if (job.render) {
                    thm->persistEditorRender();
                }
                if (job.profile && job.render && editorOpenLogEnabled()) {
                    editorOpenLog("[saveAsync] flushed file=%s\n", job.file.c_str());
                }
            } else if (editorOpenLogEnabled()) {
                editorOpenLog("[saveAsync] file gone file=%s\n", job.file.c_str());
            }
            thm->decreaseRef();

            {
                std::lock_guard<std::mutex> lock(mutex_);
                writing_ = nullptr;
                updateSaveGauge();
            }
            idle_.notify_all();
        }
    }

    void run()
    {
        lowerEditorCleanupThreadPriority();
#ifdef _OPENMP
        // This worker lives for the whole session; cap the OpenMP team (and
        // its per-thread scratch memory) it keeps, as the other executors do.
        omp_set_num_threads(4);
#endif
        while (true) {
            std::function<void()> work;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                ready_.wait(lock, [this]() { return !queue_.empty(); });
                work = std::move(queue_.front());
                queue_.pop_front();
                working_ = true;
                rtengine::MemGuard::setCountGauge("editorCleanupQueue", static_cast<long long>(queue_.size()) + 1);
            }
            work();
            // Captured image/cache owners must be released before drain returns.
            work = {};
            {
                std::lock_guard<std::mutex> lock(mutex_);
                working_ = false;
                rtengine::MemGuard::setCountGauge("editorCleanupQueue", static_cast<long long>(queue_.size()));
            }
            idle_.notify_all();
        }
    }

    std::mutex mutex_;
    std::condition_variable ready_;
    std::condition_variable idle_;
    std::deque<std::function<void()>> queue_;
    bool working_ = false;
    std::condition_variable savesReady_;
    std::list<Save> writes_;
    std::map<Thumbnail*, std::list<Save>::iterator> pending_;
    Thumbnail* writing_ = nullptr;
    std::unordered_set<std::string> deleting_;
    std::mutex failureMutex_;
    std::map<Thumbnail*, Glib::ustring> failed_;
};

// Prepares rtengine::FullQualityTwin instances: a second decode of the photo
// just opened, demosaiced at full quality while the editor shows its fast
// first frame, so the settled frame does not need a demosaic of its own. One
// persistent thread, because MinGW's libgomp keeps a worker team alive for
// every thread that ever ran a parallel region (see loadAuxiliaryInitialImage).
class FullQualityTwinExecutor final
{
public:
    static FullQualityTwinExecutor& instance()
    {
        static FullQualityTwinExecutor* executor = new FullQualityTwinExecutor();
        return *executor;
    }

    // Newest request wins: anything still queued belongs to a photo the
    // editor has already left. Takes over one reference to thm.
    void submit(const Glib::ustring& fname, Thumbnail* thm, const std::shared_ptr<rtengine::FullQualityTwin>& twin)
    {
        Job superseded;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            superseded = std::move(pending_);
            pending_ = Job{fname, thm, twin};
        }
        finish(superseded, nullptr);
        ready_.notify_one();
    }

private:
    struct Job {
        Glib::ustring fname;
        Thumbnail* thm = nullptr;
        std::shared_ptr<rtengine::FullQualityTwin> twin;
    };

    FullQualityTwinExecutor()
    {
        std::thread([this]() { run(); }).detach();
    }

    static void finish(Job& job, rtengine::InitialImage* img)
    {
        if (job.thm) {
            job.thm->decreaseRef();
            job.thm = nullptr;
        }
        if (job.twin) {
            job.twin->deliver(img);
            job.twin.reset();
        } else if (img) {
            img->decreaseRef();
        }
    }

    void run()
    {
        while (true) {
            Job job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                ready_.wait(lock, [this]() { return static_cast<bool>(pending_.twin); });
                job = std::move(pending_);
                pending_ = Job{};
            }

            const auto& abandoned = job.twin->abandonedFlag();
            if (abandoned->load()) {
                finish(job, nullptr);
                continue;
            }

            // The photo's own profile, read here rather than on the GUI
            // thread: a thumbnail render can hold its lock for a while.
            const rtengine::procparams::ProcParams params = job.thm->getProcParamsCopy();

            job.twin->setStage(rtengine::FullQualityTwin::Stage::Decoding);
            int errorCode = 0;
            // The decode is the longest part of the twin (2.1 s of a 26 MP
            // RAF's 3.2 s on one thread). This thread is persistent, so its
            // team is not leaked; half the raw-stage width, because the
            // editor's first pass is running at the same time.
#ifdef _OPENMP
            const int decodeThreads = std::max(1, rtengine::rawStageThreadCount(omp_get_num_procs()) / 2);
#else
            const int decodeThreads = 1;
#endif
            rtengine::InitialImage* img = FilePanel::loadAuxiliaryInitialImage(job.fname, true, &errorCode, abandoned, decodeThreads);
            if (!img || errorCode || abandoned->load()) {
                if (img) {
                    img->decreaseRef();
                }
                finish(job, nullptr);
                continue;
            }

            // Hold the demosaic until the editor's fast first frame is out.
            if (!job.twin->waitForPrecomputeRelease(2500)) {
                img->decreaseRef();
                finish(job, nullptr);
                continue;
            }
            job.twin->setStage(rtengine::FullQualityTwin::Stage::Precomputing);
#ifdef _OPENMP
            // Preprocess and demosaic at the editor's own raw-stage width.
            omp_set_num_threads(rtengine::rawStageThreadCount(omp_get_num_procs()));
#endif
            const auto start = std::chrono::steady_clock::now();
            if (!rtengine::RawPipeline::precompute(*img->getImageSource(), params, abandoned.get())) {
                img->decreaseRef();
                img = nullptr;
            }
            if (editorOpenLogEnabled()) editorOpenLog("[editorOpen] full-quality twin ready=%d duration=%lldms file=%s\n",
                static_cast<int>(img != nullptr),
                editorOpenDurationMs(start, std::chrono::steady_clock::now()),
                job.fname.c_str());
            finish(job, img);
        }
    }

    std::mutex mutex_;
    std::condition_variable ready_;
    Job pending_;
};

static void detachEditorProcessorListeners(rtengine::StagedImageProcessor* proc)
{
    if (!proc) {
        return;
    }

    proc->setProgressListener(nullptr);
    proc->setPreviewImageListener(nullptr);
    proc->setHistogramListener(nullptr);
    proc->setAutoExpListener(nullptr);
    proc->setAutoCamListener(nullptr);
    proc->setAutoBlackListener(nullptr);
    proc->setAutoBlackxListener(nullptr);
    proc->setFlatFieldAutoClipListener(nullptr);
    proc->setFrameCountListener(nullptr);
    proc->setBayerAutoContrastListener(nullptr);
    proc->setXtransAutoContrastListener(nullptr);
    proc->setpdSharpenAutoContrastListener(nullptr);
    proc->setpdSharpenAutoRadiusListener(nullptr);
    proc->setAutoBWListener(nullptr);
    proc->setAutoWBListener(nullptr);
    proc->setAutoColorTonListener(nullptr);
    proc->setAutoprimListener(nullptr);
    proc->setCompgamutListener(nullptr);
    proc->setAutoChromaListener(nullptr);
    proc->setRetinexListener(nullptr);
    proc->setWaveletListener(nullptr);
    proc->setImageTypeListener(nullptr);
    proc->setLocallabListener(nullptr);
    proc->setFilmNegListener(nullptr);
}

#define EDITOR_OPEN_LOG(...) \
    do { \
        if (editorOpenLogEnabled()) { \
            editorOpenLog(__VA_ARGS__); \
        } \
    } while (false)

static int editorToolPanelWidth()
{
    // ToolPanelWidth is persisted in GTK logical pixels.  Do not run it
    // through RTScalable again or the overlay sidebar becomes oversized on
    // high-DPI Windows displays.
    constexpr int minWidth = 300;
    constexpr int maxWidth = 340;
    return std::min(std::max(App::get().options().toolPanelWidth, minWidth), maxWidth);
}

static int editorToolPanelInsetWidth()
{
    return editorToolPanelWidth();
}

static int editorToolPanelContentWidth()
{
    // Leave logical-pixel room for the vertical scrollbar/gutter inside the
    // fixed overlay panel so edit controls do not disappear under the edge.
    constexpr int scrollbarGutter = 18;
    return std::max(180, editorToolPanelWidth() - scrollbarGutter);
}

// Box that caps its natural width so overlay children don't expand endlessly
class FixedWidthBox : public Gtk::Box {
public:
    explicit FixedWidthBox(int width) : fixedWidth_(width) {
        set_orientation(Gtk::ORIENTATION_VERTICAL);
        set_size_request(fixedWidth_, -1);
        set_hexpand(false);
    }
    void get_preferred_width_vfunc(int& minimum_width, int& natural_width) const override {
        Gtk::Box::get_preferred_width_vfunc(minimum_width, natural_width);
        minimum_width = std::min(minimum_width, fixedWidth_);
        natural_width = fixedWidth_;
    }
private:
    int fixedWidth_;
};

void setprogressStrUI(double val, const Glib::ustring str, MyProgressBar* pProgress)
{
    if (!str.empty()) {
        const Glib::ustring text = M(str);
        if (pProgress->get_text() != text) {
            pProgress->set_text(text);
        }
    }

    if (val >= 0.0 && pProgress->get_fraction() != val) {
        pProgress->set_fraction(val);
    }

    // Show when there's active progress, hide when done (fraction <= 0 or >= 1)
    const double frac = pProgress->get_fraction();
    const bool shouldShow = frac > 0.0 && frac < 1.0;
    if (shouldShow) {
        if (!pProgress->get_visible()) {
            pProgress->show();
        }
    } else if (pProgress->get_visible()) {
        pProgress->hide();
    }
}

std::string editorAlbumPathKey(const std::string& path)
{
    std::string key = Glib::ustring(path).casefold().raw();
    std::replace(key.begin(), key.end(), '\\', '/');

    return key;
}

#if !defined(__APPLE__) && !defined(_WIN32) // monitor profile not supported on apple; Windows avoids GTK root-window probing during startup
bool find_default_monitor_profile (GdkWindow *rootwin, Glib::ustring &defprof, Glib::ustring &defprofname)
{
    // taken from geeqie (image.c) and adapted
    // Originally licensed as GPL v2+, with the following copyright:
    // * Copyright (C) 2006 John Ellis
    // * Copyright (C) 2008 - 2016 The Geeqie Team
    //
    guchar *prof = nullptr;
    gint proflen;
    GdkAtom type = GDK_NONE;
    gint format = 0;

    if (gdk_property_get (rootwin, gdk_atom_intern ("_ICC_PROFILE", FALSE), GDK_NONE, 0, 64 * 1024 * 1024, FALSE, &type, &format, &proflen, &prof) && proflen > 0) {
        cmsHPROFILE p = cmsOpenProfileFromMem (prof, proflen);

        if (p) {
            defprofname = "from GDK";
            defprof = Glib::build_filename (Options::rtdir, "GDK_ICC_PROFILE.icc");

            if (cmsSaveProfileToFile (p, defprof.c_str())) {
                cmsCloseProfile (p);

                if (prof) {
                    g_free (prof);
                }

                defprof = Glib::ustring ("file:") + defprof;
                return true;
            }
        }
    }

    if (prof) {
        g_free (prof);
    }

    return false;
}
#endif

bool hasUserOnlyPermission(const Glib::ustring &dirname)
{
#if defined(__linux__) || defined(__APPLE__)
    const Glib::RefPtr<Gio::File> file = Gio::File::create_for_path(dirname);
    const Glib::RefPtr<Gio::FileInfo> file_info = file->query_info("owner::user,unix::mode");

    if (!file_info) {
        return false;
    }

    const Glib::ustring owner = file_info->get_attribute_string("owner::user");
    const guint32 mode = file_info->get_attribute_uint32("unix::mode");

    return (mode & 0777) == 0700 && owner == Glib::get_user_name();
#elif defined(_WIN32)
    const Glib::RefPtr<Gio::File> file = Gio::File::create_for_path(dirname);
    const Glib::RefPtr<Gio::FileInfo> file_info = file->query_info("owner::user");
    if (!file_info) {
        return false;
    }

    // Current user must be the owner.
    const Glib::ustring user_name = Glib::get_user_name();
    const Glib::ustring owner = file_info->get_attribute_string("owner::user");
    if (user_name != owner) {
        return false;
    }

    // Get security descriptor and discretionary access control list.
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sec_desc_raw_ptr = nullptr;
    auto win_error = GetNamedSecurityInfo(
        dirname.c_str(),
        SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION,
        nullptr,
        nullptr,
        &dacl,
        nullptr,
        &sec_desc_raw_ptr
    );
    const WinLocalPtr<PSECURITY_DESCRIPTOR> sec_desc_ptr(sec_desc_raw_ptr);
    if (win_error != ERROR_SUCCESS) {
        return false;
    }

    // Must not inherit permissions.
    SECURITY_DESCRIPTOR_CONTROL sec_desc_control;
    DWORD revision;
    if (!(
        GetSecurityDescriptorControl(sec_desc_ptr, &sec_desc_control, &revision)
        && sec_desc_control & SE_DACL_PROTECTED
    )) {
        return false;
    }

    // Check that there is one entry allowing full access.
    ULONG acl_entry_count;
    PEXPLICIT_ACCESS acl_entry_list_raw = nullptr;
    win_error = GetExplicitEntriesFromAcl(dacl, &acl_entry_count, &acl_entry_list_raw);
    const WinLocalPtr<PEXPLICIT_ACCESS> acl_entry_list(acl_entry_list_raw);
    if (win_error != ERROR_SUCCESS || acl_entry_count != 1) {
        return false;
    }
    const EXPLICIT_ACCESS &ace = acl_entry_list[0];
    if (
        ace.grfAccessMode != GRANT_ACCESS
        || (ace.grfAccessPermissions & FILE_ALL_ACCESS) != FILE_ALL_ACCESS
        || ace.Trustee.TrusteeForm != TRUSTEE_IS_SID // Should already be SID, but double check.
    ) {
        return false;
    }

    // ACE must be for the current user.
    HANDLE process_token_raw;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_READ, &process_token_raw)) {
        return false;
    }
    const WinHandle process_token(process_token_raw);
    DWORD actual_token_info_size = 0;
    GetTokenInformation(process_token, TokenUser, nullptr, 0, &actual_token_info_size);
    if (!actual_token_info_size) {
        return false;
    }
    const WinHeapPtr<PTOKEN_USER> user_token_ptr(actual_token_info_size);
    if (!user_token_ptr || !GetTokenInformation(
        process_token,
        TokenUser,
        user_token_ptr,
        actual_token_info_size,
        &actual_token_info_size
    )) {
        return false;
    }
    return EqualSid(ace.Trustee.ptstrName, user_token_ptr->User.Sid);
#endif
    return false;
}

/**
 * Sets read and write permissions, and optionally the execute permission, for
 * the user and no permissions for others.
 */
void setUserOnlyPermission(const Glib::RefPtr<Gio::File> file, bool execute)
{
#if defined(__linux__) || defined(__APPLE__)
    const Glib::RefPtr<Gio::FileInfo> file_info = file->query_info("unix::mode");
    if (!file_info) {
        return;
    }

    guint32 mode = file_info->get_attribute_uint32("unix::mode");
    mode = (mode & ~0777) | (execute ? 0700 : 0600);
    try {
        file->set_attribute_uint32("unix::mode", mode, Gio::FILE_QUERY_INFO_NONE);
    } catch (Gio::Error &) {
    }
#elif defined(_WIN32)
    // Get the current user's SID.
    HANDLE process_token_raw;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_READ, &process_token_raw)) {
        return;
    }
    const WinHandle process_token(process_token_raw);
    DWORD actual_token_info_size = 0;
    GetTokenInformation(process_token, TokenUser, nullptr, 0, &actual_token_info_size);
    if (!actual_token_info_size) {
        return;
    }
    const WinHeapPtr<PTOKEN_USER> user_token_ptr(actual_token_info_size);
    if (!user_token_ptr || !GetTokenInformation(
        process_token,
        TokenUser,
        user_token_ptr,
        actual_token_info_size,
        &actual_token_info_size
    )) {
        return;
    }
    const PSID user_sid = user_token_ptr->User.Sid;

    // Get a handle to the file.
    const Glib::ustring filename = file->get_path();
    const HANDLE file_handle_raw = CreateFile(
        filename.c_str(),
        READ_CONTROL | WRITE_DAC,
        0,
        nullptr,
        OPEN_EXISTING,
        execute ? FILE_FLAG_BACKUP_SEMANTICS : FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (file_handle_raw == INVALID_HANDLE_VALUE) {
        return;
    }
    const WinHandle file_handle(file_handle_raw);

    // Create the user-only permission and set it.
    EXPLICIT_ACCESS ea = {
        .grfAccessPermissions = FILE_ALL_ACCESS,
        .grfAccessMode = GRANT_ACCESS,
        .grfInheritance = NO_INHERITANCE,
        .Trustee = {},
    };
    BuildTrusteeWithSid(&(ea.Trustee), user_sid);
    PACL new_dacl_raw = nullptr;
    auto win_error = SetEntriesInAcl(1, &ea, nullptr, &new_dacl_raw);
    if (win_error != ERROR_SUCCESS) {
        return;
    }
    const WinLocalPtr<PACL> new_dacl(new_dacl_raw);
    SetSecurityInfo(
        file_handle,
        SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
        nullptr,
        nullptr,
        new_dacl,
        nullptr
    );
#endif
}

/**
 * Gets the path to the temp directory, creating it if necessary.
 */
Glib::ustring getTmpDirectory()
{
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
    static Glib::ustring recent_dir = "";
    const Glib::ustring tmp_dir_root = Glib::get_tmp_dir();
    const Glib::ustring subdir_base =
        Glib::ustring::compose("rawtherapee-%1", Glib::get_user_name());
    Glib::ustring dir = Glib::build_filename(tmp_dir_root, subdir_base);

    // Returns true if the directory doesn't exist or has the right permissions.
    auto is_usable_dir = [](const Glib::ustring &dir_path) {
        return !Glib::file_test(dir_path, Glib::FILE_TEST_EXISTS) || (Glib::file_test(dir_path, Glib::FILE_TEST_IS_DIR) && hasUserOnlyPermission(dir_path));
    };

    if (!(is_usable_dir(dir) || recent_dir.empty())) {
        // Try to reuse the random suffix directory.
        dir = recent_dir;
    }

    if (!is_usable_dir(dir)) {
        // Create new directory with random suffix.
        gchar *const rand_dir = g_dir_make_tmp((subdir_base + "-XXXXXX").c_str(), nullptr);
        if (!rand_dir) {
            return tmp_dir_root;
        }
        dir = recent_dir = rand_dir;
        g_free(rand_dir);
        Glib::RefPtr<Gio::File> file = Gio::File::create_for_path(dir);
        setUserOnlyPermission(file, true);
    } else if (!Glib::file_test(dir, Glib::FILE_TEST_EXISTS)) {
        // Create the directory.
        Glib::RefPtr<Gio::File> file = Gio::File::create_for_path(dir);
        bool dir_created = file->make_directory();
        if (!dir_created) {
            return tmp_dir_root;
        }
        setUserOnlyPermission(file, true);
    }

    return dir;
#else
    return Glib::get_tmp_dir();
#endif
}
}

class EditorPanel::ColorManagementToolbar
{
private:
    MyComboBoxText profileBox;
    PopUpButton intentBox;
    Gtk::ToggleButton softProof;
    Gtk::ToggleButton spGamutCheck;
    sigc::connection profileConn, intentConn, softproofConn;
    Glib::ustring defprof;

    rtengine::StagedImageProcessor* const& processor;

private:
    void prepareProfileBox ()
    {
        profileBox.setPreferredWidth (70, 200);
        setExpandAlignProperties (&profileBox, false, false, Gtk::ALIGN_CENTER, Gtk::ALIGN_FILL);

        profileBox.append (M ("PREFERENCES_PROFILE_NONE"));
        Glib::ustring defprofname;

#if defined(__linux__)
        if (find_default_monitor_profile (profileBox.get_root_window()->gobj(), defprof, defprofname)) {
            profileBox.append (M ("MONITOR_PROFILE_SYSTEM") + " (" + defprofname + ")");

            if (App::get().options().rtSettings.autoMonitorProfile) {
                rtengine::ICCStore::getInstance()->setDefaultMonitorProfileName (defprof);
                profileBox.set_active (1);
            } else {
                profileBox.set_active (0);
            }
        } else {
            profileBox.set_active (0);
        }
#else
        profileBox.set_active (0);
#endif

        const std::vector<Glib::ustring> profiles = rtengine::ICCStore::getInstance()->getProfiles (rtengine::ICCStore::ProfileType::MONITOR);

        for (const auto& profile : profiles) {
            profileBox.append (profile);
        }

        profileBox.set_tooltip_text (profileBox.get_active_text ());
    }

    void prepareIntentBox ()
    {
        // same order as the enum
        intentBox.addEntry ("intent-perceptual", M ("PREFERENCES_INTENT_PERCEPTUAL"));
        intentBox.addEntry ("intent-relative", M ("PREFERENCES_INTENT_RELATIVE"));
        intentBox.addEntry ("intent-absolute", M ("PREFERENCES_INTENT_ABSOLUTE"));
        setExpandAlignProperties (intentBox.buttonGroup, false, false, Gtk::ALIGN_CENTER, Gtk::ALIGN_FILL);

        intentBox.setSelected (1);
        intentBox.show ();
    }

    void prepareSoftProofingBox ()
    {
        Gtk::Image *softProofImage = Gtk::manage (new RTImage ("gamut-softproof", Gtk::ICON_SIZE_LARGE_TOOLBAR));
        softProofImage->set_padding (0, 0);
        softProof.add (*softProofImage);
        softProof.set_relief (Gtk::RELIEF_NONE);
        softProof.set_tooltip_markup (M ("SOFTPROOF_TOOLTIP"));

        softProof.set_active (false);
        softProof.show ();

        Gtk::Image *spGamutCheckImage = Gtk::manage (new RTImage ("gamut-warning", Gtk::ICON_SIZE_LARGE_TOOLBAR));
        spGamutCheckImage->set_padding (0, 0);
        spGamutCheck.add (*spGamutCheckImage);
        spGamutCheck.set_relief (Gtk::RELIEF_NONE);
        spGamutCheck.set_tooltip_markup (M ("SOFTPROOF_GAMUTCHECK_TOOLTIP"));

        spGamutCheck.set_active (false);
        spGamutCheck.set_sensitive (true);
        spGamutCheck.show ();
    }

    void profileBoxChanged ()
    {
        updateParameters ();
    }

    void intentBoxChanged (int)
    {
        updateParameters ();
    }

    void softProofToggled ()
    {
        updateSoftProofParameters ();
    }

    void spGamutCheckToggled ()
    {
        updateSoftProofParameters ();
    }

    void updateParameters (bool noEvent = false)
    {
        ConnectionBlocker profileBlocker (profileConn);
        ConnectionBlocker intentBlocker (intentConn);

        Glib::ustring profile;
        const auto& options = App::get().options();

        if (!defprof.empty() && profileBox.get_active_row_number () == 1) {
            profile = defprof;

            if (profile.empty ()) {
                profile = options.rtSettings.monitorProfile;
            }

            if (profile.empty ()) {
                profile = "sRGB IEC61966-2.1";
            }
        } else if (profileBox.get_active_row_number () > 0) {
            profile = profileBox.get_active_text ();
        }

        if (profileBox.get_active_row_number () == 0) {

            profile.clear ();

            intentBox.set_sensitive (false);
            intentBox.setSelected (1);
            softProof.set_sensitive (false);
            spGamutCheck.set_sensitive (false);

            profileBox.set_tooltip_text ("");

        } else {
            const uint8_t supportedIntents = rtengine::ICCStore::getInstance()->getProofIntents (profile);
            const bool supportsRelativeColorimetric = supportedIntents & 1 << INTENT_RELATIVE_COLORIMETRIC;
            const bool supportsPerceptual = supportedIntents & 1 << INTENT_PERCEPTUAL;
            const bool supportsAbsoluteColorimetric = supportedIntents & 1 << INTENT_ABSOLUTE_COLORIMETRIC;

            if (supportsPerceptual || supportsRelativeColorimetric || supportsAbsoluteColorimetric) {
                intentBox.set_sensitive (true);
                intentBox.setItemSensitivity (0, supportsPerceptual);
                intentBox.setItemSensitivity (1, supportsRelativeColorimetric);
                intentBox.setItemSensitivity (2, supportsAbsoluteColorimetric);
                softProof.set_sensitive (true);
                spGamutCheck.set_sensitive (true);
            } else {
                intentBox.setItemSensitivity (0, true);
                intentBox.setItemSensitivity (1, true);
                intentBox.setItemSensitivity (2, true);
                intentBox.set_sensitive (false);
                intentBox.setSelected (1);
                softProof.set_sensitive (false);
                spGamutCheck.set_sensitive (true);
            }

            profileBox.set_tooltip_text (profileBox.get_active_text ());
        }
        rtengine::RenderingIntent intent;

        switch (intentBox.getSelected ()) {
            default:
            case 0:
                intent = rtengine::RI_PERCEPTUAL;
                break;

            case 1:
                intent = rtengine::RI_RELATIVE;
                break;

            case 2:
                intent = rtengine::RI_ABSOLUTE;
                break;
        }

        if (!processor) {
            return;
        }

        if (!noEvent) {
            processor->beginUpdateParams ();
        }

        processor->setMonitorProfile (profile, intent);
        processor->setSoftProofing (softProof.get_sensitive() && softProof.get_active(), spGamutCheck.get_sensitive() && spGamutCheck.get_active());

        if (!noEvent) {
            processor->endUpdateParams (rtengine::EvMonitorTransform);
        }
    }

    void updateSoftProofParameters (bool noEvent = false)
    {
        softProof.set_sensitive (profileBox.get_active_row_number () > 0);
        spGamutCheck.set_sensitive(profileBox.get_active_row_number () > 0);

        if (profileBox.get_active_row_number () > 0) {

            if (processor) {
                if (!noEvent) {
                    processor->beginUpdateParams ();
                }

                processor->setSoftProofing (softProof.get_sensitive() && softProof.get_active(), spGamutCheck.get_active());

                if (!noEvent) {
                    processor->endUpdateParams (rtengine::EvMonitorTransform);
                }
            }
        }
    }

public:
    explicit ColorManagementToolbar (rtengine::StagedImageProcessor* const& ipc) :
        intentBox (Glib::ustring (), true),
        processor (ipc)
    {
        prepareProfileBox ();
        prepareIntentBox ();
        prepareSoftProofingBox ();

        reset ();

        softproofConn = softProof.signal_toggled().connect (sigc::mem_fun (this, &ColorManagementToolbar::softProofToggled));
        spGamutCheck.signal_toggled().connect (sigc::mem_fun (this, &ColorManagementToolbar::spGamutCheckToggled));
        profileConn = profileBox.signal_changed ().connect (sigc::mem_fun (this, &ColorManagementToolbar::profileBoxChanged));
        intentConn = intentBox.signal_changed ().connect (sigc::mem_fun (this, &ColorManagementToolbar::intentBoxChanged));
    }

    void pack_right_in (Gtk::Grid* grid)
    {
        grid->attach_next_to (profileBox, Gtk::POS_RIGHT, 1, 1);
        grid->attach_next_to (*intentBox.buttonGroup, Gtk::POS_RIGHT, 1, 1);
        grid->attach_next_to (softProof, Gtk::POS_RIGHT, 1, 1);
        grid->attach_next_to (spGamutCheck, Gtk::POS_RIGHT, 1, 1);
    }

    void updateProcessor()
    {
        if (processor) {
            updateParameters (true);
        }
    }

    void reset ()
    {
        const auto& options = App::get().options();

        ConnectionBlocker intentBlocker (intentConn);
        ConnectionBlocker profileBlocker (profileConn);

        if (!defprof.empty() && options.rtSettings.autoMonitorProfile) {
            profileBox.set_active (1);
        } else {
            setActiveTextOrIndex (profileBox, options.rtSettings.monitorProfile, 0);
        }

        switch (options.rtSettings.monitorIntent) {
            default:
            case rtengine::RI_PERCEPTUAL:
                intentBox.setSelected (0);
                break;

            case rtengine::RI_RELATIVE:
                intentBox.setSelected (1);
                break;

            case rtengine::RI_ABSOLUTE:
                intentBox.setSelected (2);
                break;
        }

        updateParameters ();
    }

    void updateHistogram()
    {
      updateParameters();
    }


    void defaultMonitorProfileChanged (const Glib::ustring &profile_name, bool auto_monitor_profile)
    {
        ConnectionBlocker profileBlocker (profileConn);

        if (auto_monitor_profile && !defprof.empty()) {
            rtengine::ICCStore::getInstance()->setDefaultMonitorProfileName (defprof);
            profileBox.set_active (1);
        } else {
            rtengine::ICCStore::getInstance()->setDefaultMonitorProfileName (profile_name);
            setActiveTextOrIndex (profileBox, profile_name, 0);
        }
    }

    // Accessors for options menu integration
    int getIntent () const { return intentBox.getSelected (); }
    void setIntent (int i) { intentBox.setSelected (i); updateParameters (); }

    bool getSoftProof () const { return softProof.get_active (); }
    void setSoftProof (bool a) { softProof.set_active (a); }

    bool getGamutCheck () const { return spGamutCheck.get_active (); }
    void setGamutCheck (bool a) { spGamutCheck.set_active (a); }

    int getProfileIndex () const { return profileBox.get_active_row_number (); }
    void setProfileIndex (int i) { profileBox.set_active (i); updateParameters (); }
    int getProfileCount () const { return profileBox.get_model ()->children ().size (); }
    Glib::ustring getProfileName (int i) const
    {
        auto row = profileBox.get_model ()->children ()[i];
        Glib::ustring text;
        row.get_value (0, text);
        return text;
    }

};

EditorPanel::EditorPanel (FilePanel* filePanel)
    : catalogPane (nullptr), realized (false),
      editorToolbarTop_ (nullptr), editorToolbarBottom_ (nullptr),
      iHistoryShow (nullptr), iHistoryHide (nullptr),
      iTopPanel_1_Show (nullptr), iTopPanel_1_Hide (nullptr), iRightPanel_1_Show (nullptr), iRightPanel_1_Hide (nullptr),
      navigatorDialog_ (nullptr), historyDialog_ (nullptr),
      editorPlacesBrowser_ (nullptr), editorRecentBrowser_ (nullptr),
      editorDirBrowser_ (nullptr), editorPlacesPaned_ (nullptr),
      externalEditorChangedSignal (nullptr),
      previewHandler (nullptr), beforePreviewHandler (nullptr),
      beforeIarea (nullptr), beforeBox (nullptr), afterBox (nullptr),
      parent (nullptr), parentWindow (nullptr), openThm (nullptr),
      isrc (nullptr), ipc (nullptr), beforeIpc (nullptr), err (0), isProcessing (false),
      histogram_observable(nullptr), histogram_scope_type(ScopeType::NONE)
{
    set_orientation(Gtk::ORIENTATION_VERTICAL);
    epih = new EditorPanelIdleHelper;
    epih->epanel = this;
    epih->destroyed = false;
    epih->pending = 0;
    //rtengine::befaf=true;
    processingStartedTime = 0;
    firstProcessingDone = false;

    // construct toolpanelcoordinator
    tpc = new ToolPanelCoordinator();
    tpc->setProgressListener(this);


    // build GUI

    // build left side panel
    leftbox = new Gtk::Paned (Gtk::ORIENTATION_VERTICAL);

    histogramPanel = nullptr;

    presetListPanel = new PresetListPanel();

    // Create navigator and history (NOT packed into sidebar — used in popup dialogs)
    navigator = new Navigator();
    navigator->previewWindow->set_size_request(-1, RTScalable::scalePixelSize(150));
    history = new History();

    // Build left sidebar: Places / Recent Folders / Directory Browser
    editorPlacesPaned_ = new Gtk::Paned(Gtk::ORIENTATION_VERTICAL);
    editorPlacesPaned_->set_name("PlacesPaned");
    editorPlacesPaned_->set_size_request(250, -1);

    editorDirBrowser_ = Gtk::manage(new DirBrowser());
    editorPlacesBrowser_ = Gtk::manage(new PlacesBrowser());
    editorRecentBrowser_ = Gtk::manage(new RecentBrowser());
    albumBrowser_ = Gtk::manage(new AlbumBrowser());

    Gtk::Box* placesObox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    placesObox->get_style_context()->add_class("plainback");

    auto* folderHeader = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 2));
    folderHeader->set_name("FoldersHeader");

    auto* browseButton = Gtk::manage(new Gtk::Button());
    browseButton->set_name("DirBrowseBtn");
    browseButton->set_relief(Gtk::RELIEF_NONE);
    browseButton->set_tooltip_text(M("DIRBROWSER_BROWSE"));
    auto* browseIcon = Gtk::manage(new RTImage("folder-open-small", Gtk::ICON_SIZE_SMALL_TOOLBAR));
    browseButton->set_image(*browseIcon);
    browseButton->set_always_show_image(true);
    // The same menu as the file browser's folder icon, on click and hover:
    // browse, Directory cleanup, then the recent folders.
    editorRecentBrowser_->setLeadingActions({
        {M("DIRBROWSER_BROWSE"), [this]() { editorDirBrowser_->browseForFolder(); }},
        {M("DIRCLEANUP_TITLE"), [this]() { DirCleanupWindow::open(dynamic_cast<Gtk::Window*>(get_toplevel())); }},
    });
    browseButton->signal_clicked().connect([this, browseButton]() {
        editorRecentHoverTimer_.disconnect();
        editorRecentBrowser_->popupMenuAt(*browseButton);
    });

    // Hovering the folder icon opens the recent-folders menu after a short
    // delay; the popup runs from the timer callback, never the enter handler.
    browseButton->add_events(Gdk::ENTER_NOTIFY_MASK | Gdk::LEAVE_NOTIFY_MASK);
    browseButton->signal_enter_notify_event().connect([this, browseButton](GdkEventCrossing*) -> bool {
        editorRecentHoverTimer_.disconnect();
        editorRecentHoverTimer_ = Glib::signal_timeout().connect([this, browseButton]() -> bool {
            editorRecentBrowser_->popupMenuAt(*browseButton);
            return false;
        }, 450);
        return false;
    }, false);
    browseButton->signal_leave_notify_event().connect([this](GdkEventCrossing*) -> bool {
        editorRecentHoverTimer_.disconnect();
        return false;
    }, false);

    folderHeader->pack_start(*browseButton, Gtk::PACK_SHRINK);
    // Recent-folders widget kept for its menu/bookkeeping; button not shown.
    editorRecentBrowser_->set_no_show_all(true);
    editorRecentBrowser_->hide();
    folderHeader->pack_start(*editorRecentBrowser_, Gtk::PACK_SHRINK);

    // Starring happens inline on the selected folder row of the tree.
    editorFavoritesRefreshConn_ = DirBrowser::favoritesChanged().connect(
        sigc::mem_fun(*editorPlacesBrowser_, &PlacesBrowser::refreshPlacesList));

    placesObox->pack_start(*folderHeader, Gtk::PACK_SHRINK, 0);
    placesObox->pack_start(*editorDirBrowser_, Gtk::PACK_EXPAND_WIDGET, 0);
    editorDirBrowser_->set_size_request(-1, 200);
    placesObox->pack_start(*albumBrowser_, Gtk::PACK_SHRINK, 0);

    editorPlacesPaned_->pack1(*editorPlacesBrowser_, false, false);
    editorPlacesPaned_->pack2(*placesObox, true, false);
    int placesPos = std::max(App::get().options().dirBrowserHeight, 300);
    editorPlacesPaned_->set_position(placesPos);
    editorPlacesPaned_->property_position().signal_changed().connect([this]() {
        if (editorPlacesPaned_->get_position() < 200) {
            editorPlacesPaned_->set_position(std::max(App::get().options().dirBrowserHeight, 300));
        }
    });

    // Wire album selection to filmstrip filter and album view
    albumBrowser_->albumSelected().connect(sigc::mem_fun(*this, &EditorPanel::onAlbumSelected));
    albumBrowser_->albumViewRequested().connect(sigc::mem_fun(*this, &EditorPanel::onAlbumViewRequested));
    albumBrowser_->setCurrentFilePathGetter([this]() -> Glib::ustring { return fname; });
    // Album hover previews follow the shared filetype filter
    albumBrowser_->setFiletypeFilterGetter([this]() -> std::set<std::string> {
        return (fPanel && fPanel->fileCatalog)
            ? fPanel->fileCatalog->getSelectedFiletypes()
            : std::set<std::string>();
    });

    // pack1 is reserved for histogram (when positioned on left side).
    // Use a minimal placeholder to keep the Paned layout stable.
    auto* histPlaceholder = Gtk::manage(new Gtk::Box());
    histPlaceholder->set_size_request(-1, 0);
    histPlaceholder->set_no_show_all(true);
    leftbox->pack1(*histPlaceholder, false, false);
    leftbox->pack2(*editorPlacesPaned_, true, true);
    leftbox->set_position(0);
    leftbox->show_all();

    // build the middle of the screen
    Gtk::Box* editbox = Gtk::manage (new Gtk::Box (Gtk::ORIENTATION_VERTICAL));
    editbox_ = editbox;   // kept so the filmstrip can be re-placed later
    editbox->set_name("EditorEditBox");
    editbox->set_spacing(0);

    beforeAfter = Gtk::manage (new Gtk::ToggleButton ());
    beforeAfter->set_image (*Gtk::manage (new RTImage ("compare", filmstripIconSize())));
    beforeAfter->set_relief (Gtk::RELIEF_NONE);
    beforeAfter->set_tooltip_markup (M ("MAIN_TOOLTIP_TOGGLE") + Glib::ustring("\n\n") + M ("MAIN_TOOLTIP_TOGGLE_MENU"));



    hidehp = Gtk::manage (new Gtk::ToggleButton ());

    iHistoryShow = new RTImage ("panel-to-right", Gtk::ICON_SIZE_LARGE_TOOLBAR);
    iHistoryHide = new RTImage ("panel-to-left", Gtk::ICON_SIZE_LARGE_TOOLBAR);

    const auto& options = App::get().options();
    hidehp->set_relief (Gtk::RELIEF_NONE);
    hidehp->set_active (options.editorShowLeftSidebar);
    hidehp->set_tooltip_markup (M ("MAIN_TOOLTIP_HIDEHP"));
    // Retired from the bottom bar in favour of the left edge grip
    hidehp->set_no_show_all (true);
    hidehp->hide ();

    if (options.editorShowLeftSidebar) {
        hidehp->set_image (*iHistoryHide);
    } else {
        hidehp->set_image (*iHistoryShow);
    }

    tbTopPanel_1 = nullptr;

    if (!App::get().isSimpleEditor() && filePanel) {
        tbTopPanel_1 = new Gtk::ToggleButton ();
        iTopPanel_1_Show = new RTImage ("filmstrip-show", Gtk::ICON_SIZE_LARGE_TOOLBAR);
        iTopPanel_1_Hide = new RTImage ("filmstrip-hide", Gtk::ICON_SIZE_LARGE_TOOLBAR);
        tbTopPanel_1->set_relief (Gtk::RELIEF_NONE);
        tbTopPanel_1->set_active (true);
        tbTopPanel_1->set_tooltip_markup (M ("MAIN_TOOLTIP_SHOWHIDETP1") + Glib::ustring("\n") + M ("EDITOR_FILMSTRIP_SIZE_HINT"));
        tbTopPanel_1->set_image (*iTopPanel_1_Hide);
        // Retired from the toolbar: the filmstrip is toggled from the edge
        // grip now. The button stays alive purely as the state holder that
        // the keyboard shortcuts and tbShowHideSidePanels already drive.
        tbTopPanel_1->set_no_show_all (true);
        tbTopPanel_1->hide ();
    }


    // Histogram profile toggle controls
    toggleHistogramProfile = Gtk::manage (new Gtk::ToggleButton ());
    Gtk::Image* histProfImg = Gtk::manage (new RTImage ("gamut-hist", Gtk::ICON_SIZE_LARGE_TOOLBAR));
    toggleHistogramProfile->add (*histProfImg);
    toggleHistogramProfile->set_relief (Gtk::RELIEF_NONE);
    toggleHistogramProfile->set_active (options.rtSettings.HistogramWorking);
    toggleHistogramProfile->set_tooltip_markup ( (M ("PREFERENCES_HISTOGRAM_TOOLTIP")));

    iareapanel = new ImageAreaPanel ();
    tpc->setEditProvider (iareapanel->imageArea);
    tpc->getToolBar()->setLockablePickerToolListener (iareapanel->imageArea);

    Gtk::Box* toolBarPanel = Gtk::manage (new Gtk::Box (Gtk::ORIENTATION_HORIZONTAL));
    toolBarPanel->set_name ("EditorTopPanel");
    if (tbTopPanel_1) {
        toolBarPanel->pack_start (*tbTopPanel_1, Gtk::PACK_SHRINK, 1);
    }
    toolBarPanel->pack_start (*tpc->getToolBar(), Gtk::PACK_SHRINK, 1);

    // Filter bar toggle button
    tbFilterBar = nullptr;
    filterBarRevealer = nullptr;
    filterBarBlockSignals = false;
    fbFiletypeButton_ = nullptr;
    fbFiletypePopover_ = nullptr;
    fbFiletypeBox_ = nullptr;
    fbFiletypeAllCheck_ = nullptr;
    if (!App::get().isSimpleEditor() && filePanel) {
        tbFilterBar = Gtk::manage(new Gtk::ToggleButton());
        tbFilterBar->set_image(*Gtk::manage(new RTImage("filter-modern", filmstripIconSize())));
        tbFilterBar->set_relief(Gtk::RELIEF_NONE);
        tbFilterBar->set_tooltip_markup(M("EDITOR_FILTER_TOOLTIP"));
        tbFilterBar->signal_toggled().connect(sigc::mem_fun(*this, &EditorPanel::filterBarToggled));
    }

    // Album view state
    tbAlbumView_ = nullptr;
    albumViewSession_ = 0;
    albumViewMode_ = AlbumViewMode::GRID;
    albumThumbHeight_ = 120;
    albumShowInfo_ = false;
    albumZoomSlider_ = nullptr;
    albumInfoToggle_ = nullptr;
    albumModeGrid_ = nullptr;
    albumModeFit_ = nullptr;
    albumModeCollage_ = nullptr;
    albumGridStack_ = nullptr;
    albumCollageArea_ = nullptr;
    collageContentHeight_ = 0;
    filmstripFlagBtn_ = nullptr;
    filmstripRejectBtn_ = nullptr;
    filmstripCurrentPick_ = 0;
    albumSortBtn_ = nullptr;

    // Filmstrip action bar (rating, color label, queue) — centered in toolbar
    filmstripCurrentRating = 0;
    filmstripActionBar = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
    filmstripActionBar->set_name("FilmstripActions");
    Gtk::Box* ratingPaletteOptionsBox = nullptr;
    {
        // Ultra-compact styling lives in themes/common/widgets.css (#FilmstripActions)

        // Before/After compare button
        filmstripActionBar->pack_start(*beforeAfter, Gtk::PACK_SHRINK);

        // Filter bar toggle button
        if (tbFilterBar) {
            filmstripActionBar->pack_start(*addCountBadge(*tbFilterBar, filterCountBadge_), Gtk::PACK_SHRINK);
        }

        auto* sep0 = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL));
        filmstripActionBar->pack_start(*sep0, Gtk::PACK_SHRINK);

        // Flag / Reject buttons
        filmstripCurrentPick_ = 0;

        filmstripFlagBtn_ = Gtk::manage(new Gtk::Button());
        // NOT Gtk::manage'd: set_image() swaps drop the old image from the
        // button and a managed image is destroyed on unparent — the flag
        // icon then rendered corrupted (missing its pole) on Windows.
        // C++-owned, freed in the destructor like every other swapped pair.
        iFilmstripFlagPick_ = new RTImage("flag-pick", filmstripIconSize());
        iFilmstripFlagUnflag_ = new RTImage("flag-unflagged", filmstripIconSize());
        filmstripFlagBtn_->set_image(*iFilmstripFlagPick_);
        filmstripFlagBtn_->set_relief(Gtk::RELIEF_NONE);
        filmstripFlagBtn_->set_tooltip_markup(M("FILEBROWSER_POPUPFLAG"));
        filmstripFlagBtn_->signal_clicked().connect([this]() {
            if (fPanel && fPanel->fileCatalog && fPanel->fileCatalog->fileBrowser) {
                int newPick = (filmstripCurrentPick_ == 1) ? 0 : 1;
                fPanel->fileCatalog->fileBrowser->requestPick(newPick);
                filmstripCurrentPick_ = newPick;
                updateFilmstripFlagBtn();
            }
        });
        filmstripActionBar->pack_start(*filmstripFlagBtn_, Gtk::PACK_SHRINK);

        filmstripRejectBtn_ = Gtk::manage(new Gtk::Button());
        filmstripRejectBtn_->set_image(*Gtk::manage(new RTImage("flag-reject", filmstripIconSize())));
        filmstripRejectBtn_->set_relief(Gtk::RELIEF_NONE);
        filmstripRejectBtn_->set_tooltip_markup(M("FILEBROWSER_POPUPREJECT"));
        filmstripRejectBtn_->signal_clicked().connect([this]() {
            if (fPanel && fPanel->fileCatalog && fPanel->fileCatalog->fileBrowser) {
                int newPick = (filmstripCurrentPick_ == -1) ? 0 : -1;
                fPanel->fileCatalog->fileBrowser->requestPick(newPick);
                filmstripCurrentPick_ = newPick;
                updateFilmstripFlagBtn();
            }
        });
        filmstripActionBar->pack_start(*filmstripRejectBtn_, Gtk::PACK_SHRINK);

        auto* sepFlag = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL));
        filmstripActionBar->pack_start(*sepFlag, Gtk::PACK_SHRINK);

        // Color label pill — multicolor trigger circle expands on hover
        {
            auto* pillEventBox = Gtk::manage(new Gtk::EventBox());
            auto* pillBox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
            pillBox->set_name("RatingColorPalette");

            // Trigger circle (always visible)
            auto* triggerBtn = Gtk::manage(new Gtk::Button());
            triggerBtn->set_image(*Gtk::manage(new RTImage("star-small", filmstripStarIconSize())));
            triggerBtn->set_relief(Gtk::RELIEF_NONE);
            triggerBtn->set_tooltip_markup(M("FILEBROWSER_POPUPRANK") + " / " + M("FILEBROWSER_COLORLABEL_TOOLTIP"));
            pillBox->pack_start(*triggerBtn, Gtk::PACK_SHRINK);

            // Revealer with the 6 color label buttons
            colorLabelRevealer_ = Gtk::manage(new Gtk::Revealer());
            colorLabelRevealer_->set_transition_type(Gtk::REVEALER_TRANSITION_TYPE_SLIDE_RIGHT);
            steep::motion::configureRevealer(*colorLabelRevealer_, steep::motion::Duration::Micro);
            colorLabelRevealer_->set_reveal_child(false);

            auto* labelBox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
            ratingPaletteOptionsBox = labelBox;
            const auto showRatingPalette = [this]() {
                ratingPaletteCloseConn_.disconnect();
                if (colorLabelRevealer_) {
                    colorLabelRevealer_->set_reveal_child(true);
                }
            };
            const auto scheduleRatingPaletteClose = [this]() {
                ratingPaletteOpenConn_.disconnect();
                ratingPaletteCloseConn_.disconnect();
                if (ratingPalettePinned_) {
                    return;  // pinned open by a click on the trigger
                }
                ratingPaletteCloseConn_ = Glib::signal_timeout().connect(
                    [this]() -> bool {
                        if (colorLabelRevealer_) {
                            colorLabelRevealer_->set_reveal_child(false);
                        }
                        updateFilmstripStars(filmstripCurrentRating);
                        return false;
                    },
                    180,
                    G_PRIORITY_LOW);
            };

            // Clicking the trigger pins the palette open until clicked again
            triggerBtn->signal_clicked().connect([this, showRatingPalette]() {
                ratingPalettePinned_ = !ratingPalettePinned_;
                if (ratingPalettePinned_) {
                    showRatingPalette();
                } else if (colorLabelRevealer_) {
                    ratingPaletteCloseConn_.disconnect();
                    colorLabelRevealer_->set_reveal_child(false);
                    updateFilmstripStars(filmstripCurrentRating);
                }
            });

            triggerBtn->add_events(Gdk::ENTER_NOTIFY_MASK | Gdk::LEAVE_NOTIFY_MASK);
            triggerBtn->signal_enter_notify_event().connect(
                [this, showRatingPalette](GdkEventCrossing*) -> bool {
                    // Small hover-intent delay so brushing past the star
                    // trigger doesn't pop the palette open
                    ratingPaletteOpenConn_.disconnect();
                    ratingPaletteOpenConn_ = Glib::signal_timeout().connect(
                        [showRatingPalette]() -> bool {
                            showRatingPalette();
                            return false;
                        },
                        200);
                    return false;
                });
            triggerBtn->signal_leave_notify_event().connect(
                [this](GdkEventCrossing*) -> bool {
                    ratingPaletteOpenConn_.disconnect();
                    return false;
                });
            triggerBtn->signal_leave_notify_event().connect(
                [scheduleRatingPaletteClose](GdkEventCrossing*) -> bool {
                    scheduleRatingPaletteClose();
                    return false;
                });

            auto* unrankBtn = Gtk::manage(new Gtk::Button());
            unrankBtn->set_image(*Gtk::manage(new RTImage("star-hollow-small", filmstripStarIconSize())));
            unrankBtn->set_relief(Gtk::RELIEF_NONE);
            unrankBtn->set_tooltip_markup(M("FILEBROWSER_UNRANK_TOOLTIP"));
            unrankBtn->signal_clicked().connect([this]() {
                if (fPanel && fPanel->fileCatalog && fPanel->fileCatalog->fileBrowser) {
                    fPanel->fileCatalog->fileBrowser->requestRanking(0);
                    filmstripCurrentRating = 0;
                    updateFilmstripStars(0);
                }
            });
            unrankBtn->add_events(Gdk::ENTER_NOTIFY_MASK);
            unrankBtn->signal_enter_notify_event().connect(
                [showRatingPalette](GdkEventCrossing*) -> bool {
                    showRatingPalette();
                    return false;
                });
            unrankBtn->signal_leave_notify_event().connect(
                [scheduleRatingPaletteClose](GdkEventCrossing*) -> bool {
                    scheduleRatingPaletteClose();
                    return false;
                });
            labelBox->pack_start(*unrankBtn, Gtk::PACK_SHRINK);
            ratingStarWidgets_.push_back(unrankBtn);

            for (int i = 0; i < 5; ++i) {
                filmstripRankBtns[i] = Gtk::manage(new Gtk::Button());
                // C++-owned swap icons — same rule as the flag button pair.
                iFilmstripStarGold_[i] = new RTImage("star-gold-small", filmstripStarIconSize());
                iFilmstripStarPlain_[i] = new RTImage("star-small", filmstripStarIconSize());
                filmstripRankBtns[i]->set_image(*iFilmstripStarPlain_[i]);
                filmstripRankBtns[i]->set_relief(Gtk::RELIEF_NONE);
                filmstripRankBtns[i]->signal_clicked().connect([this, i]() {
                    if (fPanel && fPanel->fileCatalog && fPanel->fileCatalog->fileBrowser) {
                        const int rank = i + 1;
                        fPanel->fileCatalog->fileBrowser->requestRanking(rank);
                        filmstripCurrentRating = rank;
                        updateFilmstripStars(rank);
                    }
                });
                filmstripRankBtns[i]->add_events(Gdk::ENTER_NOTIFY_MASK);
                filmstripRankBtns[i]->signal_enter_notify_event().connect([this, i, showRatingPalette](GdkEventCrossing*) -> bool {
                    showRatingPalette();
                    updateFilmstripStars(i + 1);
                    return false;
                });
                filmstripRankBtns[i]->signal_leave_notify_event().connect([this, scheduleRatingPaletteClose](GdkEventCrossing*) -> bool {
                    updateFilmstripStars(filmstripCurrentRating);
                    scheduleRatingPaletteClose();
                    return false;
                });
                labelBox->pack_start(*filmstripRankBtns[i], Gtk::PACK_SHRINK);
                ratingStarWidgets_.push_back(filmstripRankBtns[i]);
            }

            auto* paletteSeparator = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL));
            labelBox->pack_start(*paletteSeparator, Gtk::PACK_SHRINK);
            ratingLabelWidgets_.push_back(paletteSeparator);

            std::array<std::string, 6> clabelIcons = {"circle-gray-small", "label-red-small", "label-yellow-small", "label-green-small", "label-blue-small", "label-purple-small"};
            for (int i = 0; i < 6; i++) {
                Gtk::Button* clabelBtn = Gtk::manage(new Gtk::Button());
                clabelBtn->set_image(*Gtk::manage(new RTImage(clabelIcons[i], filmstripIconSize())));
                clabelBtn->set_relief(Gtk::RELIEF_NONE);
                clabelBtn->set_tooltip_markup(M("FILEBROWSER_COLORLABEL_TOOLTIP"));
                clabelBtn->signal_clicked().connect([this, i]() {
                    if (fPanel && fPanel->fileCatalog && fPanel->fileCatalog->fileBrowser)
                        fPanel->fileCatalog->fileBrowser->requestColorLabel(i);
                });
                clabelBtn->add_events(Gdk::ENTER_NOTIFY_MASK);
                clabelBtn->signal_enter_notify_event().connect(
                    [showRatingPalette](GdkEventCrossing*) -> bool {
                        showRatingPalette();
                        return false;
                    });
                clabelBtn->signal_leave_notify_event().connect(
                    [scheduleRatingPaletteClose](GdkEventCrossing*) -> bool {
                        scheduleRatingPaletteClose();
                        return false;
                    });
                labelBox->pack_start(*clabelBtn, Gtk::PACK_SHRINK);
                ratingLabelWidgets_.push_back(clabelBtn);
            }
            colorLabelRevealer_->add(*labelBox);
            pillBox->pack_start(*colorLabelRevealer_, Gtk::PACK_SHRINK);

            pillEventBox->add(*pillBox);
            pillEventBox->set_visible_window(false);
            pillEventBox->add_events(Gdk::ENTER_NOTIFY_MASK | Gdk::LEAVE_NOTIFY_MASK | Gdk::BUTTON_PRESS_MASK);
            pillEventBox->signal_button_press_event().connect([this](GdkEventButton* event) -> bool {
                if (event->type == GDK_BUTTON_PRESS && event->button == 3) {
                    showRatingPaletteMenu(event);
                    return true;
                }
                return false;
            });
            pillEventBox->signal_enter_notify_event().connect([showRatingPalette](GdkEventCrossing*) -> bool {
                showRatingPalette();
                return false;
            });
            pillEventBox->signal_leave_notify_event().connect([scheduleRatingPaletteClose](GdkEventCrossing* event) -> bool {
                if (!event || event->detail != GDK_NOTIFY_INFERIOR) {
                    scheduleRatingPaletteClose();
                }
                return false;
            });

            filmstripActionBar->pack_start(*pillEventBox, Gtk::PACK_SHRINK);
        }

        auto* sep2 = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL));
        filmstripActionBar->pack_start(*sep2, Gtk::PACK_SHRINK);

        // Build copy filter menu (same structure as file browser)
        {
            editorCopyFilterMenu_ = Gtk::manage(new Gtk::Menu());
            editorCopyFilters_.clear();
            int p = 0;

            auto preventClose = [](Gtk::CheckMenuItem* item) {
                item->signal_button_release_event().connect(
                    [item](GdkEventButton*) {
                        item->set_active(!item->get_active());
                        return true;
                    }, false);
            };

            auto preventCloseAction = [](Gtk::MenuItem* item, std::function<void()> action) {
                item->get_style_context()->add_class("keep-open");
                item->signal_activate().connect(action);
                item->signal_button_release_event().connect(
                    [action](GdkEventButton*) {
                        action();
                        return true;
                    }, false);
            };

            // Copy / Paste actions at top
            auto* doCopy = Gtk::manage(new MyImageMenuItem(M("PRESET_COPY_SETTINGS"), "preset-copy"));
            doCopy->signal_activate().connect([this]() {
                if (!openThm) return;
                if (thumbnailParamsSyncConn_.connected()) syncThumbnailParamsNow(); // latest edits
                const auto& srcPP = openThm->getProcParams();
                bool allActive = true;
                for (const auto& kv : editorCopyFilters_) {
                    if (!kv.second->get_active()) { allActive = false; break; }
                }
                if (allActive) {
                    clipboard.setProcParams(srcPP);
                } else {
                    ParamsEdited filterPE(true);
                    filterPE.locallab.spots.resize(srcPP.locallab.spots.size(), LocallabParamsEdited::LocallabSpotEdited(true));
                    ParamsEdited falsePE;
                    falsePE.locallab.spots.resize(srcPP.locallab.spots.size(), LocallabParamsEdited::LocallabSpotEdited(false));
                    filterPE.general = falsePE.general;
                    auto isOff = [this](const std::string& key) -> bool {
                        auto it = editorCopyFilters_.find(key);
                        return it != editorCopyFilters_.end() && !it->second->get_active();
                    };
                    if (isOff("wb"))            filterPE.wb = falsePE.wb;
                    if (isOff("toneCurve"))     filterPE.toneCurve = falsePE.toneCurve;
                    if (isOff("sh"))            filterPE.sh = falsePE.sh;
                    if (isOff("toneEqualizer")) filterPE.toneEqualizer = falsePE.toneEqualizer;
                    if (isOff("sharpening"))      filterPE.sharpening = falsePE.sharpening;
                    if (isOff("sharpenEdge"))     filterPE.sharpenEdge = falsePE.sharpenEdge;
                    if (isOff("sharpenMicro"))    filterPE.sharpenMicro = falsePE.sharpenMicro;
                    if (isOff("impulseDenoise"))  filterPE.impulseDenoise = falsePE.impulseDenoise;
                    if (isOff("dirpyrDenoise"))   filterPE.dirpyrDenoise = falsePE.dirpyrDenoise;
                    if (isOff("defringe"))        filterPE.defringe = falsePE.defringe;
                    if (isOff("dehaze"))          filterPE.dehaze = falsePE.dehaze;
                    if (isOff("dirpyrequalizer")) filterPE.dirpyrequalizer = falsePE.dirpyrequalizer;
                    if (isOff("labCurve"))       filterPE.labCurve = falsePE.labCurve;
                    if (isOff("rgbCurves"))      filterPE.rgbCurves = falsePE.rgbCurves;
                    if (isOff("colorToning"))    filterPE.colorToning = falsePE.colorToning;
                    if (isOff("chmixer"))        filterPE.chmixer = falsePE.chmixer;
                    if (isOff("blackwhite"))     filterPE.blackwhite = falsePE.blackwhite;
                    if (isOff("hsvequalizer"))   filterPE.hsvequalizer = falsePE.hsvequalizer;
                    if (isOff("filmSimulation")) filterPE.filmSimulation = falsePE.filmSimulation;
                    if (isOff("softlight"))      filterPE.softlight = falsePE.softlight;
                    if (isOff("vibrance"))       filterPE.vibrance = falsePE.vibrance;
                    if (isOff("distortion"))   filterPE.distortion = falsePE.distortion;
                    if (isOff("cacorrection")) filterPE.cacorrection = falsePE.cacorrection;
                    if (isOff("vignetting"))   filterPE.vignetting = falsePE.vignetting;
                    if (isOff("lensProf"))     filterPE.lensProf = falsePE.lensProf;
                    if (isOff("coarse"))       filterPE.coarse = falsePE.coarse;
                    if (isOff("rotate"))       filterPE.rotate = falsePE.rotate;
                    if (isOff("crop"))         filterPE.crop = falsePE.crop;
                    if (isOff("resize"))       filterPE.resize = falsePE.resize;
                    if (isOff("prsharpening")) filterPE.prsharpening = falsePE.prsharpening;
                    if (isOff("perspective"))  filterPE.perspective = falsePE.perspective;
                    if (isOff("commonTrans"))  filterPE.commonTrans = falsePE.commonTrans;
                    if (isOff("gradient"))     filterPE.gradient = falsePE.gradient;
                    if (isOff("framing"))      filterPE.framing = falsePE.framing;
                    if (isOff("retinex")) filterPE.retinex = falsePE.retinex;
                    if (isOff("wavelet")) filterPE.wavelet = falsePE.wavelet;
                    if (isOff("spot"))    filterPE.spot = falsePE.spot;
                    if (isOff("cg"))      filterPE.cg = falsePE.cg;
                    if (isOff("locallab")) filterPE.locallab = falsePE.locallab;
                    rtengine::procparams::ProcParams filteredPP;
                    filterPE.combine(filteredPP, srcPP, true);
                    rtengine::procparams::PartialProfile pp(&filteredPP, &filterPE);
                    clipboard.setPartialProfile(pp);
                }
            });
            editorCopyFilterMenu_->attach(*doCopy, 0, 1, p, p + 1); p++;

            auto* doPaste = Gtk::manage(new MyImageMenuItem(M("PRESET_PASTE_CLIPBOARD"), "preset-paste"));
            doPaste->signal_activate().connect([this]() {
                if (!clipboard.hasProcParams() || !ipc) return;
                ProcParams pp = clipboard.getProcParams();
                ProcParams* params = ipc->beginUpdateParams();
                *params = pp;
                ipc->endUpdateParams(rtengine::EvProfileChanged);
            });
            editorCopyFilterMenu_->attach(*doPaste, 0, 1, p, p + 1); p++;

            editorCopyFilterMenu_->attach(*Gtk::manage(new Gtk::SeparatorMenuItem()), 0, 1, p, p + 1); p++;

            // One row rather than two. With nothing ticked the only useful
            // action is "All", and with anything ticked it is "None" -- so
            // the row simply says which of the two it is about to do, and
            // half the list stops being permanently inapplicable.
            auto* copyToggle = Gtk::manage(new MyImageMenuItem(M("GENERAL_ALL"), "menu-select-all"));
            copyFilterToggle_ = copyToggle;
            preventCloseAction(copyToggle, [this]() {
                bool any = false;

                for (auto& kv : editorCopyFilters_) {
                    any = any || kv.second->get_active();
                }

                for (auto& kv : editorCopyFilters_) {
                    kv.second->set_active(!any);
                }

                refreshCopyFilterToggle();
            });
            editorCopyFilterMenu_->attach(*copyToggle, 0, 1, p, p + 1); p++;

            editorCopyFilterMenu_->attach(*Gtk::manage(new Gtk::SeparatorMenuItem()), 0, 1, p, p + 1); p++;

            auto addGroup = [&](const Glib::ustring& groupLabel,
                                const std::vector<std::pair<std::string, Glib::ustring>>& items) {
                Gtk::MenuItem* groupItem = Gtk::manage(new Gtk::MenuItem(groupLabel));
                editorCopyFilterMenu_->attach(*groupItem, 0, 1, p, p + 1);
                p++;

                Gtk::Menu* sub = Gtk::manage(new Gtk::Menu());
                int s = 0;

                std::vector<Gtk::CheckMenuItem*> children;
                for (const auto& kv : items) {
                    auto* item = Gtk::manage(new Gtk::CheckMenuItem(kv.second));
                    item->set_active(true);
                    editorCopyFilters_[kv.first] = item;
                    preventClose(item);
                    item->signal_toggled().connect(
                        sigc::mem_fun(*this, &EditorPanel::refreshCopyFilterToggle));
                    children.push_back(item);
                }

                // The same one row, for this group alone.
                auto* grpToggle = Gtk::manage(new MyImageMenuItem(M("GENERAL_ALL"), "menu-select-all"));
                copyFilterGroupToggles_.push_back({grpToggle, children});
                preventCloseAction(grpToggle, [this, children]() {
                    bool any = false;

                    for (auto* c : children) {
                        any = any || c->get_active();
                    }

                    for (auto* c : children) {
                        c->set_active(!any);
                    }

                    refreshCopyFilterToggle();
                });
                sub->attach(*grpToggle, 0, 1, s, s + 1); s++;

                sub->attach(*Gtk::manage(new Gtk::SeparatorMenuItem()), 0, 1, s, s + 1); s++;

                for (auto* item : children) {
                    sub->attach(*item, 0, 1, s, s + 1);
                    s++;
                }

                sub->show_all();
                groupItem->set_submenu(*sub);
            };

            addGroup(M("PARTIALPASTE_BASICGROUP"), {
                {"wb",            M("PARTIALPASTE_WHITEBALANCE")},
                {"toneCurve",     M("PARTIALPASTE_EXPOSURE")},
                {"sh",            M("PARTIALPASTE_SHADOWSHIGHLIGHTS")},
                {"toneEqualizer", M("PARTIALPASTE_TONE_EQUALIZER")},
            });
            addGroup(M("PARTIALPASTE_DETAILGROUP"), {
                {"sharpening",      M("PARTIALPASTE_SHARPENING")},
                {"sharpenEdge",     M("PARTIALPASTE_SHARPENEDGE")},
                {"sharpenMicro",    M("PARTIALPASTE_SHARPENMICRO")},
                {"impulseDenoise",  M("PARTIALPASTE_IMPULSEDENOISE")},
                {"dirpyrDenoise",   M("PARTIALPASTE_DIRPYRDENOISE")},
                {"defringe",        M("PARTIALPASTE_DEFRINGE")},
                {"dehaze",          M("PARTIALPASTE_DEHAZE")},
                {"dirpyrequalizer", M("PARTIALPASTE_DIRPYREQUALIZER")},
            });
            addGroup(M("PARTIALPASTE_COLORGROUP"), {
                {"labCurve",       M("PARTIALPASTE_LABCURVE")},
                {"rgbCurves",      M("PARTIALPASTE_RGBCURVES")},
                {"colorToning",    M("PARTIALPASTE_COLORTONING")},
                {"chmixer",        M("PARTIALPASTE_CHANNELMIXER")},
                {"blackwhite",     M("PARTIALPASTE_CHANNELMIXERBW")},
                {"hsvequalizer",   M("PARTIALPASTE_HSVEQUALIZER")},
                {"filmSimulation", M("PARTIALPASTE_FILMSIMULATION")},
                {"softlight",      M("PARTIALPASTE_SOFTLIGHT")},
                {"vibrance",       M("PARTIALPASTE_VIBRANCE")},
            });
            addGroup(M("PARTIALPASTE_LENSGROUP"), {
                {"distortion",   M("PARTIALPASTE_DISTORTION")},
                {"cacorrection", M("PARTIALPASTE_CACORRECTION")},
                {"vignetting",   M("PARTIALPASTE_VIGNETTING")},
                {"lensProf",     M("PARTIALPASTE_LENSPROFILE")},
            });
            addGroup(M("PARTIALPASTE_COMPOSITIONGROUP"), {
                {"coarse",       M("PARTIALPASTE_COARSETRANS")},
                {"rotate",       M("PARTIALPASTE_ROTATION")},
                {"crop",         M("PARTIALPASTE_CROP")},
                {"resize",       M("PARTIALPASTE_RESIZE")},
                {"prsharpening", M("PARTIALPASTE_PRSHARPENING")},
                {"perspective",  M("PARTIALPASTE_PERSPECTIVE")},
                {"commonTrans",  M("PARTIALPASTE_COMMONTRANSFORMPARAMS")},
                {"gradient",     M("PARTIALPASTE_GRADIENT")},
                {"framing",      M("PARTIALPASTE_FRAMING")},
            });
            addGroup(M("PARTIALPASTE_ADVANCEDGROUP"), {
                {"retinex", M("PARTIALPASTE_RETINEX")},
                {"wavelet", M("PARTIALPASTE_EQUALIZER")},
                {"spot",    M("PARTIALPASTE_SPOT")},
                {"cg",      M("PARTIALPASTE_COMPRESSGAMUT")},
            });

            auto* locallabItem = Gtk::manage(new Gtk::CheckMenuItem(M("PARTIALPASTE_LOCALLABGROUP")));
            locallabItem->set_active(true);
            editorCopyFilters_["locallab"] = locallabItem;
            preventClose(locallabItem);
            editorCopyFilterMenu_->attach(*locallabItem, 0, 1, p, p + 1);
            p++;

            // Ticks can change while the menu is closed (a group submenu,
            // another session's defaults), so the wording is settled each
            // time it opens rather than only when something is clicked.
            editorCopyFilterMenu_->signal_show().connect(
                sigc::mem_fun(*this, &EditorPanel::refreshCopyFilterToggle));
            refreshCopyFilterToggle();
            editorCopyFilterMenu_->show_all();
        }

        Gtk::Button* copySettingsBtn = Gtk::manage(new Gtk::Button());
        copySettingsBtn->set_image(*Gtk::manage(new RTImage("copy", filmstripIconSize())));
        copySettingsBtn->set_relief(Gtk::RELIEF_NONE);
        copySettingsBtn->set_tooltip_markup(M("EDITOR_COPY_SETTINGS_TOOLTIP"));
        copySettingsBtn->signal_clicked().connect([this]() {
            if (!openThm) return;
            if (thumbnailParamsSyncConn_.connected()) syncThumbnailParamsNow(); // latest edits
            const auto& srcPP = openThm->getProcParams();

            // Check if all visible filters are active
            bool allActive = true;
            for (const auto& kv : editorCopyFilters_) {
                if (!kv.second->get_active()) {
                    allActive = false;
                    break;
                }
            }

            if (allActive) {
                clipboard.setProcParams(srcPP);
            } else {
                ParamsEdited filterPE(true);
                filterPE.locallab.spots.resize(srcPP.locallab.spots.size(), LocallabParamsEdited::LocallabSpotEdited(true));
                ParamsEdited falsePE;
                falsePE.locallab.spots.resize(srcPP.locallab.spots.size(), LocallabParamsEdited::LocallabSpotEdited(false));
                filterPE.general = falsePE.general;

                auto isOff = [this](const std::string& key) -> bool {
                    auto it = editorCopyFilters_.find(key);
                    return it != editorCopyFilters_.end() && !it->second->get_active();
                };

                if (isOff("wb"))            filterPE.wb = falsePE.wb;
                if (isOff("toneCurve"))     filterPE.toneCurve = falsePE.toneCurve;
                if (isOff("sh"))            filterPE.sh = falsePE.sh;
                if (isOff("toneEqualizer")) filterPE.toneEqualizer = falsePE.toneEqualizer;
                if (isOff("sharpening"))      filterPE.sharpening = falsePE.sharpening;
                if (isOff("sharpenEdge"))     filterPE.sharpenEdge = falsePE.sharpenEdge;
                if (isOff("sharpenMicro"))    filterPE.sharpenMicro = falsePE.sharpenMicro;
                if (isOff("impulseDenoise"))  filterPE.impulseDenoise = falsePE.impulseDenoise;
                if (isOff("dirpyrDenoise"))   filterPE.dirpyrDenoise = falsePE.dirpyrDenoise;
                if (isOff("defringe"))        filterPE.defringe = falsePE.defringe;
                if (isOff("dehaze"))          filterPE.dehaze = falsePE.dehaze;
                if (isOff("dirpyrequalizer")) filterPE.dirpyrequalizer = falsePE.dirpyrequalizer;
                if (isOff("labCurve"))       filterPE.labCurve = falsePE.labCurve;
                if (isOff("rgbCurves"))      filterPE.rgbCurves = falsePE.rgbCurves;
                if (isOff("colorToning"))    filterPE.colorToning = falsePE.colorToning;
                if (isOff("chmixer"))        filterPE.chmixer = falsePE.chmixer;
                if (isOff("blackwhite"))     filterPE.blackwhite = falsePE.blackwhite;
                if (isOff("hsvequalizer"))   filterPE.hsvequalizer = falsePE.hsvequalizer;
                if (isOff("filmSimulation")) filterPE.filmSimulation = falsePE.filmSimulation;
                if (isOff("softlight"))      filterPE.softlight = falsePE.softlight;
                if (isOff("vibrance"))       filterPE.vibrance = falsePE.vibrance;
                if (isOff("distortion"))   filterPE.distortion = falsePE.distortion;
                if (isOff("cacorrection")) filterPE.cacorrection = falsePE.cacorrection;
                if (isOff("vignetting"))   filterPE.vignetting = falsePE.vignetting;
                if (isOff("lensProf"))     filterPE.lensProf = falsePE.lensProf;
                if (isOff("coarse"))       filterPE.coarse = falsePE.coarse;
                if (isOff("rotate"))       filterPE.rotate = falsePE.rotate;
                if (isOff("crop"))         filterPE.crop = falsePE.crop;
                if (isOff("resize"))       filterPE.resize = falsePE.resize;
                if (isOff("prsharpening")) filterPE.prsharpening = falsePE.prsharpening;
                if (isOff("perspective"))  filterPE.perspective = falsePE.perspective;
                if (isOff("commonTrans"))  filterPE.commonTrans = falsePE.commonTrans;
                if (isOff("gradient"))     filterPE.gradient = falsePE.gradient;
                if (isOff("framing"))      filterPE.framing = falsePE.framing;
                if (isOff("retinex")) filterPE.retinex = falsePE.retinex;
                if (isOff("wavelet")) filterPE.wavelet = falsePE.wavelet;
                if (isOff("spot"))    filterPE.spot = falsePE.spot;
                if (isOff("cg"))      filterPE.cg = falsePE.cg;
                if (isOff("locallab")) filterPE.locallab = falsePE.locallab;

                rtengine::procparams::ProcParams filteredPP;
                filterPE.combine(filteredPP, srcPP, true);
                rtengine::procparams::PartialProfile pp(&filteredPP, &filterPE);
                clipboard.setPartialProfile(pp);
            }
        });
        // Copy filter dropdown — inset to the right of the copy button
        Gtk::MenuButton* copyFilterBtn = Gtk::manage(new Gtk::MenuButton());
        copyFilterBtn->set_image(*Gtk::manage(new RTImage("copy-filter", filmstripIconSize())));
        copyFilterBtn->set_relief(Gtk::RELIEF_NONE);
        copyFilterBtn->set_tooltip_markup(M("FILEBROWSER_COPYPROFILE_SETTINGS"));
        auto* copyPopover = Gtk::manage(new steepui::MenuListPopover(*copyFilterBtn, *editorCopyFilterMenu_));
        editorCopyFilterMenu_->attach_to_widget(*copyFilterBtn);
        copyPopover->signal_show().connect(sigc::mem_fun(*this, &EditorPanel::refreshCopyFilterToggle));
        copyFilterBtn->set_popover(*copyPopover);

        // Group copy + filter as a visually joined button pair
        Gtk::Box* copyGroup = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
        copyGroup->set_name("CopySettingsGroup");
        copySettingsBtn->set_no_show_all(true);
        copySettingsBtn->hide();
        copyGroup->pack_start(*copySettingsBtn, Gtk::PACK_SHRINK);
        copyGroup->pack_start(*copyFilterBtn, Gtk::PACK_SHRINK);
        // Joined-pair styling lives in themes/common/widgets.css (#CopySettingsGroup)
        filmstripActionBar->pack_start(*copyGroup, Gtk::PACK_SHRINK);

    }
    Gtk::Widget* centeredFilmstripActions = filmstripActionBar;
    if (ratingPaletteOptionsBox) {
        ratingPaletteOptionsBox->show_all();
        filmstripActionBar->show_all();

        int paletteMinimumWidth = 0;
        int paletteNaturalWidth = 0;
        int collapsedMinimumWidth = 0;
        int collapsedNaturalWidth = 0;
        ratingPaletteOptionsBox->get_preferred_width(paletteMinimumWidth, paletteNaturalWidth);
        filmstripActionBar->get_preferred_width(collapsedMinimumWidth, collapsedNaturalWidth);

        const int paletteWidth = std::max(paletteMinimumWidth, paletteNaturalWidth);
        const int collapsedWidth = std::max(collapsedMinimumWidth, collapsedNaturalWidth);
        auto* filmstripActionAnchor = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
        auto* paletteLeadingReservation = Gtk::manage(new Gtk::Box());

        // GTK recenters a center widget whenever its preferred width changes.
        // Keep the collapsed controls anchored and consume the right reservation
        // as the rating palette reveals instead.
        paletteLeadingReservation->set_size_request(paletteWidth, -1);
        filmstripActionAnchor->set_size_request(collapsedWidth + 2 * paletteWidth, -1);
        filmstripActionAnchor->pack_start(*paletteLeadingReservation, Gtk::PACK_SHRINK);
        filmstripActionAnchor->pack_start(*filmstripActionBar, Gtk::PACK_SHRINK);
        centeredFilmstripActions = filmstripActionAnchor;

        ratingPaletteBox_ = ratingPaletteOptionsBox;
        ratingPaletteReservation_ = paletteLeadingReservation;
        ratingPaletteAnchor_ = filmstripActionAnchor;
        ratingCollapsedWidth_ = collapsedWidth;
        steep::editorvisibility::paletteChanged().connect(sigc::mem_fun(*this, &EditorPanel::applyRatingPaletteParts));
        applyRatingPaletteParts();

        // Open from the start (measured closed above, for the reservation):
        // pinned, so moving the pointer away does not fold it. A click on
        // the trigger star folds it.
        ratingPalettePinned_ = true;
        colorLabelRevealer_->set_reveal_child(true);
    }
    toolBarPanel->set_center_widget(*centeredFilmstripActions);

    // Preview channel buttons (R/G/B/L) moved to Options menu
    // toolBarPanel->pack_end   (*iareapanel->imageArea->previewModePanel, Gtk::PACK_SHRINK, 0);
    // toolBarPanel->pack_end   (*vsepz4, Gtk::PACK_SHRINK, 2);

    afterBox = Gtk::manage (new Gtk::Box (Gtk::ORIENTATION_VERTICAL));
    afterBox->pack_start (*iareapanel);

    beforeAfterBox = Gtk::manage (new Gtk::Box (Gtk::ORIENTATION_HORIZONTAL));
    beforeAfterBox->set_name ("BeforeAfterContainer");
    // The editor's own left-sidebar setting, not showHistory (the file
    // browser's left panel): when the two disagree and the editor sidebar
    // starts hidden, it is never allocated, nothing corrects this inset, and
    // an empty sidebar-sized gap is left beside the picture.
    beforeAfterBox->set_margin_start(options.editorShowLeftSidebar ? options.dirBrowserWidth : 0);
    beforeAfterBox->set_margin_end(editorToolPanelInsetWidth());
    beforeAfterBox->pack_start (*afterBox);

    MyScrolledToolbar *stb1 = Gtk::manage(new MyScrolledToolbar());
    stb1->set_name("EditorToolbarTop");
    stb1->add(*toolBarPanel);
    // Offset toolbar from sidebars so buttons aren't hidden by the overlay
    stb1->set_margin_start(options.editorShowLeftSidebar ? options.dirBrowserWidth : 0);
    stb1->set_margin_end(editorToolPanelInsetWidth());
    editbox->pack_start (*stb1, Gtk::PACK_SHRINK, 0);
    editorToolbarTop_ = stb1;

    // Build filter bar (shown/hidden via revealer)
    if (tbFilterBar) {
        Gtk::Box* filterBar = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 1));
        filterBar->set_name("EditorFilterBar");
        filterBar->set_halign(Gtk::ALIGN_CENTER);
        // Compact styling lives in themes/common/widgets.css (#EditorFilterBar)

        auto connectToggle = [this](Gtk::ToggleButton* tb) {
            tb->signal_toggled().connect(sigc::mem_fun(*this, &EditorPanel::filterBarChanged));
        };

        // Clear all button (before ratings)
        fbClearAll = Gtk::manage(new Gtk::Button());
        fbClearAll->set_image(*Gtk::manage(new RTImage("filter-clear", Gtk::ICON_SIZE_MENU)));
        fbClearAll->set_relief(Gtk::RELIEF_NONE);
        fbClearAll->set_tooltip_markup(M("EDITOR_FILTER_CLEAR_TOOLTIP"));
        fbClearAll->signal_clicked().connect(sigc::mem_fun(*this, &EditorPanel::filterBarClearAll));
        filterBar->pack_start(*fbClearAll, Gtk::PACK_SHRINK);

        // Global scope, the same switch as the browser's globe.
        fbGlobalScope_ = Gtk::manage(new Gtk::ToggleButton());
        fbGlobalScope_->set_image(*Gtk::manage(new RTImage("globe-small", Gtk::ICON_SIZE_MENU)));
        fbGlobalScope_->set_relief(Gtk::RELIEF_NONE);
        fbGlobalScope_->set_tooltip_text(M("FILEBROWSER_GLOBALSCOPE_TOOLTIP"));
        fbGlobalScopeConn_ = fbGlobalScope_->signal_toggled().connect([this]() {
            if (fPanel && fPanel->fileCatalog) {
                fPanel->fileCatalog->setGlobalScope(fbGlobalScope_->get_active());
            }
        });
        filterBar->pack_start(*fbGlobalScope_, Gtk::PACK_SHRINK);

        auto* fsep0 = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL));
        filterBar->pack_start(*fsep0, Gtk::PACK_SHRINK);

        // Rating group
        // Ratings show gold when on, in place of the checked-button wash.
        // Each button holds both images and only their visibility changes.
        const auto starFace = [](Gtk::ToggleButton* b, const char* offIcon, const char* onIcon) {
            auto* face = Gtk::manage(new Gtk::Box());
            auto* off = Gtk::manage(new RTImage(offIcon, Gtk::ICON_SIZE_MENU));
            auto* on = Gtk::manage(new RTImage(onIcon, Gtk::ICON_SIZE_MENU));
            off->set_no_show_all(true);
            on->set_no_show_all(true);
            off->show();
            face->pack_start(*off, Gtk::PACK_SHRINK);
            face->pack_start(*on, Gtk::PACK_SHRINK);
            b->add(*face);
            b->get_style_context()->add_class("rating-filter");
            b->signal_toggled().connect([b, off, on]() {
                on->set_visible(b->get_active());
                off->set_visible(!b->get_active());
            });
        };
        fbUnRanked = Gtk::manage(new Gtk::ToggleButton());
        starFace(fbUnRanked, "star-hollow-small", "star-gold-hollow-small");
        fbUnRanked->set_relief(Gtk::RELIEF_NONE);
        fbUnRanked->set_tooltip_markup(M("FILEBROWSER_SHOWUNRANKHINT"));
        connectToggle(fbUnRanked);
        fbUnRanked->signal_button_press_event().connect(
            sigc::bind(sigc::mem_fun(*this, &EditorPanel::rankButtonPressed), 0), false);
        filterBar->pack_start(*fbUnRanked, Gtk::PACK_SHRINK);

        for (int i = 0; i < 5; i++) {
            fbRank[i] = Gtk::manage(new Gtk::ToggleButton());
            starFace(fbRank[i], "star-small", "star-gold-small");
            fbRank[i]->set_relief(Gtk::RELIEF_NONE);
            Glib::ustring convergent = Glib::ustring::compose("FILEBROWSER_SHOWRANK%1HINT", i + 1);
            fbRank[i]->set_tooltip_markup(M(convergent));
            connectToggle(fbRank[i]);
            // Clicks are taken before the toggle so a star can cycle
            // "and up" -> "only" -> off.
            fbRank[i]->signal_button_press_event().connect(
                sigc::bind(sigc::mem_fun(*this, &EditorPanel::rankButtonPressed), i + 1), false);
            filterBar->pack_start(*fbRank[i], Gtk::PACK_SHRINK);
        }

        Gtk::Separator* fsep1 = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL));
        filterBar->pack_start(*fsep1, Gtk::PACK_SHRINK);

        // Color label group
        std::array<std::string, 6> clabelIcons = {"circle-empty-gray-small", "label-red-small", "label-yellow-small", "label-green-small", "label-blue-small", "label-purple-small"};
        std::array<Glib::ustring, 6> clabelHints = {
            "FILEBROWSER_SHOWUNCOLORHINT",
            "FILEBROWSER_SHOWCOLORLABEL1HINT",
            "FILEBROWSER_SHOWCOLORLABEL2HINT",
            "FILEBROWSER_SHOWCOLORLABEL3HINT",
            "FILEBROWSER_SHOWCOLORLABEL4HINT",
            "FILEBROWSER_SHOWCOLORLABEL5HINT"
        };

        fbUnCLabeled = Gtk::manage(new Gtk::ToggleButton());
        fbUnCLabeled->set_image(*Gtk::manage(new RTImage(clabelIcons[0], Gtk::ICON_SIZE_MENU)));
        fbUnCLabeled->set_relief(Gtk::RELIEF_NONE);
        fbUnCLabeled->set_tooltip_markup(M(clabelHints[0]));
        connectToggle(fbUnCLabeled);
        filterBar->pack_start(*fbUnCLabeled, Gtk::PACK_SHRINK);

        for (int i = 0; i < 5; i++) {
            fbCLabel[i] = Gtk::manage(new Gtk::ToggleButton());
            fbCLabel[i]->set_image(*Gtk::manage(new RTImage(clabelIcons[i + 1], Gtk::ICON_SIZE_MENU)));
            fbCLabel[i]->set_relief(Gtk::RELIEF_NONE);
            fbCLabel[i]->set_tooltip_markup(M(clabelHints[i + 1]));
            connectToggle(fbCLabel[i]);
            filterBar->pack_start(*fbCLabel[i], Gtk::PACK_SHRINK);
        }

        Gtk::Separator* fsep2 = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL));
        filterBar->pack_start(*fsep2, Gtk::PACK_SHRINK);

        // Edited / Recently saved group
        fbEdited[0] = Gtk::manage(new Gtk::ToggleButton());
        fbEdited[0]->set_image(*Gtk::manage(new RTImage("tick-hollow-small", Gtk::ICON_SIZE_MENU)));
        fbEdited[0]->set_relief(Gtk::RELIEF_NONE);
        fbEdited[0]->set_tooltip_markup(M("FILEBROWSER_SHOWEDITEDNOTHINT"));
        connectToggle(fbEdited[0]);
        filterBar->pack_start(*fbEdited[0], Gtk::PACK_SHRINK);

        fbEdited[1] = Gtk::manage(new Gtk::ToggleButton());
        fbEdited[1]->set_image(*Gtk::manage(new RTImage("tick-small", Gtk::ICON_SIZE_MENU)));
        fbEdited[1]->set_relief(Gtk::RELIEF_NONE);
        fbEdited[1]->set_tooltip_markup(M("FILEBROWSER_SHOWEDITEDHINT"));
        connectToggle(fbEdited[1]);
        filterBar->pack_start(*fbEdited[1], Gtk::PACK_SHRINK);

        fbRecentlySaved[0] = Gtk::manage(new Gtk::ToggleButton());
        fbRecentlySaved[0]->set_image(*Gtk::manage(new RTImage("saved-no-small", Gtk::ICON_SIZE_MENU)));
        fbRecentlySaved[0]->set_relief(Gtk::RELIEF_NONE);
        fbRecentlySaved[0]->set_tooltip_markup(M("FILEBROWSER_SHOWRECENTLYSAVEDNOTHINT"));
        connectToggle(fbRecentlySaved[0]);
        filterBar->pack_start(*fbRecentlySaved[0], Gtk::PACK_SHRINK);

        fbRecentlySaved[1] = Gtk::manage(new Gtk::ToggleButton());
        fbRecentlySaved[1]->set_image(*Gtk::manage(new RTImage("saved-yes-small", Gtk::ICON_SIZE_MENU)));
        fbRecentlySaved[1]->set_relief(Gtk::RELIEF_NONE);
        fbRecentlySaved[1]->set_tooltip_markup(M("FILEBROWSER_SHOWRECENTLYSAVEDHINT"));
        connectToggle(fbRecentlySaved[1]);
        filterBar->pack_start(*fbRecentlySaved[1], Gtk::PACK_SHRINK);

        Gtk::Separator* fsepPick = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL));
        filterBar->pack_start(*fsepPick, Gtk::PACK_SHRINK);

        // Pick flag group (picked / unpicked / rejected), mirroring the
        // browser tab's flag filter buttons
        fbPicked = Gtk::manage(new Gtk::ToggleButton());
        fbPicked->set_image(*Gtk::manage(new RTImage("flag-pick", Gtk::ICON_SIZE_MENU)));
        fbPicked->set_relief(Gtk::RELIEF_NONE);
        fbPicked->set_tooltip_markup(M("FILEBROWSER_SHOWPICKEDHINT"));
        connectToggle(fbPicked);
        filterBar->pack_start(*fbPicked, Gtk::PACK_SHRINK);

        fbUnflagged = Gtk::manage(new Gtk::ToggleButton());
        fbUnflagged->set_image(*Gtk::manage(new RTImage("flag-unflagged", Gtk::ICON_SIZE_MENU)));
        fbUnflagged->set_relief(Gtk::RELIEF_NONE);
        fbUnflagged->set_tooltip_markup(M("FILEBROWSER_SHOWUNFLAGGEDHINT"));
        connectToggle(fbUnflagged);
        filterBar->pack_start(*fbUnflagged, Gtk::PACK_SHRINK);

        fbRejected = Gtk::manage(new Gtk::ToggleButton());
        fbRejected->set_image(*Gtk::manage(new RTImage("flag-reject", Gtk::ICON_SIZE_MENU)));
        fbRejected->set_relief(Gtk::RELIEF_NONE);
        fbRejected->set_tooltip_markup(M("FILEBROWSER_SHOWREJECTEDHINT"));
        connectToggle(fbRejected);
        filterBar->pack_start(*fbRejected, Gtk::PACK_SHRINK);

        Gtk::Separator* fsep3 = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL));
        filterBar->pack_start(*fsep3, Gtk::PACK_SHRINK);

        // Search entry
        fbSearchEntry = Gtk::manage(new Gtk::Entry());
        fbSearchEntry->set_placeholder_text(M("EDITOR_FILTER_SEARCH_PLACEHOLDER"));
        fbSearchEntry->set_width_chars(15);
        fbSearchEntry->signal_changed().connect(sigc::mem_fun(*this, &EditorPanel::filterBarChanged));
        filterBar->pack_start(*fbSearchEntry, Gtk::PACK_SHRINK);

        // Filetype filter dropdown
        auto* fsep4 = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL));
        filterBar->pack_start(*fsep4, Gtk::PACK_SHRINK);

        fbFiletypeButton_ = Gtk::manage(new Gtk::MenuButton());
        fbFiletypeButton_->set_label(M("FILEBROWSER_FILETYPE_ALL"));
        fbFiletypeButton_->set_relief(Gtk::RELIEF_NONE);
        fbFiletypeButton_->set_tooltip_markup(M("FILEBROWSER_FILETYPE_TOOLTIP"));

        fbFiletypePopover_ = Gtk::manage(new Gtk::Popover(*fbFiletypeButton_));
        fbFiletypeBox_ = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 4));
        fbFiletypeBox_->set_margin_start(10);
        fbFiletypeBox_->set_margin_end(10);
        fbFiletypeBox_->set_margin_top(8);
        fbFiletypeBox_->set_margin_bottom(8);
        fbFiletypeBox_->set_size_request(140, -1);

        fbFiletypeAllCheck_ = Gtk::manage(new Gtk::CheckButton(M("FILEBROWSER_FILETYPE_SELECTALL")));
        fbFiletypeAllCheck_->set_active(true);
        fbFiletypeAllCheck_->signal_toggled().connect(sigc::mem_fun(*this, &EditorPanel::onEditorFiletypeAllToggled));
        fbFiletypeBox_->pack_start(*fbFiletypeAllCheck_, Gtk::PACK_SHRINK);
        fbFiletypeBox_->pack_start(*Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_HORIZONTAL)), Gtk::PACK_SHRINK);

        fbFiletypeDefaultCheck_ = Gtk::manage(new Gtk::CheckButton(M("FILEBROWSER_FILETYPE_DEFAULT")));
        fbFiletypeDefaultCheck_->set_tooltip_markup(M("FILEBROWSER_FILETYPE_DEFAULT_TOOLTIP"));
        fbFiletypeDefaultCheck_->signal_toggled().connect(sigc::mem_fun(*this, &EditorPanel::onEditorFiletypeDefaultToggled));
        fbFiletypeBox_->pack_end(*fbFiletypeDefaultCheck_, Gtk::PACK_SHRINK);
        fbFiletypeBox_->pack_end(*Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_HORIZONTAL)), Gtk::PACK_SHRINK);

        fbFiletypePopover_->add(*fbFiletypeBox_);
        fbFiletypePopover_->set_position(Gtk::POS_BOTTOM);
        fbFiletypeButton_->set_popover(*fbFiletypePopover_);

        // Rebuild popover contents each time it opens (syncs with FileCatalog state)
        fbFiletypePopover_->signal_show().connect(sigc::mem_fun(*this, &EditorPanel::rebuildEditorFiletypePopover));

        filterBar->pack_start(*fbFiletypeButton_, Gtk::PACK_SHRINK);
        editorPhotoTagFilter_ = Gtk::manage(new PhotoTagFilter());
        editorPhotoTagFilter_->changed().connect([this]() { if (!filterBarBlockSignals) applyEditorFilter(); });
        filterBar->pack_start(*editorPhotoTagFilter_, Gtk::PACK_SHRINK);
        editorPhotoTagFilter_->setEditAction(M("TAGS_EDIT"), [this]() {
            if (!fname.empty()) editPhotoTags(dynamic_cast<Gtk::Window*>(get_toplevel()), {fname});
        });

        filterBarRevealer = Gtk::manage(new Gtk::Revealer());
        filterBarRevealer->set_transition_type(Gtk::REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
        steep::motion::configureRevealer(*filterBarRevealer);
        filterBarRevealer->add(*filterBar);
        filterBarRevealer->set_reveal_child(false);

        editbox->pack_start(*filterBarRevealer, Gtk::PACK_SHRINK, 0);
    }

    // Image area goes directly in editbox; sidebars will overlay at hpanedr level
    beforeAfterBox->set_vexpand(true);
    editbox->pack_start(*beforeAfterBox, Gtk::PACK_EXPAND_WIDGET, 0);
    setExpandAlignProperties(leftbox, false, true, Gtk::ALIGN_START, Gtk::ALIGN_FILL);
    leftbox->set_size_request(options.dirBrowserWidth, -1);

    // build right side panel
    const int rightPanelWidth = editorToolPanelWidth();
    const int rightPanelContentWidth = editorToolPanelContentWidth();
    vboxright = new FixedWidthBox(rightPanelWidth);

    vsubboxright = new Gtk::Box (Gtk::ORIENTATION_VERTICAL, 0);
//    int rightsize = options.fontSize * 44;
//    vsubboxright->set_size_request (rightsize, rightsize - 50);
    vsubboxright->set_size_request(rightPanelWidth, -1);
    vsubboxright->set_hexpand(false);
    vsubboxright->set_halign(Gtk::ALIGN_FILL);
    tpc->modeButtonBar->set_size_request(rightPanelWidth, -1);
    tpc->modeStack->set_size_request(rightPanelContentWidth, -1);
    tpc->modeStack->set_hexpand(true);
    tpc->modeStack->set_halign(Gtk::ALIGN_FILL);

    // The summary is the fixed lower edge of the upward metadata reveal.
    exifInfo = Gtk::manage(new Gtk::Label());
    exifInfo->set_name("ExifInfoLabel");
    exifInfo->set_markup("<span size='small'>  </span>");
    exifInfo->set_halign(Gtk::ALIGN_CENTER);
    steepui::useTabularNumerals(*exifInfo);
    exifInfo->set_margin_top(2);
    exifInfo->set_margin_bottom(2);

    // Only the plot sits behind the reveal. Scope controls have their own
    // row below the summary, outside the overlay's paint and input region.
    exifDetail_ = Gtk::manage(new Gtk::Label());
    exifDetail_->set_name("ExifInfoLabel");
    exifDetail_->set_halign(Gtk::ALIGN_CENTER);
    exifDetail_->set_justify(Gtk::JUSTIFY_CENTER);
    exifDetail_->set_line_wrap(true);
    exifDetail_->set_line_wrap_mode(Pango::WRAP_WORD_CHAR);
    exifDetail_->set_max_width_chars(30);

    Gtk::Box* exifDetailBox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 0));
    exifDetailBox->set_name("ExifDetailOverlay");
    exifDetailBox->pack_start(*exifDetail_, Gtk::PACK_SHRINK);

    auto* exifDetailScroll = Gtk::manage(new Gtk::ScrolledWindow());
    exifDetailScroll->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    exifDetailScroll->set_shadow_type(Gtk::SHADOW_NONE);
    exifDetailScroll->set_propagate_natural_height(true);
    exifDetailScroll->set_max_content_height(RTScalable::scalePixelSize(148));
    exifDetailScroll->add(*exifDetailBox);

    Gtk::EventBox* exifDetailEventBox = Gtk::manage(new Gtk::EventBox());
    exifDetailEventBox->set_visible_window(false);
    exifDetailEventBox->add(*exifDetailScroll);
    exifDetailEventBox->add_events(Gdk::ENTER_NOTIFY_MASK | Gdk::LEAVE_NOTIFY_MASK);

    exifDetailRevealer_ = Gtk::manage(new Gtk::Revealer());
    exifDetailRevealer_->set_transition_type(Gtk::REVEALER_TRANSITION_TYPE_SLIDE_UP);
    steep::motion::configureRevealer(*exifDetailRevealer_);
    exifDetailRevealer_->set_reveal_child(false);
    exifDetailRevealer_->set_valign(Gtk::ALIGN_END);
    exifDetailRevealer_->set_halign(Gtk::ALIGN_FILL);
    exifDetailRevealer_->add(*exifDetailEventBox);

    const auto openExifDetail = [this]() {
        exifDetailCloseTimer_.disconnect();
        if (exifDetailRevealer_->get_reveal_child() || exifDetailOpenTimer_.connected()) {
            return;
        }
        exifDetailOpenTimer_ = Glib::signal_timeout().connect([this]() -> bool {
            if (!exifDetail_->get_text().empty()) exifDetailRevealer_->set_reveal_child(true);
            return false;
        }, 120);
    };
    const auto scheduleExifDetailClose = [this]() {
        exifDetailOpenTimer_.disconnect();
        exifDetailCloseTimer_.disconnect();
        exifDetailCloseTimer_ = Glib::signal_timeout().connect([this]() -> bool {
            if (exifDetailRevealer_) {
                exifDetailRevealer_->set_reveal_child(false);
            }
            return false;
        }, 180);
    };

    exifDetailEventBox->signal_enter_notify_event().connect([openExifDetail](GdkEventCrossing*) -> bool {
        openExifDetail();
        return false;
    });
    exifDetailEventBox->signal_leave_notify_event().connect([scheduleExifDetailClose](GdkEventCrossing* ev) -> bool {
        if (ev->detail != GDK_NOTIFY_INFERIOR) {
            scheduleExifDetailClose();
        }
        return false;
    });

    Gtk::EventBox* exifInfoEventBox = Gtk::manage(new Gtk::EventBox());
    exifInfoEventBox->set_name("ExifInfoStrip");
    exifInfoEventBox->add(*exifInfo);
    exifInfoEventBox->set_visible_window(false);
    exifInfoEventBox->add_events(Gdk::ENTER_NOTIFY_MASK | Gdk::LEAVE_NOTIFY_MASK);
    exifInfoEventBox->signal_enter_notify_event().connect([openExifDetail](GdkEventCrossing*) -> bool {
        openExifDetail();
        return false;
    });
    exifInfoEventBox->signal_leave_notify_event().connect([scheduleExifDetailClose](GdkEventCrossing* ev) -> bool {
        if (ev->detail != GDK_NOTIFY_INFERIOR) {
            scheduleExifDetailClose();
        }
        return false;
    });
    exifInfoUnmapConn_ = exifInfoEventBox->signal_unmap().connect([this]() {
        exifDetailOpenTimer_.disconnect();
        exifDetailCloseTimer_.disconnect();
        exifDetailRevealer_->set_reveal_child(false);
    });
    // Row for histogram (when positioned on the right side). Wrapped in an
    // overlay so the EXIF detail block can expand up OVER it on hover.
    histogramRow_ = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
    histogramRow_->set_margin_top(0);
    histogramRow_->set_margin_bottom(0);
    Gtk::Overlay* histOverlay = Gtk::manage(new Gtk::Overlay());
    histOverlay->add(*histogramRow_);
    histOverlay->add_overlay(*exifDetailRevealer_);
    vsubboxright->pack_start(*histOverlay, Gtk::PACK_SHRINK);

    // EXIF info between histogram and mode bar
    exifInfo->set_margin_top(0);
    exifInfo->set_margin_bottom(0);
    vsubboxright->pack_start(*exifInfoEventBox, Gtk::PACK_SHRINK);
    histogramControlsRow_ = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 0));
    vsubboxright->pack_start(*histogramControlsRow_, Gtk::PACK_SHRINK);

    // Mode button bar + stack
    vsubboxright->pack_start (*tpc->modeButtonBar, Gtk::PACK_SHRINK, 0);
    vsubboxright->pack_start (*tpc->modeStack);

    // Add PresetListPanel's scrolled window directly to the mode stack as "presets"
    tpc->modeStack->add(*presetListPanel->getWidget(), "presets");

    vboxright->pack_start (*vsubboxright);

    // Save buttons
    Gtk::Grid *iops = Gtk::manage(new Gtk::Grid());
    iops->set_name ("IopsPanel");
    iops->set_orientation (Gtk::ORIENTATION_HORIZONTAL);
    iops->set_row_spacing (2);
    iops->set_column_spacing (2);

    Gtk::Image *saveButtonImage =  Gtk::manage (new RTImage ("save", Gtk::ICON_SIZE_LARGE_TOOLBAR));
    saveimgas = Gtk::manage (new Gtk::Button ());
    saveimgas->set_relief(Gtk::RELIEF_NONE);
    saveimgas->add (*saveButtonImage);
    saveimgas->set_tooltip_markup (M ("MAIN_BUTTON_SAVE_TOOLTIP"));
    setExpandAlignProperties (saveimgas, false, false, Gtk::ALIGN_CENTER, Gtk::ALIGN_FILL);

    Gtk::Image *queueButtonImage = Gtk::manage (new RTImage ("gears", Gtk::ICON_SIZE_LARGE_TOOLBAR));
    queueimg = Gtk::manage (new Gtk::Button ());
    queueimg->set_relief(Gtk::RELIEF_NONE);
    queueimg->add (*queueButtonImage);
    queueimg->set_tooltip_markup (M ("MAIN_BUTTON_PUTTOQUEUE_TOOLTIP"));
    setExpandAlignProperties (queueimg, false, false, Gtk::ALIGN_CENTER, Gtk::ALIGN_FILL);

    send_to_external = Gtk::manage(new PopUpButton("", false));
    send_to_external->set_tooltip_text(M("MAIN_BUTTON_SENDTOEDITOR_TOOLTIP"));
    send_to_external->setEmptyImage("palette-brush");
    setExpandAlignProperties(send_to_external->buttonGroup, false, false, Gtk::ALIGN_CENTER, Gtk::ALIGN_FILL);
    updateExternalEditorWidget(
        options.externalEditorIndex >= 0 ? options.externalEditorIndex : options.externalEditors.size(),
        options.externalEditors
    );
    send_to_external->show();

    // Status box
    progressLabel = Gtk::manage (new MyProgressBar (300));
    progressLabel->set_show_text (true);
    setExpandAlignProperties (progressLabel, true, false, Gtk::ALIGN_START, Gtk::ALIGN_FILL);
    progressLabel->set_fraction (0.0);
    progressLabel->set_no_show_all(true);
    progressLabel->hide();

    // tbRightPanel_1
    tbRightPanel_1 = Gtk::manage(new Gtk::ToggleButton());
    iRightPanel_1_Show = new RTImage ("panel-to-left", Gtk::ICON_SIZE_LARGE_TOOLBAR);
    iRightPanel_1_Hide = new RTImage ("panel-to-right", Gtk::ICON_SIZE_LARGE_TOOLBAR);
    tbRightPanel_1->set_relief (Gtk::RELIEF_NONE);
    tbRightPanel_1->set_active (true);
    tbRightPanel_1->set_tooltip_markup (M ("MAIN_TOOLTIP_SHOWHIDERP1"));
    // Retired from the bottom bar in favour of the right edge grip
    tbRightPanel_1->set_no_show_all (true);
    tbRightPanel_1->hide ();
    tbRightPanel_1->set_image (*iRightPanel_1_Hide);
    setExpandAlignProperties (tbRightPanel_1, false, false, Gtk::ALIGN_CENTER, Gtk::ALIGN_FILL);

    // ShowHideSidePanels
    tbShowHideSidePanels = Gtk::manage(new Gtk::ToggleButton());
    iShowHideSidePanels = new RTImage ("crossed-arrows-out", Gtk::ICON_SIZE_LARGE_TOOLBAR);
    iShowHideSidePanels_exit = new RTImage ("crossed-arrows-in", Gtk::ICON_SIZE_LARGE_TOOLBAR);
    tbShowHideSidePanels->set_relief (Gtk::RELIEF_NONE);
    tbShowHideSidePanels->set_active (false);
    tbShowHideSidePanels->set_tooltip_markup (M ("MAIN_BUTTON_SHOWHIDESIDEPANELS_TOOLTIP"));
    tbShowHideSidePanels->set_image (*iShowHideSidePanels);
    setExpandAlignProperties (tbShowHideSidePanels, false, false, Gtk::ALIGN_CENTER, Gtk::ALIGN_FILL);

    navPrev = navNext = navSync = nullptr;

    if (!App::get().isSimpleEditor() && !options.tabbedUI) {
        // Navigation buttons — smaller icons, centered in toolbar
        Gtk::Image *navPrevImage = Gtk::manage (new RTImage ("nav-prev", Gtk::ICON_SIZE_SMALL_TOOLBAR));
        navPrev = Gtk::manage (new Gtk::Button ());
        navPrev->add (*navPrevImage);
        navPrev->set_relief (Gtk::RELIEF_NONE);
        navPrev->set_tooltip_markup (M ("MAIN_BUTTON_NAVPREV_TOOLTIP"));
        setExpandAlignProperties (navPrev, false, false, Gtk::ALIGN_CENTER, Gtk::ALIGN_CENTER);

        Gtk::Image *navNextImage = Gtk::manage (new RTImage ("nav-next", Gtk::ICON_SIZE_SMALL_TOOLBAR));
        navNext = Gtk::manage (new Gtk::Button ());
        navNext->add (*navNextImage);
        navNext->set_relief (Gtk::RELIEF_NONE);
        navNext->set_tooltip_markup (M ("MAIN_BUTTON_NAVNEXT_TOOLTIP"));
        setExpandAlignProperties (navNext, false, false, Gtk::ALIGN_CENTER, Gtk::ALIGN_CENTER);

    }

    // ==================  PACKING THE BOTTOM WIDGETS =================
    // Layout: [left section] <expand> [centered nav] <expand> [right section]

    // Color management toolbar (buttons moved to Options menu, but keep object alive)
    colorMgmtToolBar.reset (new ColorManagementToolbar (ipc));

    (void)iops;  // grid layout retired — a true center widget below

    // The nav/zoom cluster is a real GtkBox center widget: it stays put no
    // matter how the left (progress bar) or right content changes width.
    // Spacer-based centering shifted it whenever a side section resized.
    Gtk::Box* iopsRow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 2));
    iopsRow->set_name ("IopsPanel");

    // --- Left section ---
    iopsRow->pack_start(*hidehp, Gtk::PACK_SHRINK);
    // send_to_external moved to filmstrip action bar
    // Fixed-width holder so the progress bar's show/hide is layout-neutral
    {
        auto* progressHolder = Gtk::manage(new Gtk::Box());
        progressHolder->set_size_request(300, -1);
        progressHolder->pack_start(*progressLabel, Gtk::PACK_SHRINK);
        iopsRow->pack_start(*progressHolder, Gtk::PACK_SHRINK);
    }

    // --- Centered navigation buttons with zoom panel in center ---
    {
        Gtk::Box* navCluster = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 2));
        if (!App::get().isSimpleEditor() && !options.tabbedUI) {
            navCluster->pack_start(*navPrev, Gtk::PACK_SHRINK);
        }
        navCluster->pack_start(*iareapanel->imageArea->zoomPanel, Gtk::PACK_SHRINK);
        if (!App::get().isSimpleEditor() && !options.tabbedUI) {
            navCluster->pack_start(*navNext, Gtk::PACK_SHRINK);
        }
        iopsRow->set_center_widget(*navCluster);
    }

    // --- Right section ---
    iopsRow->pack_end(*tbRightPanel_1, Gtk::PACK_SHRINK);

    MyScrolledToolbar *stb2 = Gtk::manage(new MyScrolledToolbar());
    stb2->set_name("EditorToolbarBottom");
    stb2->add(*iopsRow);

    editbox->pack_start (*stb2, Gtk::PACK_SHRINK, 0);
    editorToolbarBottom_ = stb2;
    editbox->show_all ();

    // build screen
    hpanedr = Gtk::manage (new Gtk::Overlay ());
    hpanedr->set_name ("EditorRightPaned");
    leftbox->reference ();
    vboxright->reference ();
    vboxright->set_name ("EditorModules");

    fPanel = filePanel;

    if (filePanel && filePanel->fileCatalog) {
        // The globe in this filter bar follows the browser's (a mem_fun, so
        // the connection goes with this panel).
        filePanel->fileCatalog->signalGlobalScopeChanged().connect(
            sigc::mem_fun(*this, &EditorPanel::onGlobalScopeChanged));
        // The editor can be built after startup (RTWindow::ensureEditor):
        // take the scope as it is now, not only its later changes.
        onGlobalScopeChanged(filePanel->fileCatalog->isGlobalScope());
    }

    if (filePanel && tpc) {
        FilePanel* const fp = filePanel;
        tpc->setDoubleExposureBrowserFilterProvider([fp]() {
            return fp->fileCatalog ? fp->fileCatalog->getFilter() : BrowserFilter();
        });
        tpc->setDoubleExposureBrowserDirProvider([fp]() {
            return fp->fileCatalog ? fp->fileCatalog->lastSelectedDir() : Glib::ustring();
        });
        tpc->setDoubleExposureOpenPartnerHandler([fp](const Glib::ustring& path, const Glib::ustring& anchor) {
            if (fp->fileCatalog) {
                fp->fileCatalog->openPartnerForEditing(path, anchor);
            }
        });
    }

    if (filePanel) {
        catalogPane = new Gtk::Box(Gtk::ORIENTATION_VERTICAL);
        catalogPane->set_name("EditorFilmstripPane");
        // Size to fit one row of filmstrip thumbnails without vertical
        // scrollbar. Cap matches the filmstrip size slider maximum.
        int filmstripHeight = std::min(options.thumbSizeTab, 220);
        filmstripFullHeight_ = filmstripHeight;
        // Inset filmstrip so sidebars don't overlap its content
        catalogPane->set_margin_start(options.editorShowLeftSidebar ? options.dirBrowserWidth : 0);
        catalogPane->set_margin_end(editorToolPanelInsetWidth());
        catalogPane->set_vexpand(false);
        catalogPane->set_valign(Gtk::ALIGN_START);
        // Pack filmstrip directly into editbox as its first child (before the toolbar)
        editbox->pack_start(*catalogPane, false, false, 0);
        editbox->reorder_child(*catalogPane, 0);
        // Honour the top/bottom preference. Done again at the end of the
        // constructor, once the title label exists to travel with it.
        catalogPane->set_valign(options.filmstripAtBottom ? Gtk::ALIGN_END : Gtk::ALIGN_START);

        // Browser title pinned above the filmstrip (toggled from the title's
        // right-click menu in the file browser). Lives in editbox, NOT inside
        // catalogPane: RTWindow only moves the filmstrip into catalogPane
        // when it has no children, so catalogPane must stay exclusively the
        // filmstrip's slot.
        editorTitleLabel_ = Gtk::manage(new Gtk::Label());
        editorTitleLabel_->set_name("BrowserPathTitle");
        editorTitleLabel_->set_ellipsize(Pango::ELLIPSIZE_MIDDLE);
        editorTitleLabel_->set_max_width_chars(60);
        editorTitleLabel_->set_halign(Gtk::ALIGN_CENTER);
        editorTitleLabel_->set_no_show_all(true);
        editbox->pack_start(*editorTitleLabel_, Gtk::PACK_SHRINK, 0);
        editbox->reorder_child(*editorTitleLabel_, 0);

        editorTitleConn_ = FileCatalog::browserTitleChanged().connect(
            sigc::mem_fun(*this, &EditorPanel::updateEditorTitleLabel));
        if (fPanel && fPanel->fileCatalog) {
            updateEditorTitleLabel(fPanel->fileCatalog->getBrowserTitleText(),
                                   fPanel->fileCatalog->getBrowserTitleTooltip());
        }
    }

    // Both the strip and its title exist now, so settle their placement.
    applyFilmstripPlacement();

    // Album grid view
    albumViewBox_ = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    albumViewBox_->set_name("AlbumView");

    // Album view header bar
    albumViewHeader_ = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
    albumViewHeader_->set_name("AlbumViewHeader");

    Gtk::Button* backBtn = Gtk::manage(new Gtk::Button());
    backBtn->set_image(*Gtk::manage(new RTImage("arrow2-left", Gtk::ICON_SIZE_LARGE_TOOLBAR)));
    backBtn->set_relief(Gtk::RELIEF_NONE);
    backBtn->set_tooltip_text(M("ALBUM_VIEW_BACK"));
    backBtn->signal_clicked().connect(sigc::mem_fun(*this, &EditorPanel::closeAlbumView));
    albumViewHeader_->pack_start(*backBtn, Gtk::PACK_SHRINK);

    // Album view styling lives in themes/common/widgets.css (#AlbumViewHeader etc.)

    // View mode segmented control (Grid | Fit | Collage) — left side after back button
    {
        albumModeGrid_ = Gtk::manage(new Gtk::RadioButton(albumModeGroup_));
        albumModeGrid_->set_mode(false);
        albumModeGrid_->set_image(*Gtk::manage(new RTImage("album-view-grid", Gtk::ICON_SIZE_MENU)));
        albumModeGrid_->set_tooltip_text(M("ALBUM_VIEW_MODE_GRID"));
        albumModeGrid_->set_active(true);

        albumModeFit_ = Gtk::manage(new Gtk::RadioButton(albumModeGroup_));
        albumModeFit_->set_mode(false);
        albumModeFit_->set_image(*Gtk::manage(new RTImage("album-view-fit", Gtk::ICON_SIZE_MENU)));
        albumModeFit_->set_tooltip_text(M("ALBUM_VIEW_MODE_FIT"));

        albumModeCollage_ = Gtk::manage(new Gtk::RadioButton(albumModeGroup_));
        albumModeCollage_->set_mode(false);
        albumModeCollage_->set_image(*Gtk::manage(new RTImage("album-view-collage", Gtk::ICON_SIZE_MENU)));
        albumModeCollage_->set_tooltip_text(M("ALBUM_VIEW_MODE_COLLAGE"));

        Gtk::Box* modeBox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
        modeBox->get_style_context()->add_class("linked");
        modeBox->pack_start(*albumModeGrid_, Gtk::PACK_SHRINK);
        modeBox->pack_start(*albumModeFit_, Gtk::PACK_SHRINK);
        modeBox->pack_start(*albumModeCollage_, Gtk::PACK_SHRINK);

        albumModeGrid_->signal_toggled().connect(sigc::mem_fun(*this, &EditorPanel::albumViewModeChanged));
        albumModeFit_->signal_toggled().connect(sigc::mem_fun(*this, &EditorPanel::albumViewModeChanged));
        albumModeCollage_->signal_toggled().connect(sigc::mem_fun(*this, &EditorPanel::albumViewModeChanged));

        albumViewHeader_->pack_start(*modeBox, Gtk::PACK_SHRINK);
    }

    // Info toggle button
    albumInfoToggle_ = Gtk::manage(new Gtk::ToggleButton());
    albumInfoToggle_->set_image(*Gtk::manage(new RTImage("info", Gtk::ICON_SIZE_MENU)));
    albumInfoToggle_->set_relief(Gtk::RELIEF_NONE);
    albumInfoToggle_->set_tooltip_text(M("ALBUM_VIEW_INFO_TOGGLE"));
    albumInfoToggle_->set_active(albumShowInfo_);
    albumInfoToggle_->signal_toggled().connect(sigc::mem_fun(*this, &EditorPanel::albumInfoToggled));
    albumViewHeader_->pack_start(*albumInfoToggle_, Gtk::PACK_SHRINK);

    // Zoom slider
    { auto* zs = Gtk::manage(new MyHScale()); zs->setZoomStyle(true); albumZoomSlider_ = zs; }
    albumZoomSlider_->set_range(60, 400);
    albumZoomSlider_->set_value(albumThumbHeight_);
    albumZoomSlider_->set_draw_value(false);
    albumZoomSlider_->set_size_request(120, -1);
    albumZoomConn_ = albumZoomSlider_->signal_value_changed().connect(sigc::mem_fun(*this, &EditorPanel::albumZoomChanged));
    albumViewHeader_->pack_start(*albumZoomSlider_, Gtk::PACK_SHRINK);

    // Album sort button
    {
        albumSortBtn_ = Gtk::manage(new Gtk::MenuButton());
        albumSortBtn_->set_image(*Gtk::manage(new RTImage("menu-sort", Gtk::ICON_SIZE_MENU)));
        albumSortBtn_->set_relief(Gtk::RELIEF_NONE);
        albumSortBtn_->set_tooltip_markup(M("FILEBROWSER_POPUPSORTBY"));

        // Built through the popup factory (GTK4 seam + Windows popup hygiene).
        albumSortPopup_ = std::make_unique<steepui::PopupMenu>();

        const auto& opts = App::get().options();

        const auto orderItems = albumSortPopup_->addRadioGroup(
            {M("SORT_ASCENDING"), M("SORT_DESCENDING")},
            opts.sortDescending ? 1 : 0,
            [this](int) { albumSortChanged(); });
        albumSortOrder_[0] = orderItems[0];
        albumSortOrder_[1] = orderItems[1];

        albumSortPopup_->addSeparator();

        const auto methodItems = albumSortPopup_->addRadioGroup(
            {M("SORT_BY_NAME"), M("SORT_BY_DATE"), M("SORT_BY_EXIF"),
             M("SORT_BY_RANK"), M("SORT_BY_LABEL"), M("SORT_BY_FILETYPE")},
            (opts.sortMethod >= 0 && opts.sortMethod < Options::SORT_METHOD_COUNT) ? opts.sortMethod : 0,
            [this](int) { albumSortChanged(); });
        for (int i = 0; i < Options::SORT_METHOD_COUNT; i++) {
            albumSortMethod_[i] = methodItems[i];
        }

        albumSortPopup_->attachTo(*albumSortBtn_);
        albumViewHeader_->pack_start(*albumSortBtn_, Gtk::PACK_SHRINK);
    }

    // Album name — right side, expands to fill
    albumNameLabel_ = Gtk::manage(new Gtk::Label());
    albumNameLabel_->set_halign(Gtk::ALIGN_END);
    albumViewHeader_->pack_start(*albumNameLabel_, Gtk::PACK_EXPAND_WIDGET);

    // Photo count — far right
    albumCountLabel_ = Gtk::manage(new Gtk::Label());
    albumCountLabel_->set_halign(Gtk::ALIGN_END);
    albumViewHeader_->pack_end(*albumCountLabel_, Gtk::PACK_SHRINK);
    albumPhotoTagFilter_ = Gtk::manage(new PhotoTagFilter());
    albumPhotoTagFilter_->changed().connect(sigc::mem_fun(*this, &EditorPanel::applyAlbumTagFilter));
    albumViewHeader_->pack_start(*albumPhotoTagFilter_, Gtk::PACK_SHRINK);
    auto* tagAlbum = Gtk::manage(new Gtk::Button(M("TAGS_EDIT_VISIBLE")));
    tagAlbum->set_relief(Gtk::RELIEF_NONE);
    tagAlbum->signal_clicked().connect([this]() {
        editPhotoTags(dynamic_cast<Gtk::Window*>(get_toplevel()), currentAlbumFiles_);
    });
    albumViewHeader_->pack_start(*tagAlbum, Gtk::PACK_SHRINK);

    albumViewBox_->pack_start(*albumViewHeader_, Gtk::PACK_SHRINK);
    albumViewBox_->pack_start(*Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_HORIZONTAL)), Gtk::PACK_SHRINK);

    // Album view thumbnail grid
    albumViewScrolled_ = Gtk::manage(new Gtk::ScrolledWindow());
    albumViewScrolled_->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);

    albumViewGrid_ = Gtk::manage(new Gtk::FlowBox());
    albumViewGrid_->set_name("AlbumViewGrid");
    albumViewGrid_->set_homogeneous(true);
    albumViewGrid_->set_column_spacing(4);
    albumViewGrid_->set_row_spacing(4);
    albumViewGrid_->set_min_children_per_line(1);
    albumViewGrid_->set_max_children_per_line(50);
    albumViewGrid_->set_selection_mode(Gtk::SELECTION_SINGLE);
    albumViewGrid_->set_activate_on_single_click(false);
    albumViewGrid_->set_valign(Gtk::ALIGN_START);

    // Double-click to open image from grid (defer cacheMgr work off main thread)
    albumViewGrid_->signal_child_activated().connect([this](Gtk::FlowBoxChild* child) {
        int idx = child->get_index();
        if (idx < 0 || idx >= static_cast<int>(currentAlbumFiles_.size())) return;
        Glib::ustring filePath = currentAlbumFiles_[idx];
        hideAlbumView();
        std::thread([this, filePath]() {
            Thumbnail* thm = cacheMgr->getEntry(filePath);
            if (thm) {
                Glib::signal_idle().connect_once([this, thm]() {
                    if (fPanel && fPanel->fileCatalog) {
                        fPanel->fileCatalog->openRequested({thm});
                    } else {
                        thm->decreaseRef();
                    }
                });
            }
        }).detach();
    });

    // Collage DrawingArea
    albumCollageArea_ = Gtk::manage(new Gtk::DrawingArea());
    albumCollageArea_->set_name("AlbumCollageArea");
    albumCollageArea_->signal_draw().connect(sigc::mem_fun(*this, &EditorPanel::onCollageAreaDraw));
    albumCollageArea_->add_events(Gdk::BUTTON_PRESS_MASK);
    albumCollageArea_->signal_button_press_event().connect(sigc::mem_fun(*this, &EditorPanel::onCollageAreaClick));

    // Stack to switch between FlowBox grid and Collage DrawingArea
    albumGridStack_ = Gtk::manage(new Gtk::Stack());
    albumGridStack_->set_transition_type(Gtk::STACK_TRANSITION_TYPE_CROSSFADE);
    steep::motion::configureStack(*albumGridStack_, steep::motion::Duration::Standard);
    albumGridStack_->add(*albumViewGrid_, "grid");
    albumGridStack_->add(*albumCollageArea_, "collage");
    albumGridStack_->set_visible_child("grid");

    albumViewScrolled_->add(*albumGridStack_);
    albumViewBox_->pack_start(*albumViewScrolled_);

    // Wrap editor view and album view in a Gtk::Stack
    albumViewStack_ = Gtk::manage(new Gtk::Stack());
    albumViewStack_->set_transition_type(Gtk::STACK_TRANSITION_TYPE_CROSSFADE);
    steep::motion::configureStack(*albumViewStack_, steep::motion::Duration::Standard);
    albumViewStack_->add(*editbox, "editor");
    albumViewStack_->add(*albumViewBox_, "album");
    albumViewStack_->set_visible_child("editor");

    // Overlay layout: image area fills everything, sidebars float at edges
    hpanedr->add(*albumViewStack_);

    if (!options.editorShowLeftSidebar) {
        // Actually hide, not just park off-screen: some GTK builds (the
        // Linux AppImage's) clamp negative overlay allocations to 0, which
        // left the "collapsed" sidebar fully visible at startup.
        leftbox->hide();
        leftbox->set_no_show_all(true);
        leftAnimFraction_ = 0.0;
    }

    // Whatever inset the floating left sidebar needs, take it from the sidebar
    // itself rather than from a copy of options.dirBrowserWidth made here: the
    // width can change from the file browser afterwards, and a stale copy puts
    // the filmstrip -- most visibly the scrollbar along its bottom edge --
    // underneath the sidebar.
    leftbox->signal_size_allocate().connect(
    [this](Gtk::Allocation& allocation) {
        applyLeftSidebarInset(leftbox->get_visible() ? allocation.get_width() : 0);
    });

    // Sidebars float at full height over the entire editor (filmstrip + image)
    hpanedr->add_overlay(*leftbox);
    hpanedr->add_overlay(*vboxright);

    // Force overlay children to span the full height of the overlay
    hpanedr->signal_get_child_position().connect(
        [this](Gtk::Widget* child, Gdk::Rectangle& alloc) -> bool {
            int overlayW = hpanedr->get_allocated_width();
            int overlayH = hpanedr->get_allocated_height();
            int minW = 0, natW = 0;
            child->get_preferred_width(minW, natW);

            // Offset sidebars from bottom toolbar so toggle buttons stay accessible
            int botOff = editorToolbarBottom_ ? editorToolbarBottom_->get_allocated_height() : 0;
            int sideH = std::max(1, overlayH - botOff);

            if (child == leftbox) {
                // Slide left sidebar in/out from the left edge (the fraction
                // arrives already eased from steep::motion)
                int slideOffset = static_cast<int>(natW * (1.0 - leftAnimFraction_));
                alloc.set_x(-slideOffset);
                alloc.set_y(0);
                alloc.set_width(natW);
                alloc.set_height(sideH);
                return true;
            } else if (child == vboxright) {
                const int panelW = std::min(natW, overlayW);
                // Show/hide via the sidebar button
                int slideOffset = static_cast<int>(panelW * (1.0 - rightAnimFraction_));
                alloc.set_x(overlayW - panelW + slideOffset);
                alloc.set_y(0);
                alloc.set_width(panelW);
                alloc.set_height(sideH);
                return true;
            }
            const int gripW = 8;

            // Both sidebar borders are tracked through the same fractions the
            // panels use, so a grip stays glued to a moving edge.
            int leftEdgeX = 0;

            if (leftbox && leftbox->get_visible()) {
                int lminW = 0, lnatW = 0;
                leftbox->get_preferred_width(lminW, lnatW);
                leftEdgeX = static_cast<int>(lnatW * leftAnimFraction_);
            }

            int rightEdgeX = overlayW;

            if (vboxright && vboxright->get_visible()) {
                int rminW = 0, rnatW = 0;
                vboxright->get_preferred_width(rminW, rnatW);
                const int panelW = std::min(rnatW, overlayW);
                rightEdgeX = overlayW - static_cast<int>(panelW * rightAnimFraction_);
            }

            // Top of the image canvas. The grips start there, so they never
            // reach up into the filmstrip or the toolbar.
            int canvasTop = 0;

            if (beforeAfterBox && beforeAfterBox->get_realized() && hpanedr->get_realized()) {
                int tx = 0, ty = 0;
                if (beforeAfterBox->translate_coordinates(*hpanedr, 0, 0, tx, ty)) {
                    canvasTop = rtengine::LIM(ty, 0, sideH);
                }
            }

            if (child == leftEdgeGrip_) {
                alloc.set_x(leftEdgeX);
                alloc.set_y(canvasTop);
                alloc.set_width(gripW);
                alloc.set_height(std::max(1, sideH - canvasTop));
                return true;
            } else if (child == rightEdgeGrip_) {
                alloc.set_x(std::max(0, rightEdgeX - gripW));
                alloc.set_y(canvasTop);
                alloc.set_width(gripW);
                alloc.set_height(std::max(1, sideH - canvasTop));
                return true;
            }

            return false;
        }, false);

    // Keep the filmstrip grip in normal layout, outside catalogPane. An
    // overlay anchored from the canvas can lag a collapse/reparent allocation
    // and leave its input window behind or under the image area's windows.
    if (catalogPane) {
        topEdgeGrip_ = createEdgeGrip(false, M("EDITOR_EDGEGRIP_FILMSTRIP"), [this]() {
            if (tbTopPanel_1) {
                tbTopPanel_1->set_active(!tbTopPanel_1->get_active());
            }
        });
        topEdgeGrip_->set_size_request(-1, 10);
        topEdgeGrip_->set_vexpand(false);
        auto* marker = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_HORIZONTAL));
        marker->set_name("FilmstripGripMarker");
        marker->set_size_request(48, 2);
        marker->set_halign(Gtk::ALIGN_CENTER);
        marker->set_valign(Gtk::ALIGN_CENTER);
        topEdgeGrip_->add(*marker);
        topEdgeGrip_->signal_button_press_event().connect(
            sigc::mem_fun(*this, &EditorPanel::onFilmstripButtonPress), false);
        editbox->pack_start(*topEdgeGrip_, Gtk::PACK_SHRINK);
        applyFilmstripPlacement();
    }

    // The side grips remain overlays along the image canvas, clear of the
    // filmstrip and toolbars. They never cover the filmstrip grip's own row.
    {
        leftEdgeGrip_ = createEdgeGrip (true, M("EDITOR_EDGEGRIP_LEFT"), [this]() {
            if (hidehp) {
                hidehp->set_active(!hidehp->get_active());
            }
        });

        rightEdgeGrip_ = createEdgeGrip (true, M("EDITOR_EDGEGRIP_RIGHT"), [this]() {
            if (tbRightPanel_1) {
                tbRightPanel_1->set_active(!tbRightPanel_1->get_active());
            }
        });

        // Added after the sidebars so they paint above them.
        hpanedr->add_overlay(*leftEdgeGrip_);
        hpanedr->add_overlay(*rightEdgeGrip_);
    }

    retryProfile_ = Gtk::manage(new Gtk::Button());
    retryProfile_->set_no_show_all(true);
    retryProfile_->signal_clicked().connect([this]() {
        if (ipc && openThm && openThm->profileErrors()) {
            saveProfileAsync();
        } else {
            EditorCleanupExecutor::instance().retryFirst(ipc ? openThm : nullptr);
        }
    });
    pack_start(*retryProfile_, Gtk::PACK_SHRINK);
    // The disk worker only publishes a bitmask. Never take the thumbnail
    // lock on a timer or retain the editor after a file switch.
    profileStatusTimer_ = Glib::signal_timeout().connect([this]() {
        Glib::ustring name;
        int errors = ipc && openThm ? openThm->profileErrors() : 0;
        if (errors) {
            name = Glib::path_get_basename(fname);
        } else {
            errors = EditorCleanupExecutor::instance().firstFailure(name);
        }
        if (errors) {
            const auto label = Glib::ustring::compose(M(errors == 1 ? "PROFILE_RETRY_FILE" :
                                 errors == 2 ? "PROFILE_RETRY_CACHE" : "PROFILE_RETRY_BOTH"), name);
            if (retryProfile_->get_label() != label) {
                retryProfile_->set_label(label);
            }
        }
        retryProfile_->set_visible(errors != 0);
        return true;
    }, 750);
    pack_start (*hpanedr);

    updateHistogramPosition (0, options.histogramPosition);

    show_all ();
    /*
        // save as dialog
        if (Glib::file_test (options.lastSaveAsPath, Glib::FILE_TEST_IS_DIR))
            saveAsDialog = new SaveAsDialog (options.lastSaveAsPath);
        else
            saveAsDialog = new SaveAsDialog (safe_get_user_picture_dir());

        saveAsDialog->set_default_size (options.saveAsDialogWidth, options.saveAsDialogHeight);
    */
    // connect listeners
    presetListPanel->setProfileChangeListener (tpc);
    history->setProfileChangeListener (tpc);
    history->setHistoryBeforeLineListener (this);
    tpc->addPParamsChangeListener (presetListPanel);
    tpc->addPParamsChangeListener (history);
    tpc->addPParamsChangeListener (this);
    iareapanel->imageArea->setBeforeLockHandlers (
        [this]() { return isBeforeLocked(); },
        [this](bool locked) { setBeforeLocked(locked); });
    iareapanel->imageArea->setCropGUIListener (tpc->getCropGUIListener());
    iareapanel->imageArea->setPointerMotionListener (navigator);
    iareapanel->imageArea->setImageAreaToolListener (tpc);
    tpc->setLevelingGridCallback([this](bool show) {
        if (iareapanel && iareapanel->imageArea && iareapanel->imageArea->mainCropWindow) {
            iareapanel->imageArea->mainCropWindow->setShowLevelingGrid(show);
        }
    });

    // Wire editor's folder browser to FilePanel's FileCatalog
    if (filePanel && filePanel->fileCatalog) {
        DirBrowser::DirSelectionSignal dirSel = editorDirBrowser_->dirSelected();
        dirSel.connect(sigc::mem_fun(filePanel->fileCatalog, &FileCatalog::dirSelected));
        dirSel.connect(sigc::mem_fun(editorRecentBrowser_, &RecentBrowser::dirSelected));
        dirSel.connect(sigc::mem_fun(editorPlacesBrowser_, &PlacesBrowser::dirSelected));
        dirSel.connect([this](const Glib::ustring& dir, const Glib::ustring&) {
            if (albumBrowser_) albumBrowser_->setCurrentDirectory(dir);

            // If album view is currently visible, refresh it with the new folder
            if (albumViewStack_ && albumViewStack_->get_visible_child_name() == "album") {
                // Scan the directory for image files
                std::vector<Glib::ustring> files;
                const auto& opts = App::get().options();
                try {
                    auto gdir = Gio::File::create_for_path(dir);
                    auto enumerator = gdir->enumerate_children("standard::name,standard::type,standard::is-hidden");
                    while (auto file = enumerator->next_file()) {
                        if (!opts.fbShowHidden && file->is_hidden()) continue;
                        if (file->get_file_type() == Gio::FILE_TYPE_DIRECTORY) continue;
                        const Glib::ustring fname = file->get_name();
                        const auto lastdot = fname.find_last_of('.');
                        if (lastdot >= fname.length() - 1) continue;
                        if (opts.parsedExtensionsSet.find(fname.substr(lastdot + 1).lowercase()) == opts.parsedExtensionsSet.end()) continue;
                        files.push_back(Glib::build_filename(dir, fname));
                    }
                } catch (...) {}
                std::sort(files.begin(), files.end());
                showAlbumView(Glib::path_get_basename(dir), files);
            }
        });
    }
    editorPlacesBrowser_->setDirSelector(sigc::mem_fun(editorDirBrowser_, &DirBrowser::selectDir));
    editorRecentBrowser_->setDirSelector(sigc::mem_fun(editorDirBrowser_, &DirBrowser::selectDir));

    // initialize components
    tpc->readOptions ();

    // connect event handlers
    beforeAfter->signal_toggled().connect ( sigc::mem_fun (*this, &EditorPanel::beforeAfterToggled) );
    // Right-click on the before/after toggle offers the view options
    // (snug-to-divider), same menu as right-clicking the panes themselves
    beforeAfter->signal_button_press_event().connect(
        [this](GdkEventButton* event) -> bool {
            if (event && event->button == 3 && iareapanel && iareapanel->imageArea) {
                iareapanel->imageArea->showBeforeAfterContextMenu();
                return true;
            }
            return false;
        },
        false);
    hidehp->signal_toggled().connect ( sigc::mem_fun (*this, &EditorPanel::hideHistoryActivated) );
    tbRightPanel_1->signal_toggled().connect ( sigc::mem_fun (*this, &EditorPanel::tbRightPanel_1_toggled) );
    // saveimgas and queueimg removed from bottom bar
    send_to_external->signal_changed().connect(sigc::mem_fun(*this, &EditorPanel::sendToExternalChanged));
    send_to_external->signal_pressed().connect(sigc::mem_fun(*this, &EditorPanel::sendToExternalPressed));
    toggleHistogramProfile->signal_toggled().connect( sigc::mem_fun (*this, &EditorPanel::histogramProfile_toggled) );

    if (navPrev) {
        navPrev->signal_pressed().connect ( sigc::mem_fun (*this, &EditorPanel::openPreviousEditorImage) );
    }

    if (navNext) {
        navNext->signal_pressed().connect ( sigc::mem_fun (*this, &EditorPanel::openNextEditorImage) );
    }

    // navSync removed — replaced by zoom panel in center position

    ShowHideSidePanelsconn = tbShowHideSidePanels->signal_toggled().connect ( sigc::mem_fun (*this, &EditorPanel::toggleSidePanels), true);

    // Connect filmstrip "Save Image" context menu action
    if (fPanel && fPanel->fileCatalog && fPanel->fileCatalog->fileBrowser) {
        fPanel->fileCatalog->fileBrowser->save_image_requested().connect(
            sigc::mem_fun(*this, &EditorPanel::saveAsPressed));
        fPanel->fileCatalog->fileBrowser->external_editor_requested().connect(
            sigc::mem_fun(*this, &EditorPanel::sendToExternalPressed));
        fPanel->fileCatalog->fileBrowser->setAddToAlbumSetter([this](const Glib::ustring& filePath) {
            if (albumBrowser_) {
                albumBrowser_->addFileToTargetAlbum(filePath);
            }
        });
        fPanel->fileCatalog->fileBrowser->setAddToAlbumAvailable([this]() {
            return albumBrowser_ && !albumBrowser_->getTargetAlbumName().empty();
        });
    }

    if (tbTopPanel_1) {
        tbTopPanel_1->signal_toggled().connect ( sigc::mem_fun (*this, &EditorPanel::tbTopPanel_1_toggled) );
    }


}

// Each toggle row says what it would do, not what it is. Recomputed whenever
// a tick changes, and once as the menu opens, since nothing else tells it.
// Everything that has to stand clear of the floating left sidebar, kept at one
// width. Called both when the sidebar is toggled and whenever it is allocated,
// so a resize from the file browser reaches the filmstrip too.
void EditorPanel::applyLeftSidebarInset(int width)
{
    const int inset = std::max(0, width);

    if (inset == leftSidebarInset_) {
        return;
    }

    leftSidebarInset_ = inset;

    if (catalogPane) {
        catalogPane->set_margin_start(inset);
    }

    if (albumViewBox_) {
        albumViewBox_->set_margin_start(inset);
    }

    if (editorToolbarTop_) {
        editorToolbarTop_->set_margin_start(inset);
    }

    if (beforeAfterBox) {
        beforeAfterBox->set_margin_start(inset);
    }
    if (topEdgeGrip_) {
        topEdgeGrip_->set_margin_start(inset);
    }
}

void EditorPanel::refreshCopyFilterToggle()
{
    const auto setRow = [](Gtk::MenuItem* row, bool any) {
        if (!row) {
            return;
        }

        if (const Gtk::Label* label = dynamic_cast<const MyImageMenuItem*>(row)->getLabel()) {
            const_cast<Gtk::Label*>(label)->set_text(M(any ? "GENERAL_NONE" : "GENERAL_ALL"));
        }
    };

    bool anyAll = false;

    for (auto& kv : editorCopyFilters_) {
        anyAll = anyAll || kv.second->get_active();
    }

    setRow(copyFilterToggle_, anyAll);

    for (const auto& group : copyFilterGroupToggles_) {
        bool any = false;

        for (auto* child : group.second) {
            any = any || child->get_active();
        }

        setRow(group.first, any);
    }
}

void EditorPanel::updateEditorTitleLabel (const Glib::ustring& text, const Glib::ustring& tooltip)
{
    if (!editorTitleLabel_) {
        return;
    }

    editorTitleLabel_->set_text(text);
    editorTitleLabel_->set_tooltip_text(tooltip.empty() ? text : tooltip);
    editorTitleLabel_->set_visible(App::get().options().browserTitlePinToEditor && !text.empty());
}

void EditorPanel::applyFilmstripPlacement ()
{
    // catalogPane only exists in single-tab mode (see tbTopPanel_1_toggled).
    if (!catalogPane || !editbox_) {
        return;
    }

    const bool atBottom = App::get().options().filmstripAtBottom;

    // editbox stacks: [title] [filmstrip] [toolbar] filter bar, image, toolbar.
    // The whole group travels together — the folder title labels the strip,
    // and the rating / before-after / sort toolbar belongs beside it rather
    // than stranded at the top of the window.
    if (atBottom) {
        // Appending in order leaves: … toolbar, title, filmstrip (last).
        if (editorToolbarTop_) {
            editbox_->reorder_child(*editorToolbarTop_, -1);
        }

        if (editorTitleLabel_) {
            editbox_->reorder_child(*editorTitleLabel_, -1);
        }

        editbox_->reorder_child(*catalogPane, -1);
        catalogPane->set_valign(Gtk::ALIGN_END);
    } else {
        int slot = 0;

        if (editorTitleLabel_) {
            editbox_->reorder_child(*editorTitleLabel_, slot++);
        }

        editbox_->reorder_child(*catalogPane, slot++);

        if (editorToolbarTop_) {
            editbox_->reorder_child(*editorToolbarTop_, slot);
        }

        catalogPane->set_valign(Gtk::ALIGN_START);
    }

    if (topEdgeGrip_) {
        // Remove its old slot first so the canvas index is independent of
        // the previous top/bottom placement.
        editbox_->reorder_child(*topEdgeGrip_, -1);
        const auto children = editbox_->get_children();
        const auto canvas = std::find(children.begin(), children.end(), beforeAfterBox);
        if (canvas != children.end()) {
            editbox_->reorder_child(*topEdgeGrip_, std::distance(children.begin(), canvas) + (atBottom ? 1 : 0));
        }
        topEdgeGrip_->set_margin_start(beforeAfterBox->get_margin_start());
        topEdgeGrip_->set_margin_end(beforeAfterBox->get_margin_end());
    }

    // The open/close grip and the queue drawer both anchor off the strip.
    if (hpanedr) {
        hpanedr->queue_resize();
    }
}

void EditorPanel::refreshEditorTitleVisibility ()
{
    // The setting is reachable from Preferences as well as the browser
    // title's context menu, so it has to be able to take effect without the
    // title text itself changing.
    if (editorTitleLabel_) {
        editorTitleLabel_->set_visible(App::get().options().browserTitlePinToEditor
                                       && !editorTitleLabel_->get_text().empty());
    }
}

EditorPanel::~EditorPanel ()
{
    profileStatusTimer_.disconnect();
    refinementStatusConn_.disconnect();
    thumbnailParamsSyncConn_.disconnect();
    exifInfoUnmapConn_.disconnect();
    exifDetailOpenTimer_.disconnect();
    exifDetailCloseTimer_.disconnect();
    editorRecentHoverTimer_.disconnect();
    editorFavoritesRefreshConn_.disconnect();
    editorTitleConn_.disconnect();
    ratingPaletteCloseConn_.disconnect();
    ratingPaletteOpenConn_.disconnect();
    filmstripSizeApplyConn_.disconnect();
    delete filmstripSizePopover_;
    delete iFilmstripFlagPick_;
    delete iFilmstripFlagUnflag_;
    for (int i = 0; i < 5; ++i) {
        delete iFilmstripStarGold_[i];
        delete iFilmstripStarPlain_[i];
    }
    deferredOpenConn_.disconnect();
    deferredDirSyncConn_.disconnect();
    deferredCropEnableConn_.disconnect();
    deferredHighDetailConn_.disconnect();
    editBenchConn_.disconnect();
    filmstripPreviewUpdateConn_.disconnect();
    editorRenderCaptureConn_.disconnect();
    quickPreviewWatchdogConn_.disconnect();
    pendingFilmstripPreviewFile_.clear();
    ++editorDirSyncGeneration_;
    pendingEditorDirSyncDir_.clear();
    pendingEditorDirSyncDue_ = std::chrono::steady_clock::time_point{};

    if (beforeAfterCancel_) {
        beforeAfterCancel_->store(true);
        beforeAfterCancel_.reset();
    }

    idle_register.destroy();

    history->setHistoryBeforeLineListener (nullptr);
    // the order is important!
    iareapanel->setBeforeAfterViews (nullptr, iareapanel);
    delete iareapanel;
    iareapanel = nullptr;

    if (beforeIpc) {
        beforeIpc->stopProcessing ();
    }

    delete beforeIarea;
    beforeIarea = nullptr;

    if (beforeIpc) {
        beforeIpc->setPreviewImageListener (nullptr);
    }

    delete beforePreviewHandler;
    beforePreviewHandler = nullptr;

    if (beforeIpc) {
        rtengine::StagedImageProcessor* old = beforeIpc;
        beforeIpc = nullptr;
        EditorCleanupExecutor::instance().enqueue([old]() {
            rtengine::StagedImageProcessor::destroy(old);
        });
    }

    beforeIpc = nullptr;

    close ();

    // close() defers processor destruction; finish it before the GUI and engine
    // dependencies are destroyed. Ordinary photo switches still clean up async.
    EditorCleanupExecutor::instance().drain();

    if (epih->pending) {
        epih->destroyed = true;
    } else {
        delete epih;
    }

    delete presetListPanel;
    delete tpc;

    delete navigatorDialog_;
    delete historyDialog_;
    delete navigator;
    delete history;
    delete editorPlacesPaned_;
    if (histogramPanel) histogramPanel->setControlsContainer(nullptr);
    delete leftbox;
    delete vsubboxright;
    delete vboxright;

    //delete saveAsDialog;
    delete catalogPane;
    delete iTopPanel_1_Show;
    delete iTopPanel_1_Hide;
    delete iHistoryShow;
    delete iHistoryHide;
    delete iRightPanel_1_Show;
    delete iRightPanel_1_Hide;
    delete iShowHideSidePanels_exit;
    delete iShowHideSidePanels;
}

void EditorPanel::leftPaneButtonReleased (GdkEventButton * /*event*/)
{
    // Left sidebar is now an overlay with fixed width; no paned position to save.
}

void EditorPanel::rightPaneButtonReleased (GdkEventButton * /*event*/)
{
    // Right sidebar now auto-sizes via Box layout, no position to save.
}

void EditorPanel::writeOptions()
{
    optionsWritePending_ = false;

    if (presetListPanel) {
        presetListPanel->writeOptions();
    }

    if (tpc) {
        tpc->writeOptions();
    }
}


void EditorPanel::scheduleOptionsWrite()
{
    if (optionsWritePending_) {
        return;
    }

    optionsWritePending_ = true;
    idle_register.add(
        [this]() -> bool {
            writeOptions();
            return false;
        },
        G_PRIORITY_LOW
    );
}

void EditorPanel::scheduleEditorDirSync(const Glib::ustring& dirName, const char* source, unsigned int delayMs)
{
    if (!editorDirBrowser_ || dirName.empty()) {
        return;
    }

    if (dirName == lastSyncedEditorDir_ && dirName == editorDirBrowser_->getHighlightedDir()) {
        EDITOR_OPEN_LOG("[editorOpen] dir sync skipped source=%s sameDir=1 file=%s\n",
            source ? source : "",
            dirName.c_str());
        return;
    }

    if (!isLeftPanelVisible()) {
        deferredDirSyncConn_.disconnect();
        ++editorDirSyncGeneration_;
        pendingEditorDirSyncDir_ = dirName;
        pendingEditorDirSyncDue_ = std::chrono::steady_clock::time_point{};
        EDITOR_OPEN_LOG("[editorOpen] dir sync postponed source=%s hidden=1 file=%s\n",
            source ? source : "",
            dirName.c_str());
        return;
    }

    const auto requestedDue = std::chrono::steady_clock::now() + std::chrono::milliseconds(delayMs);
    if (dirName == pendingEditorDirSyncDir_) {
        if (pendingEditorDirSyncDue_ != std::chrono::steady_clock::time_point{}
            && (pendingEditorDirSyncDue_ <= requestedDue
                || !isRawLoadForegroundQuietForMs(kEditorDirSyncForegroundQuietMs))) {
            EDITOR_OPEN_LOG("[editorOpen] dir sync coalesced source=%s delay=%ums file=%s\n",
                source ? source : "",
                delayMs,
                dirName.c_str());
            return;
        }

        EDITOR_OPEN_LOG("[editorOpen] dir sync rescheduled source=%s delay=%ums file=%s\n",
            source ? source : "",
            delayMs,
            dirName.c_str());
    }

    deferredDirSyncConn_.disconnect();
    const unsigned int generation = ++editorDirSyncGeneration_;
    pendingEditorDirSyncDir_ = dirName;
    pendingEditorDirSyncDue_ = requestedDue;

    EDITOR_OPEN_LOG("[editorOpen] dir sync queued source=%s delay=%ums file=%s\n",
        source ? source : "",
        delayMs,
        dirName.c_str());

    deferredDirSyncConn_ = Glib::signal_timeout().connect(
        [this, generation, dirName]() -> bool {
            if (generation != editorDirSyncGeneration_ || !realized || !editorDirBrowser_) {
                if (generation == editorDirSyncGeneration_) {
                    pendingEditorDirSyncDir_.clear();
                    pendingEditorDirSyncDue_ = std::chrono::steady_clock::time_point{};
                }
                return false;
            }

            const int quietRetryMs = rawLoadForegroundQuietRetryMs(
                kEditorDirSyncForegroundQuietMs,
                kEditorDirSyncQuietRetryMs);
            if (quietRetryMs > 0) {
                EDITOR_OPEN_LOG("[editorOpen] dir sync deferred source=foreground-active retry=%dms file=%s\n",
                    quietRetryMs,
                    dirName.c_str());
                pendingEditorDirSyncDir_.clear();
                pendingEditorDirSyncDue_ = std::chrono::steady_clock::time_point{};
                scheduleEditorDirSync(dirName, "foregroundQuiet", static_cast<unsigned int>(quietRetryMs));
                return false;
            }

            const bool logDirSync = editorOpenLogEnabled();
            const auto dirStart = logDirSync
                ? std::chrono::steady_clock::now()
                : std::chrono::steady_clock::time_point{};

            pendingEditorDirSyncDir_.clear();
            pendingEditorDirSyncDue_ = std::chrono::steady_clock::time_point{};
            showEditorDir(dirName);

            if (logDirSync) {
                EDITOR_OPEN_LOG("[editorOpen] dir sync opened duration=%lldms file=%s\n",
                    editorOpenDurationMs(dirStart, std::chrono::steady_clock::now()),
                    dirName.c_str());
            }

            return false;
        },
        delayMs,
        Glib::PRIORITY_LOW);
}

void EditorPanel::syncDirectoryHighlight(const Glib::ustring& directory)
{
    const Glib::ustring dir = directory.empty() ? browserDirectory() : directory;

    if (!realized || !editorDirBrowser_ || dir.empty() || !isLeftPanelVisible()) {
        scheduleEditorDirSync(dir, "viewSwitch", 0);
        return;
    }

    // At once: waiting for the photo to load left the last folder selected
    // for seconds. The browser's tree has just read the same folders.
    deferredDirSyncConn_.disconnect();
    ++editorDirSyncGeneration_;
    pendingEditorDirSyncDir_.clear();
    pendingEditorDirSyncDue_ = std::chrono::steady_clock::time_point{};
    showEditorDir(dir);
}

void EditorPanel::showEditorDir(const Glib::ustring& directory)
{
    editorDirBrowser_->highlightDir(directory);
    lastSyncedEditorDir_ = directory;

    if (editorPlacesBrowser_) {
        editorPlacesBrowser_->dirSelected(directory, "");
    }
    if (albumBrowser_) {
        albumBrowser_->setCurrentDirectory(directory);
    }
}

Glib::ustring EditorPanel::browserDirectory() const
{
    Glib::ustring dir;
    if (fPanel && fPanel->fileCatalog) {
        dir = fPanel->fileCatalog->lastSelectedDir();
    }
    // Albums and the all-folders view have no folder of their own; the tree
    // still shows the one they were opened from.
    if (dir.empty() && fPanel && fPanel->dirBrowser) {
        dir = fPanel->dirBrowser->getHighlightedDir();
    }
    if (dir.empty() && !fname.empty()) {
        dir = Glib::path_get_dirname(fname);
    }
    return dir;
}


void EditorPanel::writeToolExpandedStatus (std::vector<int> &tpOpen)
{
    if (tpc) {
        tpc->writeToolExpandedStatus (tpOpen);
    }
}

void EditorPanel::updateShowtooltipVisibility (bool showtooltip)
{
    if (tpc) {
        tpc->updateShowtooltipVisibility (showtooltip);
    }
}

void EditorPanel::showTopPanel (bool show)
{
    if (tbTopPanel_1->get_active() != show) {
        tbTopPanel_1->set_active (show);
    }
}

void EditorPanel::setAspect ()
{
    const auto& options = App::get().options();
    leftbox->set_size_request(options.dirBrowserWidth, -1);

    // Sync editor's folder browser with the browser panel's current directory.
    // Only re-open if the directory actually changed to avoid scroll jumps.
    if (fPanel && fPanel->fileCatalog && editorDirBrowser_) {
        idle_register.add([this]() -> bool {
            if (realized && fPanel && fPanel->fileCatalog && editorDirBrowser_) {
                Glib::ustring browserDir = fPanel->fileCatalog->lastSelectedDir();
                scheduleEditorDirSync(browserDir, "setAspect", kEditorDirSyncAfterAspectDelayMs);
            }
            return false;
        }, Glib::PRIORITY_LOW);
    }
}

void EditorPanel::showNavigatorDialog ()
{
    if (navigatorDialog_) {
        navigatorDialog_->toggleVisibility();
    }
}

void EditorPanel::showHistoryDialog ()
{
    if (historyDialog_) {
        historyDialog_->toggleVisibility();
    }
}

void EditorPanel::on_realize ()
{
    realized = true;
    Gtk::Box::on_realize ();
    // This line is needed to avoid autoexpansion of the window :-/
    //vboxright->set_size_request (options.toolPanelWidth, -1);
    tpc->updateToolState();

    editorPlacesPaned_->set_position(std::max(App::get().options().dirBrowserHeight, 300));

    // Directory/places initialization can scan the filesystem. Keep it off the
    // first realize path so a newly-opened editor can paint its cached preview.
    idle_register.add(
        [this]() -> bool {
            if (!realized) {
                return false;
            }

            const bool logOpen = editorOpenLogEnabled();
            const auto initStart = logOpen ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

            if (editorDirBrowser_) {
                editorDirBrowser_->fillDirTree();
            }
            if (editorPlacesBrowser_) {
                editorPlacesBrowser_->refreshPlacesList();
            }

            if (logOpen) {
                EDITOR_OPEN_LOG("[editorOpen] browser init duration=%lldms file=%s\n",
                    editorOpenDurationMs(initStart, std::chrono::steady_clock::now()),
                    fname.c_str());
            }

            if (fPanel && fPanel->fileCatalog && editorDirBrowser_) {
                Glib::ustring browserDir = fPanel->fileCatalog->lastSelectedDir();
                scheduleEditorDirSync(browserDir, "realize", kEditorDirSyncAfterRealizeDelayMs);
            }

            return false;
        },
        Glib::PRIORITY_LOW);
}

void EditorPanel::applyRatingPaletteParts()
{
    const auto& options = App::get().options();
    const bool stars = options.filmstripRatingStars;
    const bool labels = options.filmstripRatingLabels;

    const auto setShown = [](Gtk::Widget* w, bool shown) {
        // no_show_all, or a later show_all() of the toolbar brings it back.
        w->set_no_show_all(!shown);
        if (shown) {
            w->show();
        } else {
            w->hide();
        }
    };
    for (Gtk::Widget* w : ratingStarWidgets_) {
        setShown(w, stars);
    }
    for (size_t i = 0; i < ratingLabelWidgets_.size(); ++i) {
        // Entry 0 is the separator: only between the stars and the labels.
        setShown(ratingLabelWidgets_[i], labels && (i > 0 || stars));
    }

    // The anchor reserves the open palette's width on both sides so the bar
    // stays centred while it opens; it follows what the palette now holds.
    if (ratingPaletteBox_ && ratingPaletteReservation_ && ratingPaletteAnchor_) {
        int minimum = 0, natural = 0;
        ratingPaletteBox_->get_preferred_width(minimum, natural);
        const int width = std::max(minimum, natural);
        ratingPaletteReservation_->set_size_request(width, -1);
        ratingPaletteAnchor_->set_size_request(ratingCollapsedWidth_ + 2 * width, -1);
    }
}

void EditorPanel::showRatingPaletteMenu(GdkEventButton* event)
{
    const auto& options = App::get().options();
    ratingPaletteMenu_.reset(new Gtk::Menu());

    const auto addToggle = [this](const char* key, bool active, bool Options::*field) {
        auto* item = Gtk::manage(new Gtk::CheckMenuItem(M(key)));
        item->set_active(active);
        item->signal_toggled().connect([this, item, field]() {
            App::get().mut_options().*field = item->get_active();
            try {
                Options::saveAsync(); // written off the GUI thread; flushed at exit
            } catch (Options::Error& error) {
                std::cerr << "Failed to save options: " << error.get_msg() << std::endl;
            }
            steep::editorvisibility::paletteChanged().emit();
        });
        ratingPaletteMenu_->append(*item);
    };
    addToggle("FILEBROWSER_RATINGPALETTE_STARS", options.filmstripRatingStars, &Options::filmstripRatingStars);
    addToggle("FILEBROWSER_RATINGPALETTE_LABELS", options.filmstripRatingLabels, &Options::filmstripRatingLabels);

    ratingPaletteMenu_->show_all();
    ratingPaletteMenu_->popup_at_pointer(reinterpret_cast<GdkEvent*>(event));
}

void EditorPanel::updateFilmstripStars(int highlightUpTo)
{
    for (int i = 0; i < 5; i++) {
        filmstripRankBtns[i]->set_image(
            i < highlightUpTo ? *iFilmstripStarGold_[i] : *iFilmstripStarPlain_[i]);
    }
}

void EditorPanel::updateFilmstripFlagBtn()
{
    if (filmstripCurrentPick_ == 1) {
        // Currently flagged — show unflag icon
        filmstripFlagBtn_->set_image(*iFilmstripFlagUnflag_);
        filmstripFlagBtn_->set_tooltip_markup(M("FILEBROWSER_POPUPUNFLAG"));
    } else {
        // Not flagged — show flag icon
        filmstripFlagBtn_->set_image(*iFilmstripFlagPick_);
        filmstripFlagBtn_->set_tooltip_markup(M("FILEBROWSER_POPUPFLAG"));
    }
}

void EditorPanel::albumSortChanged ()
{
    // Determine which method is active
    int method = 0;
    for (int i = 0; i < Options::SORT_METHOD_COUNT; i++) {
        if (albumSortMethod_[i]->get_active()) {
            method = i;
            break;
        }
    }
    bool descending = albumSortOrder_[1]->get_active();

    // Sort the album files list
    if (albumAllFiles_.empty()) return;

    // We need Thumbnail objects to compare — use cacheMgr
    // Build sortable pairs of (filepath, Thumbnail*)
    // Keys are computed once per file. The comparator used to case-fold both
    // paths and build EXIF strings on every comparison, and returned false
    // whenever either side had no thumbnail -- which breaks std::sort's
    // ordering contract (undefined behaviour, a crash risk) once a missing
    // file sat among present ones.
    struct SortEntry {
        Glib::ustring path;
        Thumbnail* thm;
        std::string folded;
        Glib::ustring exif;
    };
    Options::SortMethod sm = Options::SortMethod(method);
    std::vector<SortEntry> entries;
    entries.reserve(albumAllFiles_.size());
    for (const auto& f : albumAllFiles_) {
        Thumbnail* thm = cacheMgr->getEntry(f);
        SortEntry entry{f, thm, f.casefold().raw(), {}};
        if (thm && sm == Options::SORT_BY_EXIF) {
            entry.exif = thm->getExifString();
        }
        entries.push_back(std::move(entry));
    }

    const auto compareKeys = [sm](const SortEntry& a, const SortEntry& b) -> int {
        // Files without a thumbnail go after the rest, in path order.
        if (!a.thm || !b.thm) {
            return (a.thm != nullptr) == (b.thm != nullptr) ? 0 : (a.thm ? -1 : 1);
        }
        switch (sm) {
        case Options::SORT_BY_DATE:
            return a.thm->getDateTime().compare(b.thm->getDateTime());
        case Options::SORT_BY_EXIF:
            return a.exif.compare(b.exif);
        case Options::SORT_BY_RANK:
            return a.thm->getRank() - b.thm->getRank();
        case Options::SORT_BY_LABEL:
            return a.thm->getColorLabel() - b.thm->getColorLabel();
        default:
            return 0;
        }
    };

    std::sort(entries.begin(), entries.end(), [&compareKeys, descending](const SortEntry& a, const SortEntry& b) {
        int cmp = compareKeys(a, b);
        if (!cmp) {
            cmp = a.folded.compare(b.folded);
        }
        return descending ? cmp > 0 : cmp < 0;
    });

    // Rebuild the file list and release refs
    albumAllFiles_.clear();
    for (auto& e : entries) {
        albumAllFiles_.push_back(e.path);
        if (e.thm) e.thm->decreaseRef();
    }

    applyAlbumTagFilter();
}

void EditorPanel::filterBarToggled()
{
    if (!filterBarRevealer) return;

    bool show = tbFilterBar->get_active();
    filterBarRevealer->set_reveal_child(show);

    if (show && fbFiletypeButton_ && fPanel && fPanel->fileCatalog) {
        // Sync filetype button label with current state
        const auto& sel = fPanel->fileCatalog->getSelectedFiletypes();
        if (sel.empty()) {
            fbFiletypeButton_->set_label(M("FILEBROWSER_FILETYPE_ALL"));
        } else if (sel.size() == 1) {
            fbFiletypeButton_->set_label(*sel.begin() + " Only");
        } else if (sel.size() == 2) {
            auto it = sel.begin();
            Glib::ustring first = *it++;
            fbFiletypeButton_->set_label(first + ", " + *it);
        } else {
            fbFiletypeButton_->set_label(
                Glib::ustring::compose("%1 +%2 more", *sel.begin(), sel.size() - 1));
        }
    }
}

// Everything in the filter bar that narrows the filmstrip.
int EditorPanel::editorFilterCount() const
{
    if (!filterBarRevealer) {
        return 0; // the revealer is built last, after every control in the bar
    }

    const Gtk::ToggleButton* const toggles[] = {
        fbUnRanked, fbRank[0], fbRank[1], fbRank[2], fbRank[3], fbRank[4],
        fbUnCLabeled, fbCLabel[0], fbCLabel[1], fbCLabel[2], fbCLabel[3], fbCLabel[4],
        fbEdited[0], fbEdited[1], fbRecentlySaved[0], fbRecentlySaved[1],
        fbPicked, fbUnflagged, fbRejected,
    };

    int count = 0;
    for (const auto* toggle : toggles) {
        count += toggle->get_active();
    }
    count += !fbSearchEntry->get_text().empty();
    count += editorPhotoTagFilter_ && (!editorPhotoTagFilter_->selected().empty() || editorPhotoTagFilter_->untagged());
    count += fPanel && fPanel->fileCatalog && !fPanel->fileCatalog->getSelectedFiletypes().empty();
    return count;
}

void EditorPanel::collapseFilterBar()
{
    if (tbFilterBar && tbFilterBar->get_active()) {
        tbFilterBar->set_active(false);  // triggers filterBarToggled → hides
    }
}

void EditorPanel::restoreEditorFilter()
{
    applyEditorFilter();
}

bool EditorPanel::rankButtonPressed(GdkEventButton* event, int star)
{
    if (!event || event->type != GDK_BUTTON_PRESS || event->button != 1) {
        return false;
    }

    // Start over if the buttons no longer show the remembered state.
    bool matches = fbRankAnchor_ > 0 && !fbUnRanked->get_active();

    for (int s = 1; matches && s <= 5; ++s) {
        const bool want = fbRankExact_ ? s == fbRankAnchor_ : s >= fbRankAnchor_;
        matches = fbRank[s - 1]->get_active() == want;
    }

    if (!matches) {
        fbRankAnchor_ = 0;
        fbRankExact_ = false;
    }

    bool anyStar = false;

    for (int s = 0; s < 5; ++s) {
        anyStar = anyStar || fbRank[s]->get_active();
    }

    filterBarBlockSignals = true;

    if (star == 0) {
        // The 0-star button clears a rating filter, or with none set shows
        // only unrated photos.
        if (anyStar) {
            fbRankAnchor_ = 0;
            fbRankExact_ = false;
            fbUnRanked->set_active(false);
        } else {
            fbUnRanked->set_active(!fbUnRanked->get_active());
        }
    } else {
        if (fbRankAnchor_ == star && !fbRankExact_) {
            fbRankExact_ = true;
        } else if (fbRankAnchor_ == star) {
            fbRankAnchor_ = 0;
            fbRankExact_ = false;
        } else {
            fbRankAnchor_ = star;
            fbRankExact_ = false;
        }

        fbUnRanked->set_active(false);
    }

    setRankButtons();
    filterBarBlockSignals = false;
    applyEditorFilter();
    return true; // the toggle itself is handled here
}

void EditorPanel::onGlobalScopeChanged(bool on)
{
    if (fbGlobalScope_ && fbGlobalScope_->get_active() != on) {
        fbGlobalScopeConn_.block();
        fbGlobalScope_->set_active(on);
        fbGlobalScopeConn_.unblock();
    }
}

void EditorPanel::setRankButtons()
{
    if (fbRankAnchor_ <= 0) {
        // Leave unrated alone; clear the stars.
        for (int s = 1; s <= 5; ++s) {
            fbRank[s - 1]->set_active(false);
        }

        return;
    }

    for (int s = 1; s <= 5; ++s) {
        fbRank[s - 1]->set_active(fbRankExact_ ? s == fbRankAnchor_ : s >= fbRankAnchor_);
    }
}

FilterToggles EditorPanel::getFilterToggles() const
{
    FilterToggles t;

    if (!filterBarRevealer) {
        return t;
    }

    t.unranked = fbUnRanked->get_active();
    t.unlabeled = fbUnCLabeled->get_active();

    for (int i = 0; i < 5; ++i) {
        t.rank[i] = fbRank[i]->get_active();
        t.label[i] = fbCLabel[i]->get_active();
    }

    t.rankAnchor = fbRankAnchor_;
    t.rankExact = fbRankExact_;

    for (int i = 0; i < 2; ++i) {
        t.edited[i] = fbEdited[i]->get_active();
        t.saved[i] = fbRecentlySaved[i]->get_active();
    }

    t.picked = fbPicked->get_active();
    t.unflagged = fbUnflagged->get_active();
    t.rejected = fbRejected->get_active();
    t.search = fbSearchEntry->get_text();

    if (editorPhotoTagFilter_) {
        t.tags = editorPhotoTagFilter_->selected();
        t.tagsAll = editorPhotoTagFilter_->matchAll();
        t.untagged = editorPhotoTagFilter_->untagged();
    }

    return t;
}

void EditorPanel::setFilterToggles(const FilterToggles& t)
{
    if (!filterBarRevealer) {
        return;
    }

    filterBarBlockSignals = true;
    fbUnRanked->set_active(t.unranked);
    fbUnCLabeled->set_active(t.unlabeled);

    for (int i = 0; i < 5; ++i) {
        fbRank[i]->set_active(t.rank[i]);
        fbCLabel[i]->set_active(t.label[i]);
    }

    fbRankAnchor_ = t.rankAnchor;
    fbRankExact_ = t.rankExact;

    for (int i = 0; i < 2; ++i) {
        fbEdited[i]->set_active(t.edited[i]);
        fbRecentlySaved[i]->set_active(t.saved[i]);
    }

    fbPicked->set_active(t.picked);
    fbUnflagged->set_active(t.unflagged);
    fbRejected->set_active(t.rejected);

    if (fbSearchEntry->get_text() != t.search) {
        fbSearchEntry->set_text(t.search);
    }

    if (editorPhotoTagFilter_ && (editorPhotoTagFilter_->selected() != t.tags
                                  || editorPhotoTagFilter_->matchAll() != t.tagsAll
                                  || editorPhotoTagFilter_->untagged() != t.untagged)) {
        editorPhotoTagFilter_->setSelection(t.tags, t.tagsAll, t.untagged);
    }

    if (fbGlobalScope_ && fPanel && fPanel->fileCatalog) {
        fbGlobalScopeConn_.block();
        fbGlobalScope_->set_active(fPanel->fileCatalog->isGlobalScope());
        fbGlobalScopeConn_.unblock();
    }

    filterBarBlockSignals = false;
    setCountBadge(filterCountBadge_, editorFilterCount());
}

void EditorPanel::filterBarChanged()
{
    if (filterBarBlockSignals) return;
    applyEditorFilter();
}

void EditorPanel::filterBarClearAll()
{
    filterBarBlockSignals = true;

    fbUnRanked->set_active(false);
    for (int i = 0; i < 5; i++) {
        fbRank[i]->set_active(false);
    }
    fbRankAnchor_ = 0;
    fbRankExact_ = false;

    fbUnCLabeled->set_active(false);
    for (int i = 0; i < 5; i++) {
        fbCLabel[i]->set_active(false);
    }

    for (int i = 0; i < 2; i++) {
        fbEdited[i]->set_active(false);
        fbRecentlySaved[i]->set_active(false);
    }

    fbPicked->set_active(false);
    fbUnflagged->set_active(false);
    fbRejected->set_active(false);

    fbSearchEntry->set_text("");
    if (editorPhotoTagFilter_) editorPhotoTagFilter_->clear();

    // Reset filetype filter
    if (fPanel && fPanel->fileCatalog) {
        fPanel->fileCatalog->setSelectedFiletypes({});
    }
    if (fbFiletypeButton_) {
        fbFiletypeButton_->set_label(M("FILEBROWSER_FILETYPE_ALL"));
    }

    filterBarBlockSignals = false;
    applyEditorFilter();
}

void EditorPanel::rebuildEditorFiletypePopover()
{
    if (!fPanel || !fPanel->fileCatalog) return;

    const auto& known = fPanel->fileCatalog->getKnownFiletypes();
    const auto& selected = fPanel->fileCatalog->getSelectedFiletypes();

    fbFiletypeBlockSignals_ = true;

    // Remove old type checkboxes (keep "All" + separator at positions 0,1)
    for (auto& pair : fbFiletypeChecks_) {
        fbFiletypeBox_->remove(*pair.second);
    }
    fbFiletypeChecks_.clear();

    // Add checkbox for each known type
    for (const auto& ft : known) {
        auto* cb = Gtk::manage(new Gtk::CheckButton(ft));
        bool checked = selected.empty() || selected.count(ft) > 0;
        cb->set_active(checked);
        cb->signal_toggled().connect(
            sigc::bind(sigc::mem_fun(*this, &EditorPanel::onEditorFiletypeCheckToggled), ft));
        fbFiletypeBox_->pack_start(*cb, Gtk::PACK_SHRINK);
        fbFiletypeChecks_[ft] = cb;
    }

    fbFiletypeAllCheck_->set_active(selected.empty());
    updateEditorFiletypeDefaultCheck();
    fbFiletypeBox_->show_all();
    fbFiletypeBlockSignals_ = false;
}

void EditorPanel::onEditorFiletypeCheckToggled(const std::string& ft)
{
    if (fbFiletypeBlockSignals_) return;
    if (!fPanel || !fPanel->fileCatalog) return;

    // Build selected set from checkbox states
    std::set<std::string> sel;
    bool allChecked = true;
    for (const auto& pair : fbFiletypeChecks_) {
        if (pair.second->get_active()) {
            sel.insert(pair.first);
        } else {
            allChecked = false;
        }
    }
    if (allChecked) sel.clear();

    // Sync "All" checkbox
    fbFiletypeBlockSignals_ = true;
    fbFiletypeAllCheck_->set_active(allChecked);
    fbFiletypeBlockSignals_ = false;

    // Update shared state and button labels
    fPanel->fileCatalog->setSelectedFiletypes(sel);
    updateEditorFiletypeDefaultCheck();

    // Update editor button label
    if (sel.empty()) {
        fbFiletypeButton_->set_label(M("FILEBROWSER_FILETYPE_ALL"));
    } else if (sel.size() == 1) {
        fbFiletypeButton_->set_label(*sel.begin() + " Only");
    } else if (sel.size() == 2) {
        auto it = sel.begin();
        Glib::ustring first = *it++;
        fbFiletypeButton_->set_label(first + ", " + *it);
    } else {
        fbFiletypeButton_->set_label(
            Glib::ustring::compose("%1 +%2 more", *sel.begin(), sel.size() - 1));
    }

    applyEditorFilter();
}

void EditorPanel::onEditorFiletypeAllToggled()
{
    if (fbFiletypeBlockSignals_) return;
    if (!fPanel || !fPanel->fileCatalog) return;

    bool all = fbFiletypeAllCheck_->get_active();
    fbFiletypeBlockSignals_ = true;
    for (auto& pair : fbFiletypeChecks_) {
        pair.second->set_active(all);
    }
    fbFiletypeBlockSignals_ = false;

    std::set<std::string> sel;
    if (!all) {
        // All unchecked — empty selection means show nothing
    }
    fPanel->fileCatalog->setSelectedFiletypes(sel);
    updateEditorFiletypeDefaultCheck();
    fbFiletypeButton_->set_label(M("FILEBROWSER_FILETYPE_ALL"));
    applyEditorFilter();
}

void EditorPanel::onEditorFiletypeDefaultToggled()
{
    if (fbFiletypeBlockSignals_ || !fPanel || !fPanel->fileCatalog) {
        return;
    }

    fPanel->fileCatalog->setCurrentFiletypeFilterAsDefault(fbFiletypeDefaultCheck_->get_active());
    updateEditorFiletypeDefaultCheck();
}

void EditorPanel::updateEditorFiletypeDefaultCheck()
{
    if (!fbFiletypeDefaultCheck_ || !fPanel || !fPanel->fileCatalog) {
        return;
    }

    const auto& selected = fPanel->fileCatalog->getSelectedFiletypes();
    const bool wasBlocked = fbFiletypeBlockSignals_;
    fbFiletypeBlockSignals_ = true;
    fbFiletypeDefaultCheck_->set_sensitive(!selected.empty());
    fbFiletypeDefaultCheck_->set_active(fPanel->fileCatalog->isCurrentFiletypeFilterDefault());
    fbFiletypeBlockSignals_ = wasBlocked;
}

BrowserFilter EditorPanel::buildEditorFilter()
{
    BrowserFilter f;

    // Rating: if any rank toggle is active, show only those
    bool anyRank = fbUnRanked->get_active();
    for (int i = 0; i < 5 && !anyRank; i++) {
        anyRank = fbRank[i]->get_active();
    }
    if (anyRank) {
        f.showRanked[0] = fbUnRanked->get_active();
        for (int i = 0; i < 5; i++) {
            f.showRanked[i + 1] = fbRank[i]->get_active();
        }
    }

    // Color: if any color toggle is active, show only those
    bool anyColor = fbUnCLabeled->get_active();
    for (int i = 0; i < 5 && !anyColor; i++) {
        anyColor = fbCLabel[i]->get_active();
    }
    if (anyColor) {
        f.showCLabeled[0] = fbUnCLabeled->get_active();
        for (int i = 0; i < 5; i++) {
            f.showCLabeled[i + 1] = fbCLabel[i]->get_active();
        }
    }

    // Edited: if any edited toggle is active, show only those
    bool anyEdited = fbEdited[0]->get_active() || fbEdited[1]->get_active();
    if (anyEdited) {
        for (int i = 0; i < 2; i++) {
            f.showEdited[i] = fbEdited[i]->get_active();
        }
    }

    // Recently saved: if any saved toggle is active, show only those
    bool anySaved = fbRecentlySaved[0]->get_active() || fbRecentlySaved[1]->get_active();
    if (anySaved) {
        for (int i = 0; i < 2; i++) {
            f.showRecentlySaved[i] = fbRecentlySaved[i]->get_active();
        }
    }

    // Pick flags: if any flag toggle is active, show only those states
    bool anyPick = fbPicked->get_active() || fbUnflagged->get_active() || fbRejected->get_active();
    if (anyPick) {
        f.showPicked = fbPicked->get_active();
        f.showUnflagged = fbUnflagged->get_active();
        f.showRejected = fbRejected->get_active();
    }

    // Standing hide-rejects preference (right-click the rejected-filter
    // button in the browser toolbar), unless rejects are explicitly shown
    f.hideRejects = App::get().options().browserHideRejects && !fbRejected->get_active();

    // Search
    Glib::ustring searchText = fbSearchEntry->get_text();
    if (!searchText.empty()) {
        f.vFilterStrings.clear();
        std::string upper = searchText.uppercase();
        f.vFilterStrings.push_back(upper);
    }

    // Album whitelist
    f.albumWhitelist = currentAlbumWhitelist_;

    // Filetype filter (shared with FileCatalog)
    if (fPanel && fPanel->fileCatalog) {
        f.filetypeFilter = fPanel->fileCatalog->getSelectedFiletypes();
    }

    if (editorPhotoTagFilter_) {
        f.tagFilter = editorPhotoTagFilter_->selected();
        f.tagMatchAll = editorPhotoTagFilter_->matchAll();
        f.tagUntagged = editorPhotoTagFilter_->untagged();
    }

    // Always show non-trash, hide trash
    f.showTrash = false;
    f.showNotTrash = true;

    return f;
}

void EditorPanel::applyEditorFilter()
{
    setCountBadge(filterCountBadge_, editorFilterCount());

    if (!fPanel || !fPanel->fileCatalog || !fPanel->fileCatalog->fileBrowser) return;

    // The editor filter bar owns the shared browser's filter only while it
    // is in filmstrip (tab) mode; in browser view the catalog toolbar owns
    // it, and applying here would clobber its filters (e.g. show-flagged).
    if (!fPanel->fileCatalog->isInTabMode()) return;

    BrowserFilter f = buildEditorFilter();
    // Loading completion, filetype discovery and global scans must use the same
    // filter as the filmstrip, rather than rebuilding it from the hidden browser UI.
    fPanel->fileCatalog->setEditorFilter(f);
}

void EditorPanel::onAlbumSelected (const std::set<std::string>& whitelist)
{
    currentAlbumWhitelist_.clear();
    currentAlbumWhitelist_.reserve(whitelist.size());

    for (const auto& path : whitelist) {
        currentAlbumWhitelist_.insert(editorAlbumPathKey(path));
    }

    applyEditorFilter();
}

void EditorPanel::onAlbumViewRequested (const Glib::ustring& albumName, const std::vector<Glib::ustring>& files)
{
    if (albumName.empty()) {
        hideAlbumView();
    } else {
        showAlbumView(albumName, files);
    }
}

void EditorPanel::showAlbumView (const Glib::ustring& albumName, const std::vector<Glib::ustring>& files)
{
    if (!albumViewStack_) return;

    // Cancel any in-flight thumbnail loading for previous content
    ++albumViewSession_;

    currentAlbumViewName_ = albumName;
    albumAllFiles_ = files;
    currentAlbumFiles_ = files;
    albumNameLabel_->set_markup("<b>" + Glib::Markup::escape_text(albumName) + "</b>");
    albumCountLabel_->set_text(Glib::ustring::compose(M("ALBUM_VIEW_PHOTOS"), files.size()));

    // Rebuild the grid/collage with current settings
    applyAlbumTagFilter();

    // Add left/right margins to account for sidebar overlays
    const auto& opts = App::get().options();
    albumViewBox_->set_margin_start(hidehp && hidehp->get_active() ? opts.dirBrowserWidth : 0);
    albumViewBox_->set_margin_end(tbRightPanel_1 && tbRightPanel_1->get_active() ? editorToolPanelInsetWidth() : 0);

    albumViewStack_->set_visible_child("album");
    albumViewBuilt_ = true;

    // Update toggle button state without triggering signal
    if (tbAlbumView_) {
        albumViewToggleConn_.block();
        tbAlbumView_->set_active(true);
        albumViewToggleConn_.unblock();
    }

    // Load thumbnails that aren't already cached
    std::vector<Glib::ustring> filesToLoad;
    for (const auto& fpath : files) {
        if (albumThumbCache_.find(fpath) == albumThumbCache_.end() &&
            Glib::file_test(fpath, Glib::FILE_TEST_EXISTS)) {
            filesToLoad.push_back(fpath);
        }
    }
    if (!filesToLoad.empty()) {
        loadAlbumThumbnails(albumViewSession_, filesToLoad);
    }

    // Apply current view mode settings
    applyAlbumViewMode();
}

void EditorPanel::applyAlbumTagFilter()
{
    if (!albumPhotoTagFilter_ || !albumViewGrid_) return;
    currentAlbumFiles_.clear();
    for (const auto& path : albumAllFiles_) {
        if (Glib::file_test(path, Glib::FILE_TEST_EXISTS) && PhotoTags::instance().matches(path,
                albumPhotoTagFilter_->selected(), albumPhotoTagFilter_->matchAll(), albumPhotoTagFilter_->untagged())) {
            currentAlbumFiles_.push_back(path);
        }
    }
    albumCountLabel_->set_text(Glib::ustring::compose(M("TAGS_ALBUM_COUNT"), currentAlbumFiles_.size(), albumAllFiles_.size()));
    rebuildAlbumGrid();
    applyAlbumViewMode();
}

void EditorPanel::drawAlbumBadges (const Cairo::RefPtr<Cairo::Context>& cr,
                                   int x, int y, int w, int h,
                                   const AlbumItemMeta& meta)
{
    if (meta.rank <= 0 && meta.pick == 0 && meta.colorLabel <= 0) {
        return;
    }

    FileThumbnailButtonSet::ensureIconsLoaded();

    // Same backing as the browser's thumbnail badges.
    Gdk::RGBA badgeFallback;
    badgeFallback.set_rgba(0.0, 0.0, 0.0, 0.5);
    const Gdk::RGBA badgeBack = themeColor(*this, "steep_shadow", badgeFallback);
    const auto pill = [&cr, &badgeBack](double px, double py, double pw, double ph) {
        steepui::setSource(cr, badgeBack);
        cr->begin_new_path();
        steepui::roundedRect(cr, px, py, pw, ph, steepui::Radius::S);
        cr->fill();
    };

    // Stars at bottom-left
    if (meta.rank > 0 && FileThumbnailButtonSet::rankIcon) {
        auto starSurf = FileThumbnailButtonSet::rankIcon->get();
        if (starSurf) {
            const int iconW = FileThumbnailButtonSet::rankIcon->getWidth();
            const int iconH = FileThumbnailButtonSet::rankIcon->getHeight();
            constexpr int gap = 1;
            const int totalW = meta.rank * (iconW + gap) - gap;
            const int availW = w - 6;
            double fitScale = 1.0;
            if (totalW > availW && totalW > 0) {
                fitScale = static_cast<double>(availW) / totalW;
            }
            const double sx = x + 3;
            const double sy = y + h - iconH * fitScale - 3;
            pill(sx - 2, sy - 2, totalW * fitScale + 4, iconH * fitScale + 4);
            double drawX = sx;
            for (int i = 0; i < meta.rank; ++i) {
                cr->save();
                cr->translate(drawX, sy);
                cr->scale(fitScale, fitScale);
                cr->set_source(starSurf, 0, 0);
                cr->rectangle(0, 0, iconW, iconH);
                cr->fill();
                cr->restore();
                drawX += (iconW + gap) * fitScale;
            }
        }
    }

    // Pick/reject flag at top-right
    if (meta.pick != 0) {
        auto& iconPtr = meta.pick == 1
            ? FileThumbnailButtonSet::pickIcon
            : FileThumbnailButtonSet::rejectIcon;
        if (iconPtr) {
            auto flagSurf = iconPtr->get();
            if (flagSurf) {
                const int iconW = iconPtr->getWidth();
                const int iconH = iconPtr->getHeight();
                const double fx = x + w - iconW - 3;
                const double fy = y + 3;
                pill(fx - 2, fy - 2, iconW + 4, iconH + 4);
                cr->set_source(flagSurf, fx, fy);
                cr->rectangle(fx, fy, iconW, iconH);
                cr->fill();
            }
        }
    }

    // Color label circle at top-left
    if (meta.colorLabel > 0 && meta.colorLabel <= 5
            && FileThumbnailButtonSet::colorLabelIcon[meta.colorLabel]) {
        auto circSurf = FileThumbnailButtonSet::colorLabelIcon[meta.colorLabel]->get();
        if (circSurf) {
            const int iconW = FileThumbnailButtonSet::colorLabelIcon[meta.colorLabel]->getWidth();
            const int iconH = FileThumbnailButtonSet::colorLabelIcon[meta.colorLabel]->getHeight();
            cr->set_source(circSurf, x + 3, y + 3);
            cr->rectangle(x + 3, y + 3, iconW, iconH);
            cr->fill();
        }
    }
}

void EditorPanel::rebuildAlbumGrid ()
{
    if (!albumViewGrid_) return;

    // Clear existing grid
    albumGridImages_.clear();
    for (auto* child : albumViewGrid_->get_children()) {
        albumViewGrid_->remove(*child);
    }

    int thumbH = albumThumbHeight_;
    int thumbW = static_cast<int>(thumbH * 4.0 / 3.0);
    int itemW = thumbW + 20;

    for (const auto& fpath : currentAlbumFiles_) {
        if (!Glib::file_test(fpath, Glib::FILE_TEST_EXISTS)) continue;

        Gtk::Box* itemBox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 2));
        itemBox->set_size_request(itemW, -1);
        itemBox->set_name("AlbumViewItem");
        itemBox->set_tooltip_text(fpath + "\n" + photoTagSummary(fpath));
        itemBox->set_valign(Gtk::ALIGN_START);

        Gtk::Image* thumbImg = Gtk::manage(new Gtk::Image());
        thumbImg->set_size_request(thumbW, thumbH);
        thumbImg->set_name("AlbumThumb_" + fpath);
        albumGridImages_[fpath.raw()] = thumbImg;

        // Use cached pixbuf, scaled to display size
        auto cacheIt = albumThumbCache_.find(fpath);
        if (cacheIt != albumThumbCache_.end()) {
            auto& src = cacheIt->second;
            int srcW = src->get_width();
            int srcH = src->get_height();
            // Scale to fit within thumbW x thumbH preserving aspect ratio
            double scale = std::min(static_cast<double>(thumbW) / srcW,
                                    static_cast<double>(thumbH) / srcH);
            int dispW = std::max(1, static_cast<int>(srcW * scale));
            int dispH = std::max(1, static_cast<int>(srcH * scale));
            auto scaled = src->scale_simple(dispW, dispH, Gdk::INTERP_BILINEAR);

            // Composite rank/pick/label badges onto the thumbnail
            auto metaIt = albumMetaCache_.find(fpath);
            if (metaIt != albumMetaCache_.end()
                    && (metaIt->second.rank > 0 || metaIt->second.pick != 0
                        || metaIt->second.colorLabel > 0)) {
                auto surface = Cairo::ImageSurface::create(Cairo::FORMAT_ARGB32, dispW, dispH);
                auto cr = Cairo::Context::create(surface);
                Gdk::Cairo::set_source_pixbuf(cr, scaled, 0, 0);
                cr->paint();
                drawAlbumBadges(cr, 0, 0, dispW, dispH, metaIt->second);
                scaled = Gdk::Pixbuf::create(surface, 0, 0, dispW, dispH);
            }

            thumbImg->set(scaled);
        }

        itemBox->pack_start(*thumbImg, Gtk::PACK_SHRINK);

        // Filename label (only if info is shown)
        if (albumShowInfo_) {
            Glib::ustring basename = Glib::path_get_basename(fpath);
            Gtk::Label* label = Gtk::manage(new Gtk::Label(basename));
            label->set_ellipsize(Pango::ELLIPSIZE_MIDDLE);
            label->set_max_width_chars(18);
            label->set_tooltip_text(fpath);
            itemBox->pack_start(*label, Gtk::PACK_SHRINK);
        }

        albumViewGrid_->add(*itemBox);
    }

    albumViewGrid_->show_all();
}

void EditorPanel::albumZoomChanged ()
{
    if (!albumZoomSlider_) return;
    int newH = static_cast<int>(albumZoomSlider_->get_value());
    if (newH == albumThumbHeight_) return;
    albumThumbHeight_ = newH;

    if (albumViewMode_ == AlbumViewMode::COLLAGE) {
        recalculateCollageLayout();
        if (albumCollageArea_) albumCollageArea_->queue_draw();
    } else {
        rebuildAlbumGrid();
    }
}

void EditorPanel::albumInfoToggled ()
{
    if (!albumInfoToggle_) return;
    albumShowInfo_ = albumInfoToggle_->get_active();

    if (albumViewMode_ == AlbumViewMode::COLLAGE) {
        if (albumCollageArea_) albumCollageArea_->queue_draw();
    } else {
        rebuildAlbumGrid();
    }
}

void EditorPanel::albumViewModeChanged ()
{
    AlbumViewMode newMode;
    if (albumModeGrid_ && albumModeGrid_->get_active()) {
        newMode = AlbumViewMode::GRID;
    } else if (albumModeFit_ && albumModeFit_->get_active()) {
        newMode = AlbumViewMode::FIT;
    } else {
        newMode = AlbumViewMode::COLLAGE;
    }

    if (newMode == albumViewMode_) return;
    albumViewMode_ = newMode;
    applyAlbumViewMode();
}

void EditorPanel::applyAlbumViewMode ()
{
    if (!albumGridStack_ || !albumViewScrolled_ || !albumZoomSlider_) return;

    // Disconnect any fit-mode resize handler
    albumFitResizeConn_.disconnect();

    switch (albumViewMode_) {
    case AlbumViewMode::GRID:
        albumGridStack_->set_visible_child("grid");
        albumViewScrolled_->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
        albumZoomSlider_->set_sensitive(true);
        albumZoomConn_.block();
        albumZoomSlider_->set_value(albumThumbHeight_);
        albumZoomConn_.unblock();
        rebuildAlbumGrid();
        break;

    case AlbumViewMode::FIT:
        albumGridStack_->set_visible_child("grid");
        albumViewScrolled_->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_NEVER);
        albumZoomSlider_->set_sensitive(false);
        fitLastW_ = 0;
        fitLastH_ = 0;
        recalculateFitSize();
        // Recalculate on viewport resize (with size-changed guard)
        albumFitResizeConn_ = albumViewScrolled_->signal_size_allocate().connect(
            [this](Gtk::Allocation& alloc) {
                if (alloc.get_width() == fitLastW_ && alloc.get_height() == fitLastH_) return;
                fitLastW_ = alloc.get_width();
                fitLastH_ = alloc.get_height();
                Glib::signal_idle().connect_once([this]() {
                    if (albumViewMode_ == AlbumViewMode::FIT) {
                        recalculateFitSize();
                    }
                });
            });
        break;

    case AlbumViewMode::COLLAGE:
        albumGridStack_->set_visible_child("collage");
        albumViewScrolled_->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
        albumZoomSlider_->set_sensitive(true);
        albumZoomConn_.block();
        albumZoomSlider_->set_value(albumThumbHeight_);
        albumZoomConn_.unblock();
        recalculateCollageLayout();
        break;
    }
}

void EditorPanel::recalculateFitSize ()
{
    if (currentAlbumFiles_.empty() || !albumViewScrolled_) return;

    int viewportW = albumViewScrolled_->get_allocated_width() - 16; // padding
    int viewportH = albumViewScrolled_->get_allocated_height() - 16;
    if (viewportW <= 0 || viewportH <= 0) return;

    int n = static_cast<int>(currentAlbumFiles_.size());
    int gap = 4;
    int labelH = albumShowInfo_ ? 20 : 0;

    // Binary search for largest thumbH where all items fit
    int lo = 30, hi = 600, best = 60;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        int thumbW = static_cast<int>(mid * 4.0 / 3.0);
        int itemW = thumbW + 20;
        int itemH = mid + labelH + 8;

        int cols = std::max(1, (viewportW + gap) / (itemW + gap));
        int rows = (n + cols - 1) / cols;
        int totalH = rows * (itemH + gap) - gap;

        if (totalH <= viewportH) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }

    albumThumbHeight_ = best;
    // Update slider display (without triggering signal)
    if (albumZoomSlider_) {
        albumZoomConn_.block();
        albumZoomSlider_->set_value(best);
        albumZoomConn_.unblock();
    }
    rebuildAlbumGrid();
}

double EditorPanel::getAspectRatio (const std::string& filepath)
{
    auto it = albumAspectCache_.find(filepath);
    if (it != albumAspectCache_.end()) return it->second;

    // Try to get from cached pixbuf
    auto thumbIt = albumThumbCache_.find(filepath);
    if (thumbIt != albumThumbCache_.end() && thumbIt->second) {
        double ar = static_cast<double>(thumbIt->second->get_width()) / thumbIt->second->get_height();
        albumAspectCache_[filepath] = ar;
        return ar;
    }

    return 1.5; // default 3:2
}

void EditorPanel::recalculateCollageLayout ()
{
    collageLayout_.clear();
    collageScaledCache_.clear();
    collageContentHeight_ = 0;
    if (currentAlbumFiles_.empty() || !albumViewScrolled_) return;

    int viewportW = albumViewScrolled_->get_allocated_width() - 16;
    if (viewportW <= 0) viewportW = 800;

    int targetH = albumThumbHeight_;
    int gap = 4;
    int yOff = 8; // top padding

    // Justified row algorithm
    std::vector<std::pair<std::string, double>> items; // filepath, aspect ratio
    for (const auto& f : currentAlbumFiles_) {
        if (!Glib::file_test(f, Glib::FILE_TEST_EXISTS)) continue;
        items.push_back({f, getAspectRatio(f)});
    }

    size_t i = 0;
    while (i < items.size()) {
        // Accumulate items for this row
        double rowWidthSum = 0;
        size_t rowStart = i;
        while (i < items.size()) {
            double itemW = targetH * items[i].second;
            if (rowWidthSum + itemW + (i - rowStart) * gap > viewportW && i > rowStart) {
                break;
            }
            rowWidthSum += itemW;
            ++i;
        }

        size_t rowCount = i - rowStart;
        bool isLastRow = (i >= items.size());

        // Calculate actual row height to fill width exactly
        double totalGaps = (rowCount - 1) * gap;
        double rowH;
        if (!isLastRow && rowCount > 0) {
            // Scale row to fill viewport width
            double arSum = 0;
            for (size_t j = rowStart; j < i; ++j) arSum += items[j].second;
            rowH = (viewportW - totalGaps) / arSum;
        } else {
            rowH = targetH; // last row: don't stretch
        }

        int xOff = 8; // left padding
        for (size_t j = rowStart; j < i; ++j) {
            int w = static_cast<int>(rowH * items[j].second);
            int h = static_cast<int>(rowH);
            collageLayout_.push_back({xOff, yOff, w, h, items[j].first});
            xOff += w + gap;
        }

        yOff += static_cast<int>(rowH) + gap;
    }

    collageContentHeight_ = yOff + 8;
    if (albumCollageArea_) {
        albumCollageArea_->set_size_request(-1, collageContentHeight_);
        albumCollageArea_->queue_draw();
    }
}

bool EditorPanel::onCollageAreaDraw (const Cairo::RefPtr<Cairo::Context>& cr)
{
    if (collageLayout_.empty()) return true;

    // Get visible region for scroll culling
    double clipX1, clipY1, clipX2, clipY2;
    cr->get_clip_extents(clipX1, clipY1, clipX2, clipY2);

    for (const auto& item : collageLayout_) {
        // Skip items outside visible region
        if (item.y + item.h < clipY1 || item.y > clipY2) continue;

        auto cacheIt = albumThumbCache_.find(item.filepath);
        if (cacheIt != albumThumbCache_.end() && cacheIt->second) {
            // Use scaled pixbuf cache to avoid rescaling every draw
            int tw = std::max(1, item.w);
            int th = std::max(1, item.h);
            std::string cacheKey = item.filepath + "|" + std::to_string(tw) + "x" + std::to_string(th);
            auto& scaled = collageScaledCache_[cacheKey];
            if (!scaled) {
                scaled = cacheIt->second->scale_simple(tw, th, Gdk::INTERP_BILINEAR);
            }
            Gdk::Cairo::set_source_pixbuf(cr, scaled, item.x, item.y);
            cr->rectangle(item.x, item.y, item.w, item.h);
            cr->fill();

            // Rank/pick/label badges, same as browser and grid views
            auto metaIt = albumMetaCache_.find(item.filepath);
            if (metaIt != albumMetaCache_.end()) {
                drawAlbumBadges(cr, item.x, item.y, item.w, item.h, metaIt->second);
            }
        } else {
            // Placeholder rectangle
            cr->set_source_rgba(0.3, 0.3, 0.3, 0.5);
            cr->rectangle(item.x, item.y, item.w, item.h);
            cr->fill();
        }

        // Draw filename if info is shown
        if (albumShowInfo_ && albumCollageArea_) {
            Glib::ustring basename = Glib::path_get_basename(item.filepath);
            cr->set_source_rgba(0, 0, 0, 0.6);
            cr->rectangle(item.x, item.y + item.h - 18, item.w, 18);
            cr->fill();

            cr->set_source_rgb(1, 1, 1);
            cr->move_to(item.x + 4, item.y + item.h - 4);
            auto layout = albumCollageArea_->create_pango_layout(basename);
            // The UI font at the caption rung (was a hardcoded "sans 8").
            auto fontDesc = albumCollageArea_->get_style_context()->get_font();
            if (fontDesc.get_size() > 0) {
                fontDesc.set_size(static_cast<int>(fontDesc.get_size() * 0.85));
            }
            layout->set_font_description(fontDesc);
            layout->set_width((item.w - 8) * Pango::SCALE);
            layout->set_ellipsize(Pango::ELLIPSIZE_MIDDLE);
            layout->show_in_cairo_context(cr);
        }
    }

    return true;
}

bool EditorPanel::onCollageAreaClick (GdkEventButton* ev)
{
    if (!ev || ev->type != GDK_2BUTTON_PRESS || ev->button != 1) return false;

    int mx = static_cast<int>(ev->x);
    int my = static_cast<int>(ev->y);

    for (const auto& item : collageLayout_) {
        if (mx >= item.x && mx < item.x + item.w &&
            my >= item.y && my < item.y + item.h) {
            Glib::ustring filePath(item.filepath);
            hideAlbumView();
            std::thread([this, filePath]() {
                Thumbnail* thm = cacheMgr->getEntry(filePath);
                if (thm) {
                    Glib::signal_idle().connect_once([this, thm]() {
                        if (fPanel && fPanel->fileCatalog) {
                            fPanel->fileCatalog->openRequested({thm});
                        } else {
                            thm->decreaseRef();
                        }
                    });
                }
            }).detach();
            return true;
        }
    }
    return false;
}

void EditorPanel::loadAlbumThumbnails (int session, const std::vector<Glib::ustring>& files)
{
    // Split work across a few background threads. One normal-priority thread
    // per core used to compete with the GUI and the editor for every core
    // (and, on a hard disk, thrash it with that many parallel reads).
    unsigned int nThreads = std::min(4u, std::max(2u, std::thread::hardware_concurrency() / 2));
    if (nThreads > files.size()) {
        nThreads = files.size();
    }

    size_t chunkSize = (files.size() + nThreads - 1) / nThreads;

    for (unsigned int t = 0; t < nThreads; ++t) {
        size_t start = t * chunkSize;
        size_t end = std::min(start + chunkSize, files.size());
        if (start >= files.size()) break;

        std::vector<Glib::ustring> chunk(files.begin() + start, files.begin() + end);

        std::thread([this, session, chunk]() {
            steep::setWorkerPriority(steep::WorkerPriority::Background);
            for (const auto& fpath : chunk) {
                if (session != albumViewSession_) return;
                if (!Glib::file_test(fpath, Glib::FILE_TEST_EXISTS)) continue;

                Thumbnail* thm = cacheMgr->getEntry(fpath);
                if (!thm) continue;

                double scale;
                rtengine::IImage8* img = thm->processThumbImage(300, scale);
                if (!img) {
                    thm->decreaseRef();
                    continue;
                }

                AlbumItemMeta meta;
                meta.rank = thm->getRank();
                meta.pick = thm->getPick();
                meta.colorLabel = thm->getColorLabel();

                int w = img->getWidth();
                int h = img->getHeight();
                auto pixbuf = Gdk::Pixbuf::create_from_data(
                    img->getData(), Gdk::COLORSPACE_RGB, false, 8, w, h, w * 3);
                auto pixbufCopy = pixbuf->copy();
                delete img;
                thm->decreaseRef();

                Glib::ustring capturedPath = fpath;
                Glib::signal_idle().connect_once([this, session, capturedPath, pixbufCopy, meta]() {
                    if (session != albumViewSession_) return;

                    albumThumbCache_[capturedPath] = pixbufCopy;
                    albumMetaCache_[capturedPath] = meta;
                    // Cache aspect ratio
                    if (pixbufCopy->get_height() > 0) {
                        albumAspectCache_[capturedPath] =
                            static_cast<double>(pixbufCopy->get_width()) / pixbufCopy->get_height();
                    }

                    if (albumViewMode_ == AlbumViewMode::COLLAGE) {
                        // Immediately show newly loaded thumbnail (using current layout)
                        if (albumCollageArea_) albumCollageArea_->queue_draw();
                        // Debounce collage relayout: schedule one idle relayout
                        // instead of relaying out for every single thumbnail
                        if (!collageRelayoutPending_) {
                            collageRelayoutPending_ = true;
                            Glib::signal_timeout().connect_once([this]() {
                                collageRelayoutPending_ = false;
                                if (albumViewMode_ == AlbumViewMode::COLLAGE) {
                                    recalculateCollageLayout();
                                }
                            }, 100); // batch updates over 100ms
                        }
                    } else {
                        // Update matching image widget in grid
                        const auto cell = albumGridImages_.find(capturedPath.raw());
                        if (cell != albumGridImages_.end() && cell->second) {
                            Gtk::Image* const thumbImg = cell->second;
                            int srcW = pixbufCopy->get_width();
                            int srcH = pixbufCopy->get_height();
                            int thumbW = static_cast<int>(albumThumbHeight_ * 4.0 / 3.0);
                            double sc = std::min(static_cast<double>(thumbW) / srcW,
                                                 static_cast<double>(albumThumbHeight_) / srcH);
                            int dispW = std::max(1, static_cast<int>(srcW * sc));
                            int dispH = std::max(1, static_cast<int>(srcH * sc));
                            thumbImg->set(pixbufCopy->scale_simple(dispW, dispH, Gdk::INTERP_BILINEAR));
                        }
                    }
                });
            }
        }).detach();
    }
}

void EditorPanel::hideAlbumView ()
{
    if (!albumViewStack_) return;
    albumFitResizeConn_.disconnect();
    albumViewStack_->set_visible_child("editor");

    if (tbAlbumView_ && tbAlbumView_->get_active()) {
        albumViewToggleConn_.block();
        tbAlbumView_->set_active(false);
        albumViewToggleConn_.unblock();
    }

    // Ensure filmstrip is visible and redrawn after returning from album view
    if (catalogPane) {
        catalogPane->set_opacity(1.0);
    }
    if (fPanel && fPanel->fileCatalog) {
        fPanel->fileCatalog->redrawAll();
    }
}

void EditorPanel::closeAlbumView ()
{
    if (!albumViewStack_ || albumViewStack_->get_visible_child_name() != "album") {
        return;
    }

    hideAlbumView();
    if (albumBrowser_) {
        albumBrowser_->deselectAlbum();
    }
}

void EditorPanel::toggleAlbumView ()
{
    if (!tbAlbumView_ || !albumViewStack_) return;

    if (tbAlbumView_->get_active()) {
        Glib::ustring dirName;
        std::vector<Glib::ustring> files;

        if (fPanel && fPanel->fileCatalog && fPanel->fileCatalog->fileBrowser) {
            const auto& entries = fPanel->fileCatalog->fileBrowser->getEntries();
            for (const auto* entry : entries) {
                files.push_back(entry->filename);
            }
            dirName = fPanel->fileCatalog->lastSelectedDir();
            if (dirName.empty()) dirName = M("ALBUM_HEADER");
            else dirName = Glib::path_get_basename(dirName);
        }

        if (dirName.empty()) {
            albumViewStack_->set_visible_child("album");
            albumNameLabel_->set_markup("<b>" + Glib::ustring(M("ALBUM_HEADER")) + "</b>");
            albumCountLabel_->set_text(M("ALBUM_VIEW_SELECT"));
        } else if (albumViewBuilt_ && currentAlbumViewName_ == dirName && currentAlbumFiles_ == files) {
            albumViewStack_->set_visible_child("album");
            applyAlbumViewMode();
        } else {
            showAlbumView(dirName, files);
        }
    } else {
        albumFitResizeConn_.disconnect();
        albumViewStack_->set_visible_child("editor");
    }
}


void EditorPanel::open (Thumbnail* tmb, rtengine::InitialImage* isrc)
{
    using clk = std::chrono::steady_clock;
    const bool logOpen = editorOpenLogEnabled();
    const auto openStart = logOpen ? clk::now() : clk::time_point{};
    EDITOR_OPEN_LOG("[editorOpen] start file=%s\n", tmb ? tmb->getFileName().c_str() : "");
    if (tmb) {
        noteRawLoadForegroundActivity(std::string(tmb->getFileName()));
    }

    // Cancel any pending deferred Phase B from a previous open()
    deferredOpenConn_.disconnect();
    deferredCropEnableConn_.disconnect();
    beforePaneRebuildConn_.disconnect();
    ++openSession_;

    // Sync places paned position from file panel
    if (fPanel && fPanel->placespaned) {
        int pos = fPanel->placespaned->get_position();
        if (pos >= 200 && editorPlacesPaned_->get_position() != pos) {
            editorPlacesPaned_->set_position(pos);
        }
    }

    // Pick the best placeholder before close() destroys the current handler.
    // Prefer a correct new-image quick/cached thumbnail; only copy the previous
    // engine-backed preview when no new-image placeholder is available.
    const auto placeholderPickStart = logOpen ? clk::now() : clk::time_point{};
    Glib::RefPtr<Gdk::Pixbuf> oldPreview;
    double oldPreviewScale = 1.0;
    Glib::RefPtr<Gdk::Pixbuf> cachedOpenPreview;
    double cachedOpenPreviewScale = 1.0;
    const Glib::ustring openFileName = tmb->getFileName();
    const Glib::ustring quickPreviewFileName = quickPreviewFileName_;
    quickPreviewFileName_.clear();
    const bool quickPreviewMatchesOpen = !quickPreviewFileName.empty() && quickPreviewFileName == openFileName;
    bool placeholderBusy = false;
    cachedOpenPreview = steep::autolook::preview(tmb, 0);
    if (!cachedOpenPreview && previewHandler && quickPreviewMatchesOpen) {
        oldPreview = previewHandler->tryGetPreviewPixbuf(oldPreviewScale, &placeholderBusy);
        if (!oldPreview) {
            cachedOpenPreview = tmb->tryGetCachedPixbuf(cachedOpenPreviewScale);
        }
    } else if (!cachedOpenPreview) {
        cachedOpenPreview = tmb->tryGetCachedPixbuf(cachedOpenPreviewScale);
        if (!cachedOpenPreview && previewHandler) {
            oldPreview = previewHandler->tryGetPreviewPixbuf(oldPreviewScale, &placeholderBusy);
        }
    }
    if (logOpen) {
        EDITOR_OPEN_LOG("[editorOpen] placeholder pick duration=%lldms quickMatch=%d cached=%d old=%d busy=%d file=%s\n",
            editorOpenDurationMs(placeholderPickStart, clk::now()),
            static_cast<int>(quickPreviewMatchesOpen),
            static_cast<int>(static_cast<bool>(cachedOpenPreview)),
            static_cast<int>(static_cast<bool>(oldPreview)),
            static_cast<int>(placeholderBusy),
            openFileName.c_str());
    }

    const auto closeStart = logOpen ? clk::now() : clk::time_point{};
    close();
    if (logOpen) {
        EDITOR_OPEN_LOG("[editorOpen] close duration=%lldms file=%s\n",
            editorOpenDurationMs(closeStart, clk::now()),
            openFileName.c_str());
    }

    firstEnginePreviewReady_ = false;

    isProcessing = true; // prevents closing-on-init

    // initialize everything
    const auto processorSetupStart = logOpen ? clk::now() : clk::time_point{};
    openThm = tmb;

    fname = openFileName;
    if (tmb && tmb->getType() == FT_Raw) {
        setRawLoadFirstFramePending(std::string(fname), true);
    }
    const bool oldPreviewMatchesOpen = oldPreview && quickPreviewMatchesOpen;
    if (fPanel && fPanel->fileCatalog) {
        fPanel->fileCatalog->saveResetState();
    }
    lastSaveAsFileName = removeExtension (Glib::path_get_basename (fname));

    const bool refineHighDetail = refineRawOnOpen(tmb);
    const unsigned int firstFrameSession = openSession_;
    previewHandler = new PreviewHandler (
        [this, firstFrameFile = std::string(openFileName), firstFrameSession, openStart, refineHighDetail]() {
            setRawLoadFirstFramePending(firstFrameFile, false);
            if (editorOpenLogEnabled()) {
                EDITOR_OPEN_LOG("[editorOpen] first engine preview after=%lldms file=%s\n",
                    editorOpenDurationMs(openStart, std::chrono::steady_clock::now()),
                    firstFrameFile.c_str());
            }

            if (firstFrameSession != openSession_ || fname != firstFrameFile || !ipc) {
                return;
            }

            firstEnginePreviewReady_ = true;

            // Decode and the first whole-image pass are done, so the detail
            // crop -- the thing that actually paints a sharp canvas -- can
            // render now instead of waiting out the fallback timer. This flag
            // also releases the before pane's pipeline (scheduleBeforePaneRebuild).
            enableDeferredCropWindow("first-preview");

            if (!refineHighDetail) {
                return;
            }

            scheduleFinalPreviewRefinement(true);
        },
        [this, previewFile = openFileName, previewSession = firstFrameSession]() {
            scheduleFilmstripLivePreview(previewFile, previewSession);
        });

    this->isrc = isrc;
    ipc = rtengine::StagedImageProcessor::create (isrc);

    ipc->setProgressListener (this);
    ipc->setPreviewImageListener (previewHandler);
    ipc->setPreviewScale (10);  // Important
    if (logOpen) {
        EDITOR_OPEN_LOG("[editorOpen] processor setup duration=%lldms file=%s\n",
            editorOpenDurationMs(processorSetupStart, clk::now()),
            openFileName.c_str());
    }

    // --- Visual pipeline setup (placeholder + crop window) FIRST ---
    // Set up the image area with the new preview handler immediately.
    // First set a quick/cached new-image preview when available; otherwise
    // bridge with the previous image preview so the image area never blanks.
    const auto visualSetupStart = logOpen ? clk::now() : clk::time_point{};
    deferredCropWindowEnable_ = false;

    iareapanel->imageArea->setPreviewHandler (previewHandler);
    iareapanel->imageArea->setImProcCoordinator (ipc);
    navigator->previewWindow->setPreviewHandler (previewHandler);
    navigator->previewWindow->setImageArea (iareapanel->imageArea);

    // Keep something paintable immediately, then replace it with the new
    // image's cached thumbnail if one is already available. Do not render a
    // fallback thumbnail synchronously here; this runs on the GTK thread while
    // the user is waiting for the decoded image to appear.
    {
        if (oldPreview) {
            previewHandler->setPlaceholder(oldPreview, oldPreviewScale);
        }

        // Fast path: cached Pixbuf from a previous filmstrip render.
        if (!oldPreviewMatchesOpen && cachedOpenPreview) {
            const double displayScale = previewScaleFromFullSize(
                cachedOpenPreview,
                ipc->getFullWidth(),
                ipc->getFullHeight(),
                cachedOpenPreviewScale);
            previewHandler->setPlaceholder(cachedOpenPreview, displayScale);
        }
    }

    // close() clears the selection-time fit flag along with the old handler.
    // Keep every cached or partial frame fitted to the editor viewport until
    // the new processor delivers its first crop at the final display geometry.
    iareapanel->imageArea->setQuickPreviewFit(true);

    // If in single tab mode, the main crop window is not constructed the very first time
    // since there was no resize event
    // The re-enable intent must NOT be conditional on the handler being
    // enabled right now. A rapid switch cancels the previous open's deferred
    // enable (quick-preview path below) while the handler is already disabled;
    // this branch would then see getEnabled()==false, never arm the deferred
    // enable, and the handler would stay disabled for this image AND every
    // one after it — a disabled crop handler renders no detail crop, so the
    // canvas stops at the coarse preview and zoom/pan stop responding.
    if (iareapanel->imageArea->mainCropWindow) {
        if (iareapanel->imageArea->mainCropWindow->cropHandler.getEnabled()) {
            iareapanel->imageArea->mainCropWindow->cropHandler.setEnabled(false);
        }
        deferredCropWindowEnable_ = true;
        iareapanel->imageArea->mainCropWindow->cropHandler.newImage (ipc, false);
    } else {
        Gtk::Allocation alloc;
        iareapanel->imageArea->on_resized (alloc);
        if (iareapanel->imageArea->mainCropWindow) {
            if (iareapanel->imageArea->mainCropWindow->cropHandler.getEnabled()) {
                iareapanel->imageArea->mainCropWindow->cropHandler.setEnabled(false);
            }
            deferredCropWindowEnable_ = true;
        }

        // When passing a photo as an argument to the RawTherapee executable, the user wants
        // this auto-loaded photo's thumbnail to be selected and visible in the Filmstrip.
        EditorPanel::syncFileBrowser();
    }

    // Set fit zoom for the new image so the placeholder renders at the right scale.
    // Normally zoomFit is called by initialImageArrived(), but that only fires when
    // the engine delivers the first crop — too late for the placeholder.
    if (iareapanel->imageArea->mainCropWindow) {
        iareapanel->imageArea->mainCropWindow->zoomFit();
    }
    if (logOpen) {
        EDITOR_OPEN_LOG("[editorOpen] visual setup duration=%lldms file=%s\n",
            editorOpenDurationMs(visualSetupStart, clk::now()),
            openFileName.c_str());
    }

    // --- Defer heavy tool panel + profile setup briefly ---
    // Return now so GTK can paint the placeholder preview.  During rapid
    // navigation, this lets newer opens cancel stale profile/tool setup before
    // it competes with RAW decode and adjacent preload.
    {
        const unsigned int session = openSession_;
        const bool waitForRawQuiet =
            tmb
            && tmb->getType() == FT_Raw;
        deferredOpenConn_ = Glib::signal_timeout().connect(
            [this, session, tmb, waitForRawQuiet, openFileName]() -> bool {
                if (session != openSession_) {
                    return false;  // stale: a newer open() superseded us
                }
                if (waitForRawQuiet && !isRawLoadForegroundQuietForMs(kEditorPhaseBRawForegroundQuietMs)) {
                    EDITOR_OPEN_LOG("[editorOpen] phaseB deferred foreground-active file=%s\n",
                        openFileName.c_str());
                    return true;
                }
                openPhaseB(tmb);
                return false;  // one-shot
            },
            kEditorPhaseBDelayMs,
            G_PRIORITY_HIGH_IDLE + 30
        );
    }
    if (logOpen) {
        EDITOR_OPEN_LOG("[editorOpen] phaseA duration=%lldms file=%s\n",
            editorOpenDurationMs(openStart, clk::now()),
            openFileName.c_str());
    }
}

void EditorPanel::setQuickPreview (Glib::RefPtr<Gdk::Pixbuf> pixbuf, double scale, const Glib::ustring& sourceFile)
{
    if (!pixbuf) return;

    // A cache miss can finish after the RAW has already opened. Do not let
    // that late thumbnail detach the live processor or cover its edit output.
    // Compare normalized path keys — a raw string compare let same-file
    // previews through on case/separator differences, freezing the canvas
    // behind the placeholder (only initialImageArrived clears it, and no
    // new open ever happens for the same file).
    if (ipc && !sourceFile.empty()
            && editorAlbumPathKey(sourceFile.raw()) == editorAlbumPathKey(fname.raw())) {
        EDITOR_OPEN_LOG("[editorOpen] late quick preview ignored file=%s\n", sourceFile.c_str());
        return;
    }

    // With remember-zoom-and-pan active, a successor with identical
    // dimensions keeps the current zoom and pan (initialImageArrived skips
    // the re-fit) — showing the fitted placeholder would hop fit->remembered
    // and back. Keep the live canvas (bridge frame) as the transition.
    {
        const auto& opts = App::get().options();
        if (opts.rememberZoomAndPan && opts.prevdemo == PD_Sidecar && ipc && scale > 0.0) {
            const int newW = (int)std::lround(pixbuf->get_width() * scale);
            const int newH = (int)std::lround(pixbuf->get_height() * scale);
            const int curW = ipc->getFullWidth();
            const int curH = ipc->getFullHeight();
            if (curW > 0 && curH > 0
                    && std::abs(newW - curW) <= 2 && std::abs(newH - curH) <= 2) {
                EDITOR_OPEN_LOG("[editorOpen] quick preview skipped remember-zoom same-dims file=%s\n",
                                sourceFile.c_str());
                return;
            }
        }
    }

    const bool hasDeferredOpen = deferredOpenConn_.connected();
    const bool hasDeferredCropEnable = deferredCropEnableConn_.connected();

    if (!sourceFile.empty() && sourceFile != fname && (hasDeferredOpen || hasDeferredCropEnable)) {
        deferredOpenConn_.disconnect();
        deferredCropEnableConn_.disconnect();
        // Cancelling the pending enable must not also discard the fact that
        // the crop handler is still disabled: that timer was the only thing
        // that would have restored it, so the intent has to survive for the
        // open we are switching to.
        deferredCropWindowEnable_ =
            iareapanel && iareapanel->imageArea && iareapanel->imageArea->mainCropWindow
            && !iareapanel->imageArea->mainCropWindow->cropHandler.getEnabled();
        ++openSession_;
        EDITOR_OPEN_LOG("[editorOpen] quick preview canceled deferred phaseB old=%s new=%s\n",
            fname.c_str(),
            sourceFile.c_str());
    }

    if (!previewHandler) {
        previewHandler = new PreviewHandler();
        previewHandler->setPlaceholder(pixbuf, scale);
        quickPreviewFileName_ = sourceFile;

        if (iareapanel && iareapanel->imageArea) {
            iareapanel->imageArea->setPreviewHandler(previewHandler);
            iareapanel->imageArea->setQuickPreviewFit(true);
        }

        if (navigator && navigator->previewWindow) {
            navigator->previewWindow->setPreviewHandler(previewHandler);
        }

        EDITOR_OPEN_LOG("[editorOpen] quick preview primed placeholder-only file=%s\n", sourceFile.c_str());
        armQuickPreviewWatchdog();
        return;
    }

    // Disconnect the old processor's preview listener so it can't
    // overwrite our placeholder with stale frames. The processing
    // thread continues running (no unsafe abort) but its output
    // goes nowhere. open() will reconnect a new processor later.
    if (ipc) {
        ipc->setPreviewImageListener(nullptr);
    }

    if (!previewHandler->trySetPlaceholder(pixbuf, scale)) {
        EDITOR_OPEN_LOG("[editorOpen] quick preview skipped busy file=%s\n", sourceFile.c_str());
        return;
    }
    quickPreviewFileName_ = sourceFile;

    if (iareapanel && iareapanel->imageArea) {
        iareapanel->imageArea->setQuickPreviewFit(true);
    }
    armQuickPreviewWatchdog();
}

void EditorPanel::upgradeQuickPreview (Glib::RefPtr<Gdk::Pixbuf> pixbuf, double scale, const Glib::ustring& sourceFile)
{
    if (!pixbuf || scale <= 0.0 || !previewHandler || sourceFile.empty() || quickPreviewFileName_.empty()) {
        return;
    }

    const auto sourceKey = editorAlbumPathKey(sourceFile.raw());

    if (editorAlbumPathKey(quickPreviewFileName_.raw()) != sourceKey) {
        return;
    }

    // The engine's own frame for this photo has landed: it wins.
    if (firstEnginePreviewReady_ && editorAlbumPathKey(fname.raw()) == sourceKey) {
        return;
    }

    if (previewHandler->trySetPlaceholder(pixbuf, scale)) {
        EDITOR_OPEN_LOG("[editorOpen] quick preview sharpened %dx%d file=%s\n",
                        pixbuf->get_width(), pixbuf->get_height(), sourceFile.c_str());
    }
}

bool EditorPanel::setTransientEditPreview(
    const Glib::ustring& sourceFile,
    const rtengine::procparams::ProcParams* params,
    bool restore)
{
    const bool matchesOpenFile = !sourceFile.empty()
        && editorAlbumPathKey(sourceFile.raw()) == editorAlbumPathKey(fname.raw());
    if (!ipc || !matchesOpenFile) {
        return false;
    }

    // A new transient state supersedes any final-quality pass queued for the
    // previous state. EVERY exit below must leave a fresh one queued — this
    // used to reschedule only on the restore path, so a preview that ended
    // through any other branch left the image at fast-preview quality
    // permanently (the settled pass is the only route to full quality).
    deferredHighDetailConn_.disconnect();

    if (!params) {
        if (!transientEditPreviewActive_
                || editorAlbumPathKey(transientEditPreviewFile_.raw()) != editorAlbumPathKey(sourceFile.raw())) {
            scheduleFinalPreviewRefinement();
            return false;
        }

        transientEditPreviewActive_ = false;
        transientEditPreviewFile_.clear();
        if (!restore) {
            scheduleFinalPreviewRefinement();
            return true;
        }

        auto* target = ipc->beginUpdateParams();
        const int flags = rtengine::refreshBetween(*target, transientEditPreviewRestore_);
        *target = transientEditPreviewRestore_;
        ipc->endUpdateParams(flags);
        scheduleFinalPreviewRefinement();
        return true;
    }

    if (!transientEditPreviewActive_) {
        ipc->getParams(&transientEditPreviewRestore_);
        transientEditPreviewActive_ = true;
        transientEditPreviewFile_ = sourceFile;
    } else if (editorAlbumPathKey(transientEditPreviewFile_.raw()) != editorAlbumPathKey(sourceFile.raw())) {
        scheduleFinalPreviewRefinement();
        return false;
    }

    auto* target = ipc->beginUpdateParams();
    const int flags = rtengine::refreshBetween(*target, *params);
    *target = *params;
    ipc->endUpdateParams(flags);
    scheduleFinalPreviewRefinement();
    return true;
}

void EditorPanel::armQuickPreviewWatchdog()
{
    quickPreviewWatchdogConn_.disconnect();
    quickPreviewRecoverAttempts_ = 0;

    // The thumbnail placeholder must always be a short-lived transition
    // state. If it is still covering the canvas seconds later, some link in
    // the open chain was dropped (a cancelled open, a detached preview
    // listener) — recover instead of leaving a frozen, unzoomable still.
    quickPreviewWatchdogConn_ = Glib::signal_timeout().connect(
        [this]() -> bool {
            if (!iareapanel || !iareapanel->imageArea
                    || !iareapanel->imageArea->getQuickPreviewFit()) {
                return false;  // placeholder resolved normally
            }

            ++quickPreviewRecoverAttempts_;
            const bool sameFile = !quickPreviewFileName_.empty() && !fname.empty()
                && editorAlbumPathKey(quickPreviewFileName_.raw()) == editorAlbumPathKey(fname.raw());

            EDITOR_OPEN_LOG("[editorOpen] quick preview watchdog attempt=%d sameFile=%d qp=%s open=%s\n",
                            quickPreviewRecoverAttempts_, (int)sameFile,
                            quickPreviewFileName_.c_str(), fname.c_str());

            if (sameFile && ipc) {
                // The file is open but its output is hidden or detached:
                // reattach the preview listener and force a settled render.
                // refreshProcessingState(false) drops the placeholder when
                // that render lands.
                if (previewHandler) {
                    ipc->setPreviewImageListener(previewHandler);
                }
                ipc->startProcessing(M_HIGHQUAL | M_MONITOR);
            } else if (fPanel && quickPreviewRecoverAttempts_ <= 2) {
                // The open itself never landed — re-trigger it for the
                // browser's current selection (the photo this placeholder
                // was shown for).
                fPanel->openSelectedInEditor();
            }

            if (quickPreviewRecoverAttempts_ >= 4) {
                // Give up hiding: a live (if momentarily stale) canvas beats
                // a frozen still that ignores zoom.
                iareapanel->imageArea->setQuickPreviewFit(false);
                quickPreviewFileName_.clear();
                return false;
            }
            return true;
        },
        2500,
        G_PRIORITY_LOW);
}

void EditorPanel::scheduleBeforePaneRebuild()
{
    // Replaces gating on the edited image's first frame. That gate suppressed
    // scrub loads only as a side effect of superseded opens never reaching that
    // frame -- protection RawLoadGate and close()'s cancel already provide --
    // while costing every deliberate switch the whole wait. Session-guarded, so
    // a superseded open drops its rebuild before it starts.
    beforePaneRebuildConn_.disconnect();
    const unsigned int session = openSession_;

    beforePaneRebuildConn_ = Glib::signal_timeout().connect(
        [this, session]() -> bool {
            if (session == openSession_ && beforeAfter && beforeAfter->get_active()) {
                beforeAfterToggled();
            }

            return false;
        },
        kBeforePaneRebuildDelayMs);
}

void EditorPanel::enableDeferredCropWindow(const char* reason)
{
    // Armed by openPhaseB, fired by whichever comes first: the engine's first
    // preview frame or the fallback timer. Both routes land here, so the crop
    // is enabled exactly once per open.
    //
    // The live timer connection IS the armed flag -- deliberately, rather than
    // a separate bool that could drift out of sync with it (see the crop-enable
    // latch bug this panel already grew once). It stays connected while its own
    // callback runs, so the fallback route passes this check too, and it is
    // still disconnected when a preview frame arrives before openPhaseB has
    // armed anything, which is when enabling would race the profile load.
    if (!deferredCropWindowEnable_
            || !deferredCropEnableConn_.connected()
            || !iareapanel
            || !iareapanel->imageArea
            || !iareapanel->imageArea->mainCropWindow) {
        return;
    }

    deferredCropEnableConn_.disconnect();
    deferredCropWindowEnable_ = false;
    iareapanel->imageArea->mainCropWindow->enable();
    EDITOR_OPEN_LOG("[editorOpen] crop-enable reason=%s file=%s\n", reason, fname.c_str());
}

namespace
{

int editBenchEnvInt(const char* name, int fallback, int minimum, int maximum)
{
    const char* const value = g_getenv(name);

    if (value == nullptr || value[0] == '\0') {
        return fallback;
    }

    const int parsed = std::atoi(value);

    return parsed < minimum ? minimum : (parsed > maximum ? maximum : parsed);
}

}

/**
 * Synthetic exposure drag for latency measurement.
 *
 * STEEP_EDIT_BENCH=<steps> (plus STEEP_EDIT_BENCH_INTERVAL_MS, default 120)
 * walks the exposure slider back and forth around its opening value once the
 * image is up, so the engine sees a realistic stream of coalescing edits with
 * no mouse automation involved. Pair with STEEP_EDIT_TRACE=1 for the
 * per-stage breakdown and the submit-to-paint latency of every step.
 */
void EditorPanel::startEditLatencyBench()
{
    if (editBenchConn_.connected() || !tpc || !ipc) {
        return;
    }

    const int steps = editBenchEnvInt("STEEP_EDIT_BENCH", 0, 0, 500);

    if (steps <= 0) {
        return;
    }

    const int intervalMs = editBenchEnvInt("STEEP_EDIT_BENCH_INTERVAL_MS", 120, 10, 5000);
    // Real-drag mode moves the widget at mouse-motion rate and lets the
    // Adjuster debounce decide how many edits reach the engine -- the only
    // way to see the update rate a user actually gets while dragging.
    editBenchRealDrag_ = g_getenv("STEEP_EDIT_BENCH_REALDRAG") != nullptr;
    editBenchTarget_ = editBenchEnvInt("STEEP_EDIT_BENCH_TARGET", 0, 0, 2);

    rtengine::procparams::ProcParams current;
    ipc->getParams(&current);
    editBenchBaseEv_ = current.toneCurve.expcomp;
    editBenchRemaining_ = steps;
    editBenchStep_ = 0;

    std::printf("[editBench] realDrag=%d starting steps=%d intervalMs=%d baseEv=%.2f file=%s\n",
                editBenchRealDrag_ ? 1 : 0, steps, intervalMs, editBenchBaseEv_, fname.c_str());
    std::fflush(stdout);

    const unsigned int session = openSession_;

    editBenchConn_ = Glib::signal_timeout().connect(
        [this, session]() -> bool {
            if (session != openSession_ || !tpc || !ipc) {
                return false;
            }

            if (editBenchRemaining_ <= 0) {
                // Settle back on the value the image opened with, so a
                // measurement run does not leave the profile modified.
                tpc->benchDriveExposure(editBenchBaseEv_);
                std::printf("[editBench] finished\n");
                std::fflush(stdout);
                return false;
            }

            --editBenchRemaining_;
            ++editBenchStep_;

            // Shallow triangle wave: every step is a real tone change, and
            // the excursion stays well away from clipping.
            const int phase = editBenchStep_ % 8;
            const double offset = 0.05 * (phase < 4 ? phase : 8 - phase);

            tpc->benchDriveExposure(editBenchBaseEv_ + offset, editBenchRealDrag_, editBenchTarget_);

            return true;
        },
        intervalMs);
}

void EditorPanel::scheduleFinalPreviewRefinement(bool imageOpen)
{
    deferredHighDetailConn_.disconnect();
    const unsigned int session = openSession_;
    const Glib::ustring sourceFile = fname;
    const unsigned int refinementGeneration = ++finalPreviewRefinementGeneration_;

    // Queue settled quality after the input quiet period. The processor
    // coalesces flags safely during an in-flight render; waiting on the
    // aggregate progress flag can stall refinement for unrelated work.

    deferredHighDetailConn_ = Glib::signal_timeout().connect(
        [this, session, sourceFile, refinementGeneration]() -> bool {
            if (session != openSession_
                    || refinementGeneration != finalPreviewRefinementGeneration_
                    || fname != sourceFile
                    || !ipc) {
                return false;
            }
            const unsigned long long completedSerial =
                rtengine::getSettledPreviewSerial(ipc);
            auto attempts = std::make_shared<int>(1);
            auto busyTicks = std::make_shared<int>(0);
            EDITOR_OPEN_LOG("[editorPreview] requested settled refinement file=%s attempt=1\n",
                            sourceFile.c_str());
            if (previewHandler) {
                ipc->setPreviewImageListener(previewHandler);
            }
            ipc->startProcessing(M_HIGHQUAL | M_MONITOR);

            deferredHighDetailConn_ = Glib::signal_timeout().connect(
                [this, session, sourceFile, refinementGeneration, completedSerial, attempts, busyTicks]() -> bool {
                    if (session != openSession_
                            || refinementGeneration != finalPreviewRefinementGeneration_
                            || fname != sourceFile
                            || !ipc) {
                        return false;
                    }

                    if (rtengine::getSettledPreviewSerial(ipc) > completedSerial) {
                        EDITOR_OPEN_LOG("[editorPreview] settled refinement published file=%s attempt=%d\n",
                                        sourceFile.c_str(), *attempts);
                        return false;
                    }

                    if (rtengine::isPreviewPassBusy(ipc)) {
                        // The request is still running or queued (a settled
                        // 26 MP pass with local adjustments can take longer
                        // than this timer). Asking again would queue a second
                        // full-quality pass behind it, and escalating to ALL
                        // a third, each holding its own working buffers. Wait
                        // instead; that is not an attempt. Still bounded: a
                        // pipeline that stays busy for a minute is left alone.
                        constexpr int kMaxBusyTicks = 40;
                        if (++*busyTicks > kMaxBusyTicks) {
                            EDITOR_OPEN_LOG("[editorPreview] settled refinement still busy, giving up the watch file=%s\n",
                                            sourceFile.c_str());
                            return false;
                        }
                        return true;
                    }

                    if (++*attempts > 4) {
                        // Repeating M_HIGHQUAL|M_MONITOR has not published
                        // anything, which means the pipeline keeps aborting
                        // before imageReady() — most often mid-pipeline state
                        // left stale by an abort. Nothing else will ever retry
                        // for this image, so spend one full reprocess to
                        // rebuild that state rather than leave the canvas
                        // stuck at fast-demosaic quality forever. Bounded: the
                        // handler stops here either way.
                        EDITOR_OPEN_LOG("[editorPreview] settled refinement timed out file=%s attempts=%d forcing full reprocess\n",
                                        sourceFile.c_str(), *attempts - 1);
                        std::fprintf(stderr,
                                     "Settled preview never published for '%s'; forcing a full reprocess.\n",
                                     sourceFile.c_str());

                        if (previewHandler) {
                            ipc->setPreviewImageListener(previewHandler);
                        }

                        ipc->startProcessing(ALL);
                        return false;
                    }

                    // Reattaching is harmless and repairs a listener detached
                    // by a rapid image switch. The processing flags coalesce,
                    // so retrying cannot create parallel editor renders.
                    if (previewHandler) {
                        ipc->setPreviewImageListener(previewHandler);
                    }
                    EDITOR_OPEN_LOG("[editorPreview] retrying settled refinement file=%s attempt=%d processing=%d\n",
                                    sourceFile.c_str(), *attempts, static_cast<int>(isProcessing));
                    ipc->startProcessing(M_HIGHQUAL | M_MONITOR);
                    return true;
                },
                1500,
                G_PRIORITY_LOW);
            return false;
        },
        imageOpen ? kEditorOpenHighDetailDelayMs : kEditorHighDetailDelayMs,
        G_PRIORITY_LOW);
}

void EditorPanel::scheduleFilmstripLivePreview(
    const Glib::ustring& sourceFile,
    unsigned int sourceSession)
{
    pendingFilmstripPreviewFile_ = sourceFile;
    pendingFilmstripPreviewSession_ = sourceSession;

    if (filmstripPreviewUpdateConn_.connected()) {
        return;
    }

    // Downsampling and publishing a filmstrip tile can take both the
    // engine image lock and the browser lock. During a drag coalesce frames
    // into the latest tile without rearming the timer on every frame.
    // close() cancels either source.
    const auto publish = [this]() {
        const Glib::ustring sourceFile = pendingFilmstripPreviewFile_;
        const unsigned int sourceSession = pendingFilmstripPreviewSession_;
        pendingFilmstripPreviewFile_.clear();
        updateFilmstripLivePreview(sourceFile, sourceSession);
        return false;
    };
    if (steep::editActivity().active() && firstEnginePreviewReady_) {
        filmstripPreviewUpdateConn_ = Glib::signal_timeout().connect(
            publish, kFilmstripEditIntervalMs, G_PRIORITY_LOW);
    } else {
        filmstripPreviewUpdateConn_ = Glib::signal_idle().connect(publish, G_PRIORITY_LOW);
    }
}

void EditorPanel::updateFilmstripLivePreview(
    const Glib::ustring& sourceFile,
    unsigned int sourceSession)
{
    if (sourceSession != openSession_
        || sourceFile != fname
        || !previewHandler
        || !openThm
        || !fPanel
        || !fPanel->fileCatalog
        || !fPanel->fileCatalog->fileBrowser) {
        return;
    }

    auto* entry = fPanel->fileCatalog->fileBrowser->findEntry(sourceFile);
    if (!entry || entry->thumbnail != openThm) {
        return;
    }

    const auto deviceSize = entry->getLivePreviewDeviceSize();
    double imageScale = 1.0;
    auto pixbuf = previewHandler->getScaledEnginePreview(
        deviceSize.width,
        deviceSize.height,
        imageScale);
    if (pixbuf) {
        entry->setLiveEditorPreview(
            pixbuf,
            imageScale,
            previewHandler->getCropParams());
    }
}

void EditorPanel::scheduleEditorRenderCapture()
{
    // Let the settled frame reach the preview handler (it arrives through its
    // own idle) and let a burst of edits finish before taking a copy.
    editorRenderCaptureConn_.disconnect();
    editorRenderCaptureConn_ = Glib::signal_timeout().connect(
        [this]() -> bool {
            captureEditorRender();
            return false;
        },
        400,
        G_PRIORITY_LOW);
}

void EditorPanel::captureEditorRender()
{
    if (!ipc || !openThm || !previewHandler || isProcessing) {
        return;
    }

    // Only a settled (full-quality) frame that nothing newer has replaced is
    // "the image these params produce"; interactive passes may skip the
    // preview, and a mask view is not the photograph.
    const unsigned long long settledSerial = rtengine::getSettledPreviewSerial(ipc);
    if (settledSerial == 0 || settledSerial == lastCapturedSettledSerial_
            || rtengine::isPreviewShowingMask(ipc)) {
        return;
    }

    // Untouched images have nothing the thumbnail pipeline would miss.
    if (!openThm->hasProcParams() && !(tpc && tpc->getChangedState())) {
        return;
    }

    int fullW = 0;
    int fullH = 0;
    int previewLongEdge = 0;
    if (!previewHandler->getEnginePreviewFullSize(fullW, fullH, &previewLongEdge)) {
        return;
    }

    // Never upscale the engine preview; cap what is stored on disk.
    const int longEdge = std::min(1280, previewLongEdge);
    const double fit = std::min(1.0, static_cast<double>(longEdge) / std::max(fullW, fullH));
    const int targetW = std::max(1, static_cast<int>(std::lround(fullW * fit)));
    const int targetH = std::max(1, static_cast<int>(std::lround(fullH * fit)));

    double imageScale = 1.0;
    const auto render = previewHandler->getScaledEnginePreview(targetW, targetH, imageScale);
    if (!render) {
        return;
    }

    rtengine::procparams::ProcParams params;
    ipc->getParams(&params);

    bool paramsOnDisk = false;
    if (!openThm->trySetEditorRender(render, params, fullW, fullH, paramsOnDisk)) {
        // A worker holds the thumbnail; try again shortly rather than block.
        if (!isProcessing) {
            scheduleEditorRenderCapture();
        }
        return;
    }

    lastCapturedSettledSerial_ = settledSerial;

    // With the params already on disk the render can be written now;
    // otherwise the next flush (view switch, close) writes it.
    if (paramsOnDisk) {
        EditorCleanupExecutor::instance().save(openThm, SaveRequest::Render);
    }
}

void EditorPanel::openPhaseB (Thumbnail* tmb)
{
    using clk = std::chrono::steady_clock;
    const bool logOpen = editorOpenLogEnabled();
    const auto phaseStart = logOpen ? clk::now() : clk::time_point{};
    const Glib::ustring phaseFileName = fname;
    noteRawLoadForegroundActivity(std::string(phaseFileName));

    if (iareapanel && iareapanel->imageArea) {
        const bool imageAreaMapped = iareapanel->imageArea->get_mapped();
        const int imageAreaWidth = iareapanel->imageArea->get_allocated_width();
        const int imageAreaHeight = iareapanel->imageArea->get_allocated_height();
        const bool imageAreaReady = imageAreaMapped && imageAreaWidth > 1 && imageAreaHeight > 1;

        if (!imageAreaReady) {
            const unsigned int session = openSession_;
            EDITOR_OPEN_LOG("[editorOpen] phaseB deferred image-area mapped=%d width=%d height=%d file=%s\n",
                static_cast<int>(imageAreaMapped), imageAreaWidth, imageAreaHeight, phaseFileName.c_str());
            deferredOpenConn_ = Glib::signal_timeout().connect(
                [this, session]() -> bool {
                    if (session != openSession_ || !openThm) {
                        return false;
                    }
                    if (!iareapanel || !iareapanel->imageArea) {
                        return true;
                    }
                    const bool mapped = iareapanel->imageArea->get_mapped();
                    const int width = iareapanel->imageArea->get_allocated_width();
                    const int height = iareapanel->imageArea->get_allocated_height();
                    if (!mapped || width <= 1 || height <= 1) {
                        return true;
                    }
                    openPhaseB(openThm);
                    return false;
                },
                50);
            return;
        }
    } else {
        const unsigned int session = openSession_;
        EDITOR_OPEN_LOG("[editorOpen] phaseB deferred missing-image-area file=%s\n", phaseFileName.c_str());
        deferredOpenConn_ = Glib::signal_timeout().connect(
            [this, session]() -> bool {
                if (session != openSession_ || !openThm) {
                    return false;
                }
                if (!iareapanel || !iareapanel->imageArea) {
                    return true;
                }
                openPhaseB(openThm);
                return false;
            },
            50);
        return;
    }

    // An actual open is the commit point. Preloading, hovering and browser
    // selection never reach this point. Wait without blocking GTK if the
    // chosen photo has not finished analysis, and drop superseded opens.
    const auto lookResult = steep::autolook::applyOnOpen(*tmb);
    if (lookResult == steep::autolook::OpenResult::Pending) {
        const unsigned session = openSession_;
        deferredOpenConn_ = Glib::signal_timeout().connect([this, session]() {
            if (session == openSession_ && openThm) openPhaseB(openThm);
            return false;
        }, 25);
        return;
    }
    if (lookResult == steep::autolook::OpenResult::Failed) {
        error(M("FILEBROWSER_LOOK_FAILED"), phaseFileName);
    }

    EDITOR_OPEN_LOG("[editorOpen] phaseB start file=%s\n", phaseFileName.c_str());

    // The twin takes a foreground RAW lease. Starting it in open() made
    // our own quiet-period check wait for a second decode before even
    // starting the first preview. The session, viewport and Auto Look are
    // ready now, so the decode can overlap the fast pass as intended.
    if (refineRawOnOpen(tmb) && isrc && isrc->getImageSource()
            && isrc->getImageSource()->isRAW()
            && isrc->getImageSource()->getFrameCount() == 1
            && !isrc->getImageSource()->hasPrecomputedFullQuality()
            // During fast paging a second decode takes the RAW gate from
            // the next selection. The settled pass still uses the full
            // sidecar method on the already decoded source.
            && !(fPanel && fPanel->scrubbingRaw())) {
        auto twin = std::make_shared<rtengine::FullQualityTwin>();
        ipc->setFullQualityTwin(twin);
        tmb->increaseRef();
        FullQualityTwinExecutor::instance().submit(phaseFileName, tmb, twin);
    }

    history->resetSnapShotNumber();
    navigator->setInvalid(ipc->getFullWidth(), ipc->getFullHeight());
    EDITOR_OPEN_LOG("[editorOpen] phaseB step history-nav file=%s\n", phaseFileName.c_str());

    tpc->initImage (ipc, tmb->getType() == FT_Raw);
    tpc->setThumbnail(openThm);
    EDITOR_OPEN_LOG("[editorOpen] phaseB step tpc-init file=%s\n", phaseFileName.c_str());

    // Notify MCP server about the active editor panel
    if (parent && parent->getMcpServer()) {
        parent->getMcpServer()->setEditorPanel(this);
    }
    EDITOR_OPEN_LOG("[editorOpen] phaseB step mcp file=%s\n", phaseFileName.c_str());

    ipc->setHistogramListener (this);
    iareapanel->imageArea->indClippedPanel->silentlyDisableSharpMask();

    rtengine::ImageSource* is = isrc->getImageSource();
    is->setProgressListener ( this );
    EDITOR_OPEN_LOG("[editorOpen] phaseB step listeners file=%s\n", phaseFileName.c_str());

    // try to load the last saved parameters from the cache or from the paramfile file.
    // For an untouched file this builds the default-profile params in memory only:
    // merely opening a photo must not write a sidecar or flip it to "edited"
    // (which used to swap its browser thumbnail to a different render).
    ProcParams* ldprof = openThm->createProcParamsForUpdate (true, false, false, false); // will be freed by initProfile
    EDITOR_OPEN_LOG("[editorOpen] phaseB step load-profile file=%s\n", phaseFileName.c_str());

    const auto& options = App::get().options();
    // initialize profile
    Glib::ustring defProf = openThm->getType() == FT_Raw ? options.defProfRaw : options.defProfImg;
    presetListPanel->setImageProcessor(ipc);
    presetListPanel->setThumbnail(openThm);
    EDITOR_OPEN_LOG("[editorOpen] phaseB step preset-bind file=%s\n", phaseFileName.c_str());
    presetListPanel->initProfile (defProf, ldprof);
    tpc->resetChangedState();
    EDITOR_OPEN_LOG("[editorOpen] phaseB step preset-init file=%s\n", phaseFileName.c_str());
    colorMgmtToolBar->updateProcessor();
    EDITOR_OPEN_LOG("[editorOpen] phaseB step color-mgmt file=%s\n", phaseFileName.c_str());
    if (deferredCropWindowEnable_ && iareapanel->imageArea->mainCropWindow) {
        const unsigned int session = openSession_;
        deferredCropEnableConn_.disconnect();
        // Fallback only: enableDeferredCropWindow() normally runs the moment the
        // engine hands over its first preview frame, which on a warm switch is
        // roughly 300ms earlier than this timer. The timer still caps the wait
        // for opens whose first frame is slow or never arrives at all.
        deferredCropEnableConn_ = Glib::signal_timeout().connect(
            [this, session]() -> bool {
                if (session == openSession_) {
                    enableDeferredCropWindow("phaseB-timeout");
                }

                return false;
            },
            kEditorCropEnableFallbackMs,
            G_PRIORITY_DEFAULT_IDLE
        );
        EDITOR_OPEN_LOG("[editorOpen] phaseB step crop-enable-deferred file=%s\n", phaseFileName.c_str());
    }

    presetListPanel->setInitialFileName (fname);
    EDITOR_OPEN_LOG("[editorOpen] phaseB step initial-filename file=%s\n", phaseFileName.c_str());

    openThm->addThumbnailListener (this);
    EDITOR_OPEN_LOG("[editorOpen] phaseB step thumbnail-listener file=%s\n", phaseFileName.c_str());

    // Start the comparison pane here rather than from the metadata idle below:
    // that idle does not run until ~145ms in, which left the second decode
    // starting no earlier than the edited image's own first frame and the pane
    // blank for ~450ms of every switch.
    if (beforeAfter->get_active()) {
        scheduleBeforePaneRebuild();
    }

    if (logOpen) {
        EDITOR_OPEN_LOG("[editorOpen] phaseB core duration=%lldms file=%s\n",
            editorOpenDurationMs(phaseStart, clk::now()),
            phaseFileName.c_str());
    }

    const unsigned int metadataSession = openSession_;
    idle_register.add(
        [this, metadataSession]() -> bool {
            if (metadataSession != openSession_ || !ipc || !openThm) {
                return false;
            }

            // Update filmstrip action bar controls only when the visible
            // state changes; imports commonly have long runs with identical
            // rating/pick values.
            const int newRating = openThm->getRank();
            if (filmstripCurrentRating != newRating) {
                filmstripCurrentRating = newRating;
                updateFilmstripStars(filmstripCurrentRating);
            }

            const int newPick = openThm->getPick();
            if (filmstripCurrentPick_ != newPick) {
                filmstripCurrentPick_ = newPick;
                updateFilmstripFlagBtn();
            }

            // Update EXIF info strip
            const rtengine::FramesMetaData* idata = ipc->getInitialImage()->getMetaData();
            if (idata && idata->hasExif()) {
                Glib::ustring exifStr = Glib::ustring::compose(
                    "ISO %1    %2mm    f/%3    %4sec",
                    idata->getISOSpeed(),
                    Glib::ustring::format(std::fixed, std::setprecision(0), idata->getFocalLen()),
                    Glib::ustring(idata->apertureToString(idata->getFNumber())),
                    Glib::ustring(idata->shutterToString(idata->getShutterSpeed()))
                );
                exifInfo->set_markup(exifStr);

                // Extended block revealed on hover: what the strip doesn't say
                if (exifDetail_) {
                    int ww = -1, hh = -1;
                    idata->getDimensions(ww, hh);
                    if (ww <= 0) {
                        ww = ipc->getFullWidth();
                        hh = ipc->getFullHeight();
                    }

                    const Glib::ustring make = idata->getMake(), model = idata->getModel();
                    const auto camera = model.casefold().find(make.casefold()) == 0 ? model : make + " " + model;
                    Glib::ustring detailStr = Glib::ustring::compose(
                        "%1\n%2",
                        escapeHtmlChars(camera),
                        escapeHtmlChars(idata->getLens()));

                    const auto captured = idata->getDateTime();
                    if (captured.tm_year > 0 && captured.tm_mday > 0) {
                        std::ostringstream date;
                        date << std::put_time(&captured, "%Y-%m-%d  %H:%M:%S");
                        detailStr += "\n" + escapeHtmlChars(date.str());
                    }

                    const Glib::ustring expcomp(idata->expcompToString(idata->getExpComp(), true));
                    if (!expcomp.empty()) {
                        detailStr += Glib::ustring::compose("\n%1 EV", escapeHtmlChars(expcomp));
                    }

                    if (ww > 0 && hh > 0) {
                        detailStr += Glib::ustring::compose(
                            "\n%1 MP (%2×%3)",
                            Glib::ustring::format(std::fixed, std::setprecision(1), (float)ww * hh / 1000000),
                            ww, hh);
                    }

                    exifDetail_->set_markup(detailStr);
                }
            } else {
                exifInfo->set_markup("");
                if (exifDetail_) {
                    exifDetail_->set_markup("");
                }
                if (exifDetailRevealer_) {
                    exifDetailRevealer_->set_reveal_child(false);
                }
            }

            info_toggled ();


            return false;
        },
        G_PRIORITY_DEFAULT_IDLE
    );

    // Defer directory-tree highlighting so filesystem traversal cannot delay
    // the image from appearing (notably on cross-filesystem WSL2 mounts).
    if (editorDirBrowser_) {
        scheduleEditorDirSync(browserDirectory(), "openPhaseB", kEditorDirSyncAfterOpenDelayMs);
    }

    if (logOpen) {
        EDITOR_OPEN_LOG("[editorOpen] phaseB scheduled duration=%lldms file=%s\n",
            editorOpenDurationMs(phaseStart, clk::now()),
            phaseFileName.c_str());
    }
    noteRawLoadForegroundActivity(std::string(phaseFileName));

    // Latency measurement harness; a no-op unless STEEP_EDIT_BENCH is set.
    // Delayed past the open's own settled refinement so the bench measures
    // steady-state editing rather than the tail of the load.
    if (g_getenv("STEEP_EDIT_BENCH") != nullptr) {
        const unsigned int benchSession = openSession_;
        Glib::signal_timeout().connect_once(
            [this, benchSession]() {
                if (benchSession == openSession_) {
                    startEditLatencyBench();
                }
            },
            2500);
    }
}

void EditorPanel::close ()
{
    beforePaneRebuildConn_.disconnect();
    // A sync still waiting for the edit stream to go quiet lands now, while
    // this image's engine and thumbnail are both still here.
    if (thumbnailParamsSyncConn_.connected()) {
        syncThumbnailParamsNow();
    }
    using clk = std::chrono::steady_clock;
    const bool logClose = editorOpenLogEnabled();
    const Glib::ustring closingFname = fname;
    auto closeStepStart = logClose ? clk::now() : clk::time_point{};
    auto logCloseStep = [&](const char* step) {
        if (!logClose) {
            return;
        }

        const auto now = clk::now();
        EDITOR_OPEN_LOG("[editorOpen] close step %s duration=%lldms file=%s\n",
            step,
            editorOpenDurationMs(closeStepStart, now),
            closingFname.c_str());
        closeStepStart = now;
    };

    // Cancel any pending deferred Phase B from open(). Keep the deferred
    // directory sync alive across same-folder photo switches so the quiet-time
    // gate can coalesce it instead of re-queuing identical sidebar scans.
    deferredOpenConn_.disconnect();
    deferredCropEnableConn_.disconnect();
    deferredHighDetailConn_.disconnect();
    editBenchConn_.disconnect();
    filmstripPreviewUpdateConn_.disconnect();
    quickPreviewWatchdogConn_.disconnect();
    pendingFilmstripPreviewFile_.clear();
    deferredCropWindowEnable_ = false;
    quickPreviewFileName_.clear();
    setRawLoadFirstFramePending(std::string(closingFname), false);

    // Clear MCP server reference before closing
    if (parent && parent->getMcpServer()) {
        auto* mcpSrv = parent->getMcpServer();
        if (mcpSrv->getEditorPanel() == this) {
            mcpSrv->setEditorPanel(nullptr);
        }
    }
    logCloseStep("deferred-cancel");

    // Cancel any pending async loads to prevent stale callbacks
    if (beforeAfterCancel_) {
        beforeAfterCancel_->store(true);
        beforeAfterCancel_.reset();
    }
    logCloseStep("before-after-cancel");

        // Last chance to hand the settled render to the thumbnail; the cleanup
        // job below writes it once the params are flushed.
        editorRenderCaptureConn_.disconnect();
        captureEditorRender();
        lastCapturedSettledSerial_ = 0;

        if (ipc) {
            // Signal the old processing thread to abort ASAP so it stops
            // competing for CPU with the new image's processing. Before the
            // shared tool panel is rebound to another IPC, detach every
            // listener pointer the old processor might use for late callbacks.
            ipc->signalStop();
            if (beforeIpc) {
                beforeIpc->signalStop();
            }
            logCloseStep("signal-stop");

            detachEditorProcessorListeners(ipc);
            detachEditorProcessorListeners(beforeIpc);
            setRawLoadEditorActivity(std::string(closingFname), false);
            if (fPanel) {
                fPanel->setEditorProcessingActivity(false);
            }
            logCloseStep("listener-detach");

            // Disconnect preset panel from processor before closing
            presetListPanel->setImageProcessor(nullptr);
        presetListPanel->setThumbnail(nullptr);
        logCloseStep("preset-detach");

        // Capture profile data for async save before losing ipc/openThm.
        // Initial profile loading is not a user edit; avoid grabbing the
        // thumbnail mutex on every browse when nothing changed.
        const bool paramsChanged = tpc && tpc->getChangedState();
        ProcParams savedParams;
        if (paramsChanged) {
            ipc->getParams (&savedParams);
        }
        logCloseStep("get-params");

        tpc->closeImage ();
        scheduleOptionsWrite();
        logCloseStep("tpc-close");

        rtengine::ImageSource* is = isrc->getImageSource();
        is->setProgressListener ( nullptr );
        logCloseStep("source-detach");

        if (beforeIpc) {
            beforeIpc->setPreviewImageListener (nullptr);
        }
        logCloseStep("before-preview-detach");

        // Clear before/after linked view pointers so no stale references
        // remain while the before state is cleaned up in open().
        if (beforeIarea) {
            iareapanel->setBeforeAfterViews (nullptr, iareapanel);
            iareapanel->imageArea->iLinkedImageArea = nullptr;
            iareapanel->imageArea->isBeforeView = false;
        }
        logCloseStep("before-area-detach");

        // Disconnect crop handlers from old crops BEFORE deferring IPC
        // destruction.  The deferred thread deletes the IPC which deletes
        // its Crop objects.  Without this, cropHandler.crop would be a
        // dangling pointer when open()->newImage() tries to use it.
        if (iareapanel && iareapanel->imageArea->mainCropWindow) {
            iareapanel->imageArea->mainCropWindow->cropHandler.disconnectCrop();
        }
        logCloseStep("crop-detach");

        if (iareapanel) {
            iareapanel->imageArea->setPreviewHandler (nullptr);
            iareapanel->imageArea->setImProcCoordinator (nullptr);
            tpc->editModeSwitchedOff();
        }
        logCloseStep("imagearea-detach");

        navigator->previewWindow->setPreviewHandler (nullptr);

        ipc->setPreviewImageListener (nullptr);
        logCloseStep("preview-detach");

        // Defer stopProcessing + IPC destruction to background thread.
        // stopProcessing() blocks until processing finishes, which can
        // take seconds for large RAWs — too long for the UI thread.
        bool savedFileExists = false;
        if (!cacheMgr->getKnownFilePresence(fname, savedFileExists)) {
            savedFileExists = Glib::file_test(fname, Glib::FILE_TEST_EXISTS);
        }
        logCloseStep("file-exists");
        {
            rtengine::StagedImageProcessor* old = ipc;
            PreviewHandler* oldHandler = previewHandler;
            Thumbnail* releaseThm = nullptr;
            int releaseRefCount = 0;
            rtengine::InitialImage* recentInitialImage = nullptr;
            std::function<void(rtengine::InitialImage*)> cacheRecentInitialImage;

            if (paramsChanged && savedFileExists) {
                // Publish RAM state before another editor can reopen this
                // thumbnail. A queued disk job must never replay old params.
                openThm->setProcParams(savedParams, nullptr, EDITOR, false);
            }

            if (openThm) {
                if (savedFileExists && fPanel && openThm->getType() == FT_Raw && isrc) {
                    recentInitialImage = isrc;
                    recentInitialImage->increaseRef();
                    cacheRecentInitialImage = fPanel->makeRecentInitialImageCacheFunc(fname, true);
                }

                releaseThm = openThm;
                openThm = nullptr;
                if (releaseThm->removeThumbnailListenerNoRelease(this)) {
                    ++releaseRefCount;
                }
                ++releaseRefCount;
                if (savedFileExists) {
                    EditorCleanupExecutor::instance().save(releaseThm,
                        paramsChanged ? SaveRequest::ChangedOnClose : SaveRequest::Render);
                }
            }

            ipc = nullptr;
            previewHandler = nullptr;

            // A single persistent worker serializes teardown and reuses its
            // OpenMP team across image switches. Detached cleanup threads left
            // one retained libgomp team behind for every old image on Windows.
            EditorCleanupExecutor::instance().enqueue([old, oldHandler, releaseThm, releaseRefCount, recentInitialImage, cacheRecentInitialImage]() {
                old->stopProcessing();

                delete oldHandler;
                rtengine::StagedImageProcessor::destroy(old);

                if (recentInitialImage) {
                    recentInitialImage->getImageSource()->flush();
                    if (cacheRecentInitialImage) {
                        cacheRecentInitialImage(recentInitialImage);
                    } else {
                        recentInitialImage->decreaseRef();
                    }
                }

                if (releaseThm) {
                    for (int i = 0; i < releaseRefCount; ++i) {
                        releaseThm->decreaseRef();
                    }
                }
            });
        }
        logCloseStep("cleanup-enqueue");

        // Thumbnail ref drops can close cache entries and block on thumbnail
        // processing; release them in the cleanup thread after the listener is
        // already detached above.
        logCloseStep("thumbnail-release");
    } else if (previewHandler) {
        if (iareapanel && iareapanel->imageArea) {
            iareapanel->imageArea->setPreviewHandler(nullptr);
        }

        if (navigator && navigator->previewWindow) {
            navigator->previewWindow->setPreviewHandler(nullptr);
        }

        delete previewHandler;
        previewHandler = nullptr;
        logCloseStep("preview-only-delete");
    }

    // closeImage retires the request before we drop its full-size result.
    // A worker returning from inference cannot repopulate a cleared cache.
    if (!closingFname.empty()) {
        rtengine::AIDenoiseManager::getInstance().clearCacheFor(closingFname);
    }
}

void EditorPanel::saveProfile ()
{
    if (!ipc || !openThm) {
        return;
    }

    // If the file was deleted, do not generate ghost entries
    if (Glib::file_test (fname, Glib::FILE_TEST_EXISTS)) {
        ProcParams params;
        if (!tpc || !tpc->quickPreviewSource (params)) {   // never a hover preview
            ipc->getParams (&params);
        }

        // This runs on every switch back to the browser, and setProcParams
        // rewrites the sidecar, the cache entry and the XMP metadata whenever
        // it is called with updateCacheNow — even when nothing was edited.
        // Skip the whole round trip when the parameters already match — but
        // only if no RAM-only sync (setProgressState runs one after every
        // render) still owes the disk a flush, or edits would never persist
        // on a view switch and could be lost entirely on exit.
        if (openThm->procParamsMatch (params) && !openThm->hasUnsavedParams ()) {
            return;
        }

        // A file with no profile on disk that the user never touched has
        // nothing worth persisting: writing it would create a sidecar, mark
        // the file edited and re-render its thumbnail. The engine fills in
        // values on its own after open (camera white balance, auto levels),
        // so a parameter comparison cannot tell that apart; the tool panels'
        // change flag can (it is reset right after the profile is applied).
        if (!openThm->hasProcParams () && tpc && !tpc->getChangedState ()) {
            return;
        }

        // Will call updateCache, which will update both the cached and sidecar files if necessary
        openThm->setProcParams (params, nullptr, EDITOR);
        EditorCleanupExecutor::instance().recordSave(openThm);

        // The JPEG encode stays off the GUI thread; exit drains the executor.
        EditorCleanupExecutor::instance().save(openThm, SaveRequest::Render);
    }
}

void EditorPanel::saveProfileAsync ()
{
    if (!ipc || !openThm) {
        return;
    }

    ProcParams params;
    ipc->getParams (&params);

    // Same RAM-only fast paths as saveProfile — see the comments there.
    if (openThm->procParamsMatch (params) && !openThm->hasUnsavedParams ()) {
        EDITOR_OPEN_LOG("[saveAsync] skip match file=%s\n", fname.c_str());
        return;
    }

    if (!openThm->hasProcParams () && tpc && !tpc->getChangedState ()) {
        EDITOR_OPEN_LOG("[saveAsync] skip unchanged file=%s\n", fname.c_str());
        return;
    }

    EDITOR_OPEN_LOG("[saveAsync] enqueue file=%s\n", fname.c_str());

    // Publish on the GUI thread for the unguarded listener list. The writer
    // handles the stat and all disk work and is drained before shutdown.
    openThm->setProcParams (params, nullptr, EDITOR, /*updateCacheNow=*/false);
    EditorCleanupExecutor::instance().save(openThm, SaveRequest::ProfileAndRender);
}

void queueThumbnailParamsFlush (Thumbnail* thm)
{
    if (thm) {
        EditorCleanupExecutor::instance().save(thm, SaveRequest::Profile);
    }
}

bool thumbnailSavesPending ()
{
    return EditorCleanupExecutor::instance().savesPending();
}

void prepareThumbnailDeletion (const std::vector<Glib::ustring>& files)
{
    EditorCleanupExecutor::instance().prepareDeletion(files);
}

void finishThumbnailDeletion (const Glib::ustring& file, bool removed)
{
    EditorCleanupExecutor::instance().finishDeletion(file, removed);
}

void waitForThumbnailSaves (Thumbnail* thm, bool changingName)
{
    if (thm) {
        EditorCleanupExecutor::instance().waitFor(thm, changingName);
    } else {
        EditorCleanupExecutor::instance().drain();
    }
}

void EditorPanel::drainBackgroundSaves ()
{
    EditorCleanupExecutor::instance().drain();
}

void EditorPanel::debugNudgeExposure ()
{
    // Debug rig for the switch self-test: leaves the open image with a real
    // uncommitted exposure edit so the next view switch exercises the
    // background sidecar save. Never called outside STEEP_SWITCH_SELFTEST.
    if (tpc) {
        tpc->benchDriveExposure(0.30);
    }
}

Glib::ustring EditorPanel::getShortName ()
{
    if (openThm) {
        return Glib::path_get_basename (openThm->getFileName ());
    } else {
        return "";
    }
}

Glib::ustring EditorPanel::getFileName () const
{
    if (openThm) {
        return openThm->getFileName ();
    } else {
        return "";
    }
}

void EditorPanel::procParamsChanged(
    const rtengine::procparams::ProcParams* params,
    const rtengine::ProcEvent& ev,
    const Glib::ustring& descr,
    const ParamsEdited* paramsEdited
)
{
    // Compare the last submitted framing, even while the Before worker is
    // still rendering an earlier crop. Leave its queued look and masks alone.
    if (beforeIpc && beforeGeometry_.update(*params)) {
        beforeGeometry_.apply(*beforeIpc->beginUpdateParams());
        beforeIpc->endUpdateParams(ev);

        // Geometry (e.g. the crop) changed — refit the before pane so it
        // cannot stay stuck showing the old cropped framing after an undo.
        // Routed through the crop-preview helper so a clipped pane refits
        // to the crop rather than to the discarded frame around it.
        if (beforeIarea && beforeIarea->imageArea
                && beforeIarea->imageArea->mainCropWindow) {
            beforeIarea->imageArea->setCropPreviewSolid (
                iareapanel->imageArea->isCropPreviewSolid());
        }
    }

    // Slider drags can use responsive preview work while they are active.
    // Once the edit stream goes quiet, request exactly one full-detail pass.
    // Profile changes MUST schedule it too: editor-side quick actions (Auto
    // Edit commits, presets) land through profileChange and otherwise leave
    // the canvas at fast-preview quality with nothing queued to settle it.
    // Only the photo-load event is excluded — the open path runs its own
    // deferred refinement. The scheduler self-coalesces, so overlapping
    // schedules are harmless.
    if (ev != rtengine::EvPhotoLoaded) {
        scheduleFinalPreviewRefinement();
    }

    info_toggled();
}

void EditorPanel::clearParamChanges()
{
}

void EditorPanel::setProgress(double p)
{
    bool scheduleIdle = false;

    {
        std::lock_guard<std::mutex> lock(progressUiMutex_);
        queuedProgressValue_ = p;
        queuedProgressHasValue_ = true;

        if (!progressUiIdlePending_) {
            progressUiIdlePending_ = true;
            scheduleIdle = true;
        }
    }

    if (scheduleIdle) {
        idle_register.add(
            [this]() -> bool {
                flushQueuedProgressUI();
                return false;
            }
        );
    }
}

void EditorPanel::setProgressStr(const Glib::ustring& str)
{
    bool scheduleIdle = false;

    {
        std::lock_guard<std::mutex> lock(progressUiMutex_);
        queuedProgressStr_ = str;

        if (!progressUiIdlePending_) {
            progressUiIdlePending_ = true;
            scheduleIdle = true;
        }
    }

    if (scheduleIdle) {
        idle_register.add(
            [this]() -> bool {
                flushQueuedProgressUI();
                return false;
            }
        );
    }
}

void EditorPanel::flushQueuedProgressUI()
{
    double value = -1.0;
    Glib::ustring str;

    {
        std::lock_guard<std::mutex> lock(progressUiMutex_);
        if (queuedProgressHasValue_) {
            value = queuedProgressValue_;
            queuedProgressValue_ = -1.0;
            queuedProgressHasValue_ = false;
        }
        str = queuedProgressStr_;
        queuedProgressStr_.clear();
        progressUiIdlePending_ = false;
    }

    setprogressStrUI(value, str, progressLabel);
}

void EditorPanel::setProgressState(bool inProcessing)
{
    const unsigned int activitySession = openSession_;
    const Glib::ustring activityFile = fname;
    setRawLoadEditorActivity(std::string(activityFile), inProcessing);

    bool scheduleIdle = false;
    {
        std::lock_guard<std::mutex> lock(progressUiMutex_);
        queuedProcessingState_ = inProcessing;
        queuedProcessingSession_ = activitySession;
        queuedProcessingFile_ = activityFile;
        if (!processingStateUiIdlePending_) {
            processingStateUiIdlePending_ = true;
            scheduleIdle = true;
        }
    }

    if (!scheduleIdle) {
        return;
    }

    epih->pending++;
    idle_register.add(
        [this]() -> bool {
            bool inProcessing = false;
            unsigned int activitySession = 0;
            Glib::ustring activityFile;
            {
                std::lock_guard<std::mutex> lock(progressUiMutex_);
                inProcessing = queuedProcessingState_;
                activitySession = queuedProcessingSession_;
                activityFile = queuedProcessingFile_;
                processingStateUiIdlePending_ = false;
            }

            if (epih->destroyed) {
                if (epih->pending == 1) {
                    delete epih;
                } else {
                    --epih->pending;
                }
                return false;
            }

            if (activitySession != openSession_ || activityFile != fname) {
                if (inProcessing) {
                    setRawLoadEditorActivity(std::string(activityFile), false);
                }
                --epih->pending;
                return false;
            }

            epih->epanel->refreshProcessingState(inProcessing);
            --epih->pending;

            return false;
        }
    );
}

void EditorPanel::error(const Glib::ustring& descr)
{
    parent->error(descr);
}

void EditorPanel::error(const Glib::ustring& title, const Glib::ustring& descr)
{
    epih->pending++;

    idle_register.add(
        [this, descr, title]() -> bool
        {
            if (epih->destroyed) {
                if (epih->pending == 1) {
                    delete epih;
                } else {
                    --epih->pending;
                }

                return false;
            }

            epih->epanel->displayError(title, descr);
            --epih->pending;

            return false;
        }
    );
}

void EditorPanel::displayError(const Glib::ustring& title, const Glib::ustring& descr)
{
    GtkWidget* msgd = gtk_message_dialog_new_with_markup (nullptr,
                      GTK_DIALOG_DESTROY_WITH_PARENT,
                      GTK_MESSAGE_ERROR,
                      GTK_BUTTONS_OK,
                      "<b>%s</b>",
                      descr.data());
    gtk_window_set_title ((GtkWindow*)msgd, title.data());
    g_signal_connect_swapped (msgd, "response",
                              G_CALLBACK (gtk_widget_destroy),
                              msgd);
    gtk_widget_show_all (msgd);
}

// This is only called from the ThreadUI, so within the gtk thread
void EditorPanel::refreshProcessingState (bool inProcessingP)
{
    if (fPanel) {
        fPanel->setEditorProcessingActivity(inProcessingP);
    }

    if (tpc) {
        tpc->setProcessingActivity(inProcessingP);
    }

    double val;
    Glib::ustring str;

    if (inProcessingP) {
        if (processingStartedTime == 0) {
            processingStartedTime = ::time (nullptr);
        }

        val = 1.0;
        str = "PROGRESSBAR_PROCESSING";
    } else {
        // A finished render of the open image must never stay hidden behind a
        // stale thumbnail placeholder (same-file quick preview or an aborted
        // switch): drop the overlay so the canvas shows the live result.
        if (iareapanel && iareapanel->imageArea
                && !quickPreviewFileName_.empty()
                && editorAlbumPathKey(quickPreviewFileName_.raw()) == editorAlbumPathKey(fname.raw())) {
            iareapanel->imageArea->setQuickPreviewFit(false);
            quickPreviewFileName_.clear();
        }

        // Set proc params of thumbnail. It saves it into the cache and updates
        // the file browser -- once the edit stream has gone quiet.
        if (ipc && openThm && tpc->getChangedState()) {
            scheduleThumbnailParamsSync();
        }

        scheduleEditorRenderCapture();

        // Ring a sound if it was a long event
        if (processingStartedTime != 0) {
            time_t curTime = ::time (nullptr);

            const auto& options = App::get().options();
            if (::difftime (curTime, processingStartedTime) > options.sndLngEditProcDoneSecs) {
                SoundManager::playSoundAsync (options.sndLngEditProcDone);
            }

            processingStartedTime = 0;
        }

        // Set progress bar "done"
        val = 0.0;
        str = "PROGRESSBAR_READY";

#ifdef _WIN32

        // Maybe accessing "parent", which is a Gtk object, can justify to get the Gtk lock...
        if (!firstProcessingDone && static_cast<RTWindow*> (parent)->getIsFullscreen()) {
            parent->fullscreen();
        }

#endif
        firstProcessingDone = true;
    }

    isProcessing = inProcessingP;
    refinementStatusConn_.disconnect();
    setprogressStrUI(val, str, progressLabel);
    if (inProcessingP && firstProcessingDone) {
        // Short edits need no status flash. Leave real progress alone.
        const unsigned session = openSession_;
        refinementStatusConn_ = Glib::signal_timeout().connect([this, session]() {
            if (session == openSession_ && isProcessing && !progressLabel->get_visible()) {
                progressLabel->set_text(M("PROGRESSBAR_REFINING"));
                progressLabel->pulse();
                progressLabel->show();
            }
            return false;
        }, 180);
    }
}

void EditorPanel::scheduleThumbnailParamsSync ()
{
    thumbnailParamsSyncConn_.disconnect();
    thumbnailParamsSyncConn_ = Glib::signal_timeout().connect([this]() -> bool {
        if (isProcessing) {
            return true; // still editing: check again next tick
        }

        syncThumbnailParamsNow();
        return false;
    }, 300);
}

void EditorPanel::syncThumbnailParamsNow ()
{
    thumbnailParamsSyncConn_.disconnect();

    if (ipc && openThm && tpc && tpc->getChangedState()) {
        rtengine::procparams::ProcParams pparams;
        ipc->getParams (&pparams);
        openThm->setProcParams (pparams, nullptr, EDITOR, false);
        // The render capture compares against the thumbnail's params.
        scheduleEditorRenderCapture();
    }
}

void EditorPanel::info_toggled ()
{

    if (!ipc || !openThm) {
        return;
    }

    const rtengine::FramesMetaData* idata = ipc->getInitialImage()->getMetaData();

    const bool hasExif = idata && idata->hasExif();
    int ww = -1, hh = -1;
    if (hasExif) {
        idata->getDimensions(ww, hh);
        if (ww <= 0) {
            ww = ipc->getFullWidth();
            hh = ipc->getFullHeight();
        }
    }
    const auto& file = openThm->getFileName().raw();
    if (infoSession_ == openSession_ && infoFile_ == file && infoWidth_ == ww && infoHeight_ == hh) {
        return;
    }
    infoSession_ = openSession_;
    infoFile_ = file;
    infoWidth_ = ww;
    infoHeight_ = hh;

    Glib::ustring infoString;
    if (hasExif) {
        Glib::ustring expcomp;
        infoString = Glib::ustring::compose ("%1 + %2\n<span size=\"small\">f/</span><span size=\"large\">%3</span>  <span size=\"large\">%4</span><span size=\"small\">s</span>  <span size=\"small\">%5</span><span size=\"large\">%6</span>  <span size=\"large\">%7</span><span size=\"small\">mm</span>",
                                              escapeHtmlChars (idata->getMake() + " " + idata->getModel()),
                                              escapeHtmlChars (idata->getLens()),
                                              Glib::ustring (idata->apertureToString (idata->getFNumber())),
                                              Glib::ustring (idata->shutterToString (idata->getShutterSpeed())),
                                              M ("QINFO_ISO"), idata->getISOSpeed(),
                                              Glib::ustring::format (std::setw (3), std::fixed, std::setprecision (2), idata->getFocalLen()));

        expcomp = Glib::ustring (idata->expcompToString (idata->getExpComp(), true)); // maskZeroexpcomp

        if (!expcomp.empty ()) {
            infoString = Glib::ustring::compose ("%1  <span size=\"large\">%2</span><span size=\"small\">EV</span>",
                                                  infoString,
                                                  expcomp /*Glib::ustring(idata->expcompToString(idata->getExpComp()))*/);
        }

        infoString = Glib::ustring::compose ("%1\n<span size=\"small\">%2</span><span>%3</span>",
                                              infoString,
                                              escapeHtmlChars (Glib::path_get_dirname (openThm->getFileName())) + G_DIR_SEPARATOR_S,
                                              escapeHtmlChars (Glib::path_get_basename (openThm->getFileName()))  );

        //megapixels
        infoString = Glib::ustring::compose ("%1\n<span size=\"small\">%2 MP (%3x%4)</span>",
                                             infoString,
                                             Glib::ustring::format (std::setw (4), std::fixed, std::setprecision (1), (float)ww * hh / 1000000),
                                             ww, hh);

        //adding special characteristics
        bool isHDR = idata->getHDR();
        bool isPixelShift = idata->getPixelShift();
        unsigned int numFrames = idata->getFrameCount();
        if (isHDR) {
            infoString = Glib::ustring::compose ("%1\n" + M("QINFO_HDR"), infoString, numFrames);
            if (numFrames == 1) {
                int sampleFormat = idata->getSampleFormat();
                infoString = Glib::ustring::compose ("%1 / %2", infoString, M(Glib::ustring::compose("SAMPLEFORMAT_%1", sampleFormat)));
            }
        } else if (isPixelShift) {
            infoString = Glib::ustring::compose ("%1\n" + M("QINFO_PIXELSHIFT"), infoString, numFrames);
        } else if (numFrames > 1) {
            infoString = Glib::ustring::compose ("%1\n" + M("QINFO_FRAMECOUNT"), infoString, numFrames);
        }
    } else {
        infoString = M ("QINFO_NOEXIF");
    }

    iareapanel->imageArea->setInfoText (std::move(infoString));
}

void EditorPanel::collapseLeftSidebarForEdit ()
{
    if (hidehp && hidehp->get_active()) {
        // Programmatic collapse — must not overwrite the user's remembered
        // sidebar preference (options.editorShowLeftSidebar).
        programmaticSidebarChange_ = true;
        hidehp->set_active(false);  // triggers hideHistoryActivated
        programmaticSidebarChange_ = false;
    }
}

void EditorPanel::setAnimationLayoutPause (bool& flag, bool paused)
{
    if (flag == paused) {
        return;
    }

    ThumbBrowserBase* browser =
        (fPanel && fPanel->fileCatalog) ? fPanel->fileCatalog->fileBrowser : nullptr;

    if (!browser) {
        flag = false;
        return;
    }

    if (paused) {
        browser->pauseLayout();
    } else {
        browser->resumeLayout();
    }

    flag = paused;
}

void EditorPanel::hideHistoryActivated ()
{
    auto& options = App::get().mut_options();
    const bool show = hidehp->get_active();
    // Only genuine user toggles update the remembered preference; the
    // programmatic collapse on view switches must not.
    if (!programmaticSidebarChange_) {
        options.editorShowLeftSidebar = show;
    }
    hidehp->set_image(show ? *iHistoryHide : *iHistoryShow);

    leftAnim_.stop();
    // A cancelled animation never reaches its terminal frame, so release any
    // pause it was still holding before starting the next one.
    setAnimationLayoutPause(leftAnimLayoutPaused_, false);

    // Slides from wherever the panel currently is, so toggling again in
    // mid-flight reverses instead of snapping to the far end first.
    const auto slideLeft = [this](bool in) {
        setAnimationLayoutPause(leftAnimLayoutPaused_, true);
        leftAnim_ = steep::motion::toggle(*hpanedr, leftAnimFraction_, in, steep::motion::Duration::Large,
            [this](double fraction) {
                leftAnimFraction_ = fraction;
                hpanedr->queue_allocate();
            },
            [this, in]() {
                if (!in) {
                    leftbox->hide();
                    leftbox->set_no_show_all(true);
                    hpanedr->queue_allocate();
                }
                setAnimationLayoutPause(leftAnimLayoutPaused_, false);
            });
    };

    if (show) {
        // Show immediately, then animate in
        leftbox->set_no_show_all(false);
        leftbox->show_all();
        slideLeft(true);

        Glib::ustring dirToSync = pendingEditorDirSyncDir_;
        if (dirToSync.empty()) {
            dirToSync = browserDirectory();
        }
        pendingEditorDirSyncDir_.clear();
        pendingEditorDirSyncDue_ = std::chrono::steady_clock::time_point{};
        scheduleEditorDirSync(dirToSync, "leftPanelShown", 0);
    } else {
        const Glib::ustring dirToSync = browserDirectory();
        if (!dirToSync.empty()) {
            deferredDirSyncConn_.disconnect();
            ++editorDirSyncGeneration_;
            pendingEditorDirSyncDir_ = dirToSync;
            pendingEditorDirSyncDue_ = std::chrono::steady_clock::time_point{};
            EDITOR_OPEN_LOG("[editorOpen] dir sync postponed source=leftPanelHidden hidden=1 file=%s\n",
                pendingEditorDirSyncDir_.c_str());
        }

        // Animate out, then hide
        slideLeft(false);
    }

    // Update filmstrip + toolbar margins so sidebars don't overlap content.
    // The sidebar's own allocation refines this as soon as it has one; this
    // call is what covers the moment before that, when it is being hidden and
    // will not be allocated again.
    applyLeftSidebarInset(show ? options.dirBrowserWidth : 0);

    tbShowHideSidePanels_managestate();
}


void EditorPanel::tbRightPanel_1_toggled ()
{
    /*
        removeIfThere (hpanedr, vboxright, false);
        if (tbRightPanel_1->get_active()){
            hpanedr->pack2(*vboxright, false, true);
            tbRightPanel_1->set_image (*iRightPanel_1_Hide);
        }
        else {
            tbRightPanel_1->set_image (*iRightPanel_1_Show);
        }
        tbShowHideSidePanels_managestate();
        */
    if (vboxright) {
        const bool show = tbRightPanel_1->get_active();
        tbRightPanel_1->set_image(show ? *iRightPanel_1_Hide : *iRightPanel_1_Show);

        rightAnim_.stop();

        if (show) {
            vboxright->show();
        }

        // Continues from the panel's current position, so a second toggle in
        // mid-flight reverses smoothly.
        rightAnim_ = steep::motion::toggle(*hpanedr, rightAnimFraction_, show, steep::motion::Duration::Large,
            [this](double fraction) {
                rightAnimFraction_ = fraction;
                hpanedr->queue_allocate();
            },
            [this, show]() {
                if (!show) {
                    vboxright->hide();
                    hpanedr->queue_allocate();
                }
            });

        // Update filmstrip + toolbar margins so sidebars don't overlap content
        int rightMargin = show ? editorToolPanelInsetWidth() : 0;
        if (catalogPane) {
            catalogPane->set_margin_end(rightMargin);
        }
        if (albumViewBox_) {
            albumViewBox_->set_margin_end(rightMargin);
        }
        if (editorToolbarTop_) {
            editorToolbarTop_->set_margin_end(rightMargin);
        }
        if (beforeAfterBox) {
            beforeAfterBox->set_margin_end(rightMargin);
        }
        if (topEdgeGrip_) {
            topEdgeGrip_->set_margin_end(rightMargin);
        }

        tbShowHideSidePanels_managestate();
    }
}

void EditorPanel::tbTopPanel_1_visible (bool visible)
{
    // The button is no longer in the toolbar -- the filmstrip edge grip
    // replaced it, so that is what this now shows or hides.
    if (topEdgeGrip_) {
        topEdgeGrip_->set_no_show_all(!visible);
        topEdgeGrip_->set_visible(visible);
    }
}

void EditorPanel::getQueueOverlayInsets (int& left, int& top, int& right) const
{
    // Left sidebar inset
    left = (leftbox && leftbox->get_visible()) ? leftbox->get_allocated_width () : 0;

    // Right sidebar inset
    right = (vboxright && vboxright->get_visible()) ? vboxright->get_allocated_width () : 0;

    // Top filmstrip inset — nothing to clear when the strip sits at the
    // bottom, since the queue drawer comes down from the top.
    top = (catalogPane && catalogPane->get_visible() && !App::get().options().filmstripAtBottom)
        ? catalogPane->get_allocated_height () : 0;
}

void EditorPanel::animateEditorIn(bool skipFilmstrip)
{
    // No transition here: the panels are simply put in their final state.
    // Show filmstrip if enabled (a running show/hide slide owns it meanwhile)
    if (catalogPane && App::get().options().editorFilmStripOpened && !topAnim_.running()) {
        catalogPane->set_opacity(1.0);
        catalogPane->show();
    }

    if (editorToolbarBottom_) {
        editorToolbarBottom_->set_opacity(1.0);
    }

    hpanedr->queue_allocate();
}

void EditorPanel::tbTopPanel_1_toggled ()
{
    if (!catalogPane) return; // catalogPane does not exist in multitab mode

    auto& options = App::get().mut_options();
    const bool show = tbTopPanel_1->get_active();
    options.editorFilmStripOpened = show;
    tbTopPanel_1->set_image(show ? *iTopPanel_1_Hide : *iTopPanel_1_Show);

    const bool wasMidSlide = topAnim_.running();
    topAnim_.stop();
    setAnimationLayoutPause(topAnimLayoutPaused_, false);

    // Reverse from the current height when toggled in mid-slide. Otherwise
    // start from where the strip really is: view switches show and hide it
    // without going through here.
    if (!wasMidSlide) {
        topAnimFraction_ = catalogPane->get_visible() ? 1.0 : 0.0;
    }

    const auto applyHeight = [this](double fraction) {
        topAnimFraction_ = fraction;
        catalogPane->set_size_request(-1, std::max(1, static_cast<int>(filmstripFullHeight_ * fraction)));
        catalogPane->set_opacity(fraction);
    };

    if (show) {
        // Update target from actual content height
        if (!wasMidSlide && fPanel && fPanel->fileCatalog && fPanel->fileCatalog->fileBrowser) {
            int actualH = fPanel->fileCatalog->fileBrowser->getEffectiveHeight();
            if (actualH > 0) {
                filmstripFullHeight_ = actualH;
            }
        }
        // Show at its current (normally zero) height, then animate open
        applyHeight(topAnimFraction_);
        catalogPane->show();
    }

    // Thumbnail layout stays paused for the whole slide. The height is still
    // requested per frame: the image area below has to follow the strip.
    setAnimationLayoutPause(topAnimLayoutPaused_, true);
    topAnim_ = steep::motion::toggle(*catalogPane, topAnimFraction_, show, steep::motion::Duration::Large,
        applyHeight,
        [this, show]() {
            topAnimFraction_ = show ? 1.0 : 0.0;
            if (!show) {
                catalogPane->hide();
            }
            catalogPane->set_size_request(-1, -1);
            catalogPane->set_opacity(1.0);
            setAnimationLayoutPause(topAnimLayoutPaused_, false);
        });

    tbShowHideSidePanels_managestate();
}

bool EditorPanel::onFilmstripButtonPress (GdkEventButton* event)
{
    if (!event || event->button != 3) {
        return false;
    }

    showFilmstripSizePopover();
    return true;  // keep right-click from toggling the filmstrip
}

void EditorPanel::showFilmstripSizePopover ()
{
    Gtk::Widget* anchor = topEdgeGrip_ ? static_cast<Gtk::Widget*>(topEdgeGrip_)
                                       : static_cast<Gtk::Widget*>(tbTopPanel_1);

    if (!anchor) {
        return;
    }

    if (!filmstripSizePopover_) {
        filmstripSizePopover_ = new Gtk::Popover(*anchor);

        auto* box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 4));
        box->set_margin_start(10);
        box->set_margin_end(10);
        box->set_margin_top(8);
        box->set_margin_bottom(8);

        auto* label = Gtk::manage(new Gtk::Label(M("EDITOR_FILMSTRIP_SIZE")));
        label->set_halign(Gtk::ALIGN_START);
        box->pack_start(*label, Gtk::PACK_SHRINK);

        { auto* zs = Gtk::manage(new MyHScale()); zs->setZoomStyle(true); filmstripSizeScale_ = zs; }
        filmstripSizeScale_->set_range(64.0, 200.0);
        filmstripSizeScale_->set_increments(2.0, 16.0);
        filmstripSizeScale_->set_digits(0);
        filmstripSizeScale_->set_draw_value(true);
        filmstripSizeScale_->set_value_pos(Gtk::POS_RIGHT);
        filmstripSizeScale_->set_size_request(220, -1);
        filmstripSizeScale_->signal_value_changed().connect(
            sigc::mem_fun(*this, &EditorPanel::onFilmstripSizeChanged));
        box->pack_start(*filmstripSizeScale_, Gtk::PACK_SHRINK);

        filmstripSizePopover_->add(*box);
        filmstripSizePopover_->set_position(Gtk::POS_BOTTOM);
        box->show_all();
    }

    // Same option saveThumbnailHeight() persists for the editor filmstrip
    const auto& options = App::get().options();
    filmstripSizeScale_->set_value(
        !options.sameThumbSize ? options.thumbSizeTab : options.thumbSize);

    filmstripSizePopover_->popup();
}

void EditorPanel::onFilmstripSizeChanged ()
{
    if (!filmstripSizeScale_) {
        return;
    }

    // Throttle, not debounce: applying on every slider tick is too heavy
    // (each resize relayouts the strip and queues thumbnail re-renders),
    // but the strip should still follow the drag live. One apply per ~80ms
    // reads the latest slider value at fire time, so the final position is
    // always applied too.
    if (filmstripSizeApplyConn_.connected()) {
        return;
    }
    filmstripSizeApplyConn_ = Glib::signal_timeout().connect(
        [this]() -> bool {
            if (filmstripSizeScale_) {
                applyFilmstripSize(static_cast<int>(filmstripSizeScale_->get_value() + 0.5));
            }
            return false;
        },
        80);
}

void EditorPanel::applyFilmstripSize (int value)
{
    const auto& options = App::get().options();
    const int current = !options.sameThumbSize ? options.thumbSizeTab : options.thumbSize;
    if (value == current) {
        return;
    }

    if (fPanel && fPanel->fileCatalog && fPanel->fileCatalog->fileBrowser) {
        // Resizes the entries live and persists the new height into options
        // (saveThumbnailHeight), so it becomes the user's default.
        fPanel->fileCatalog->fileBrowser->setThumbnailHeight(value);

        const int actualH = fPanel->fileCatalog->fileBrowser->getEffectiveHeight();
        if (actualH > 0) {
            filmstripFullHeight_ = actualH;
        }
    }
}

/*
 * WARNING: Take care of the simpleEditor value when adding or modifying shortcut keys,
 *          since handleShortcutKey is now also triggered in simple editor mode
 */
bool EditorPanel::handleShortcutKey (GdkEventKey* event)
{

    bool ctrl = event->state & GDK_CONTROL_MASK;
    bool shift = event->state & GDK_SHIFT_MASK;
    bool alt = event->state & GDK_MOD1_MASK;
    const bool altgr = steep::shortcut::altGr(*event);

    // Editor Layout
    switch (event->keyval) {
        case GDK_KEY_L:
            if (tbTopPanel_1) {
                tbTopPanel_1->set_active (!tbTopPanel_1->get_active());    // toggle top panel
            }

            if (ctrl) {
                hidehp->set_active (!hidehp->get_active());    // toggle History (left panel)
            }

            if (alt) {
                tbRightPanel_1->set_active (!tbRightPanel_1->get_active());    // toggle right panel
            }

            return true;
            break;

        case GDK_KEY_l:
            if (!shift && !alt /*&& !ctrl*/) {
                hidehp->set_active (!hidehp->get_active()); // toggle History (left panel)
                return true;
            }

            if (alt && !ctrl) { // toggle right panel
                tbRightPanel_1->set_active (!tbRightPanel_1->get_active());
                return true;
            }

            if (alt && ctrl) { // toggle left and right panels
                hidehp->set_active (!hidehp->get_active());
                tbRightPanel_1->set_active (!tbRightPanel_1->get_active());
                return true;
            }

            break;

        case GDK_KEY_m: // Maximize preview panel: hide top AND right AND history panels
            if (!ctrl && !alt) {
                toggleSidePanels();
                return true;
            }

            break;

        case GDK_KEY_M: // Maximize preview panel: hide top AND right AND history panels AND (fit image preview)
            if (!ctrl && !alt) {
                toggleSidePanelsZoomFit();
                return true;
            }

            break;
    }

    if (!alt && !ctrl && !altgr && steep::shortcut::digit(*event) == 9) {
        iareapanel->imageArea->previewModePanel->togglebackColor();
        return true;
    }

    if (!alt) {
        if (!ctrl) {
            // Normal
            switch (event->keyval) {
                case GDK_KEY_bracketright:
                    tpc->coarse->rotateRight();
                    return true;

                case GDK_KEY_bracketleft:
                    tpc->coarse->rotateLeft();
                    return true;

                case GDK_KEY_i:
                case GDK_KEY_I:
                    iareapanel->imageArea->infoEnabled (!App::get().options().showInfo);
                    return true;

                case GDK_KEY_B:
                case GDK_KEY_backslash:
                    beforeAfter->set_active (!beforeAfter->get_active());
                    return true;

                case GDK_KEY_plus:
                case GDK_KEY_equal:
                case GDK_KEY_KP_Add:
                    iareapanel->imageArea->zoomPanel->zoomInClicked();
                    return true;

                case GDK_KEY_minus:
                case GDK_KEY_underscore:
                case GDK_KEY_KP_Subtract:
                    iareapanel->imageArea->zoomPanel->zoomOutClicked();
                    return true;

                case GDK_KEY_z://GDK_1
                    iareapanel->imageArea->zoomPanel->zoom11Clicked();
                    return true;

                case GDK_KEY_r: //preview mode Red
                    iareapanel->imageArea->previewModePanel->toggleR();
                    return true;

                case GDK_KEY_g: //preview mode Green
                    iareapanel->imageArea->previewModePanel->toggleG();
                    return true;

                case GDK_KEY_b: //preview mode Blue
                    iareapanel->imageArea->previewModePanel->toggleB();
                    return true;

                case GDK_KEY_p: //preview mode Sharpening Contrast mask
                    iareapanel->imageArea->indClippedPanel->toggleSharpMask();
                    return true;

                case GDK_KEY_v: //preview mode Luminosity
                    iareapanel->imageArea->previewModePanel->toggleL();
                    return true;

                case GDK_KEY_F: //preview mode Focus Mask
                    iareapanel->imageArea->indClippedPanel->toggleFocusMask();
                    return true;

                case GDK_KEY_less:
                    iareapanel->imageArea->indClippedPanel->toggleClipped (false);
                    return true;

                case GDK_KEY_greater:
                    iareapanel->imageArea->indClippedPanel->toggleClipped (true);
                    return true;

                case GDK_KEY_f:
                    iareapanel->imageArea->zoomPanel->zoomFitCropClicked();
                    return true;

                case GDK_KEY_F5:
                    openThm->openDefaultViewer ((event->state & GDK_SHIFT_MASK) ? 2 : 1);
                    return true;

                case GDK_KEY_y: // synchronize filebrowser with image in Editor
                    if (!App::get().isSimpleEditor() && fPanel && !fname.empty()) {
                        fPanel->fileCatalog->selectImage (fname, false);
                        return true;
                    }

                    break; // to avoid gcc complain

                case GDK_KEY_x: // clear filters and synchronize filebrowser with image in Editor
                    if (!App::get().isSimpleEditor() && fPanel && !fname.empty()) {
                        fPanel->fileCatalog->selectImage (fname, true);
                        return true;
                    }

                    break; // to avoid gcc complain
            }
        } else {
            // With control
            switch (event->keyval) {
                case GDK_KEY_S:
                    saveProfile();
                    setProgressStr (M ("PROGRESSBAR_PROCESSING_PROFILESAVED"));
                    return true;

                case GDK_KEY_s:
                    if (!App::get().isGimpPlugin()) {
                        saveAsPressed();
                    }

                    return true;

                case GDK_KEY_b:
                    if (!App::get().isGimpPlugin() && !App::get().isSimpleEditor()) {
                        queueImgPressed();
                    }

                    return true;

                case GDK_KEY_e:
                    if (!App::get().isGimpPlugin()) {
                        sendToExternalPressed();
                    }

                    return true;

                case GDK_KEY_z:
                    history->undo ();
                    return true;

                case GDK_KEY_Z:
                    history->redo ();
                    return true;

                case GDK_KEY_F5:
                    openThm->openDefaultViewer (3);
                    return true;

                case GDK_KEY_f:
                case GDK_KEY_F:
                    // No action is performed to avoid Gtk-CRITICAL due to Locallab treeview when treeview isn't focused
                    return true;
            }
        } //if (!ctrl)
    } //if (!alt)

    if (alt) {
        switch (event->keyval) {
            case GDK_KEY_s:
                history->addBookmarkPressed ();
                setProgressStr (M ("PROGRESSBAR_SNAPSHOT_ADDED"));
                return true;

            case GDK_KEY_f:
                iareapanel->imageArea->zoomPanel->zoomFitClicked();
                return true;
        }
    }

    if (shift) {
        switch (event->keyval) {
            case GDK_KEY_F3: // open Previous image from Editor's perspective
                if (!App::get().isSimpleEditor() && fPanel && !fname.empty()) {
                    EditorPanel::openPreviousEditorImage();
                    return true;
                }

                break; // to avoid gcc complain

            case GDK_KEY_F4: // open next image from Editor's perspective
                if (!App::get().isSimpleEditor() && fPanel && !fname.empty()) {
                    EditorPanel::openNextEditorImage();
                    return true;
                }

                break; // to avoid gcc complain
        }
    }

    if (tpc->getToolBar() && tpc->getToolBar()->handleShortcutKey (event)) {
        return true;
    }

    if (tpc->handleShortcutKey (event)) {
        return true;
    }

    if (!App::get().isSimpleEditor() && fPanel) {
        if (fPanel->handleShortcutKey (event)) {
            return true;
        }
    }

    return false;
}

void EditorPanel::procParamsChanged (Thumbnail* thm, int whoChangedIt, bool upgradeHint)
{

    if (whoChangedIt != EDITOR) {
        PartialProfile pp (true);
        pp.set (true);
        * (pp.pparams) = openThm->getProcParams();
        pp.pedited->locallab.spots.resize(pp.pparams->locallab.spots.size(), LocallabParamsEdited::LocallabSpotEdited(true));
        tpc->profileChange (&pp, rtengine::EvProfileChangeNotification, M ("PROGRESSDLG_PROFILECHANGEDINBROWSER"));
        pp.deleteInstance();
        scheduleFinalPreviewRefinement();
    }
}

namespace {
int publishImage(rtengine::IImagefloat* img, const Glib::ustring& name, const SaveFormat& sf,
                 bool overwrite, bool gimp = false)
{
    const auto policy = overwrite ? steep::ExportPolicy::Replace : steep::ExportPolicy::Create;
    const auto output = steep::writeExport(name.raw(), policy, [&](const std::string& path) {
        if (gimp) {
            return img->saveAsTIFF(path, 32, true, true) == 0;
        }
        if (sf.format == "tif") {
            return img->saveAsTIFF(path, sf.tiffBits, sf.tiffFloat, sf.tiffUncompressed, sf.bigTiff) == 0;
        }
        if (sf.format == "png") {
            return img->saveAsPNG(path, sf.pngBits) == 0;
        }
        return sf.format == "jpg" && img->saveAsJPEG(path, sf.jpegQuality, sf.jpegSubSamp) == 0;
    });
    return output.empty() ? 1 : 0;
}
}

bool EditorPanel::idle_saveImage (ProgressConnector<rtengine::IImagefloat*> *pc, Glib::ustring fname, SaveFormat sf, rtengine::procparams::ProcParams &pparams, bool overwrite)
{
    rtengine::IImagefloat* img = pc->returnValue();
    delete pc;

    if ( img ) {
        setProgressStr (M ("GENERAL_SAVE"));
        setProgress (0.9f);

        ProgressConnector<int> *ld = new ProgressConnector<int>();
        img->setSaveProgressListener (parent->getProgressListener());

        ld->startFunc([img, fname, sf, overwrite]() { return publishImage(img, fname, sf, overwrite); },
                      sigc::bind(sigc::mem_fun(*this, &EditorPanel::idle_imageSaved), ld, img, fname, sf, pparams));
    } else {
        Glib::ustring msg_ = Glib::ustring ("<b>") + escapeHtmlChars(fname) + ": Error during image processing\n</b>";
        Gtk::MessageDialog msgd (*parent, msg_, true, Gtk::MESSAGE_ERROR, Gtk::BUTTONS_OK, true);
        msgd.run ();

        saveimgas->set_sensitive (true);
        send_to_external->set_sensitive(send_to_external->getEntryCount());
        isProcessing = false;

    }

    rtengine::ImageSource* imgsrc = isrc->getImageSource ();
    imgsrc->setProgressListener (this);
    return false;
}

bool EditorPanel::idle_imageSaved (ProgressConnector<int> *pc, rtengine::IImagefloat* img, Glib::ustring fname, SaveFormat sf, rtengine::procparams::ProcParams &pparams)
{
    delete img;

    bool saved = pc->returnValue() == 0;
    if (saved) {
        openThm->imageDeveloped ();

        // save processing parameters, if needed
        if (sf.saveParams) {
            // We keep the extension to avoid overwriting the profile when we have
            // the same output filename with different extension
            const auto profile = fname + ".out" + App::PARAM_FILE_EXTENSION;
            saved = pparams.save(profile) == 0;
            if (!saved) {
                error(M("MAIN_MSG_CANNOTSAVE"), profile);
            }
        }
    } else {
        error (M ("MAIN_MSG_CANNOTSAVE"), fname);
    }

    saveimgas->set_sensitive (true);
    send_to_external->set_sensitive(send_to_external->getEntryCount());

    parent->setProgressStr ("");
    parent->setProgress (0.);

    setProgressState (false);

    delete pc;
    if (saved) {
        SoundManager::playSoundAsync(App::get().options().sndBatchQueueDone);
    }
    isProcessing = false;
    return false;
}

BatchQueueEntry* EditorPanel::createBatchQueueEntry ()
{

    rtengine::procparams::ProcParams pparams;
    ipc->getParams (&pparams);
    //rtengine::ProcessingJob* job = rtengine::ProcessingJob::create (ipc->getInitialImage(), pparams);
    rtengine::ProcessingJob* job = rtengine::ProcessingJob::create (openThm->getFileName (), openThm->getType() == FT_Raw, pparams);
    int fullW = 0, fullH = 0;
    isrc->getImageSource()->getFullSize (fullW, fullH, pparams.coarse.rotate == 90 || pparams.coarse.rotate == 270 ? TR_R90 : TR_NONE);
    int prevh = BatchQueue::calcMaxThumbnailHeight();
    int prevw = int ((size_t)fullW * (size_t)prevh / (size_t)fullH);
    return new BatchQueueEntry (job, pparams, openThm->getFileName(), prevw, prevh, openThm, App::get().options().overwriteOutputFile);
}



void EditorPanel::saveAsPressed ()
{
    if (!ipc || !openThm) {
        return;
    }

    bool fnameOK = false;
    Glib::ustring fnameOut;

    SaveAsDialog* saveAsDialog;
    auto toplevel = static_cast<Gtk::Window*> (get_toplevel ());

    auto& options = App::get().mut_options();
    if (Glib::file_test (options.lastSaveAsPath, Glib::FILE_TEST_IS_DIR)) {
        saveAsDialog = new SaveAsDialog (options.lastSaveAsPath, toplevel);
    } else {
        saveAsDialog = new SaveAsDialog (PlacesBrowser::userPicturesDir (), toplevel);
    }

    saveAsDialog->set_default_size (options.saveAsDialogWidth, options.saveAsDialogHeight);
    saveAsDialog->setInitialFileName (lastSaveAsFileName);
    saveAsDialog->setImagePath (fname);

    do {
        int result = saveAsDialog->run ();

        // The SaveAsDialog ensure that a filename has been specified
        fnameOut = saveAsDialog->getFileName ();

        options.lastSaveAsPath = saveAsDialog->getDirectory ();
        saveAsDialog->get_size (options.saveAsDialogWidth, options.saveAsDialogHeight);
        options.autoSuffix = saveAsDialog->getAutoSuffix ();
        options.saveMethodNum = saveAsDialog->getSaveMethodNum ();
        lastSaveAsFileName = Glib::path_get_basename (removeExtension (fnameOut));
        SaveFormat sf = saveAsDialog->getFormat ();
        options.saveFormat = sf;
        options.forceFormatOpts = saveAsDialog->getForceFormatOpts ();

        if (result != Gtk::RESPONSE_OK) {
            break;
        }

        if (saveAsDialog->getImmediately ()) {
            // separate filename and the path to the destination directory
            Glib::ustring dstdir = Glib::path_get_dirname (fnameOut);
            Glib::ustring dstfname = Glib::path_get_basename (removeExtension (fnameOut));
            Glib::ustring dstext = getExtension (fnameOut);

            if (saveAsDialog->getAutoSuffix()) {

                Glib::ustring fnameTemp;

                for (int tries = 0; tries < 100; tries++) {
                    if (tries == 0) {
                        fnameTemp = Glib::ustring::compose ("%1.%2", Glib::build_filename (dstdir,  dstfname), dstext);
                    } else {
                        fnameTemp = Glib::ustring::compose ("%1-%2.%3", Glib::build_filename (dstdir,  dstfname), tries, dstext);
                    }

                    if (!Glib::file_test (fnameTemp, Glib::FILE_TEST_EXISTS)) {
                        fnameOut = fnameTemp;
                        fnameOK = true;
                        break;
                    }
                }
            }

            const bool overwrite = !fnameOK && Glib::file_test(fnameOut, Glib::FILE_TEST_EXISTS);
            if (!fnameOK) {
                fnameOK = confirmOverwrite (*saveAsDialog, fnameOut);
            }

            if (fnameOK) {
                isProcessing = true;
                // save image
                rtengine::procparams::ProcParams pparams;
                ipc->getParams (&pparams);
                rtengine::ProcessingJob* job = rtengine::ProcessingJob::create (ipc->getInitialImage(), pparams);

                ProgressConnector<rtengine::IImagefloat*> *ld = new ProgressConnector<rtengine::IImagefloat*>();
                ld->startFunc (sigc::bind (sigc::ptr_fun (&rtengine::processImage), job, err, parent->getProgressListener(), false ),
                               sigc::bind (sigc::mem_fun ( *this, &EditorPanel::idle_saveImage ), ld, fnameOut, sf, pparams, overwrite));
                saveimgas->set_sensitive (false);
                send_to_external->set_sensitive(false);
            }
        } else {
            BatchQueueEntry* bqe = createBatchQueueEntry ();
            bqe->outFileName = fnameOut;
            bqe->saveFormat = saveAsDialog->getFormat ();
            bqe->overwriteFile = !saveAsDialog->getAutoSuffix();
            bqe->forceFormatOpts = saveAsDialog->getForceFormatOpts ();
            parent->addBatchQueueJob (bqe, saveAsDialog->getToHeadOfQueue ());
            fnameOK = true;
        }

        // ask parent to redraw file browser
        // ... or does it automatically when the tab is switched to it
    } while (!fnameOK);

    saveAsDialog->hide();

    delete saveAsDialog;
}

void EditorPanel::queueImgPressed ()
{
    if (!ipc || !openThm) {
        return;
    }

    saveProfile ();
    parent->addBatchQueueJob (createBatchQueueEntry ());
}

void EditorPanel::sendToExternal()
{
    if (!ipc || !openThm) {
        return;
    }

    // develop image
    rtengine::procparams::ProcParams pparams;
    ipc->getParams (&pparams);
    if (App::get().options().editor_bypass_output_profile) {
        pparams.icm.outputProfile = rtengine::procparams::ColorManagementParams::NoProfileString;
    }

    if (!cached_exported_filename.empty() && cached_exported_image == ipc->getInitialImage() && pparams == cached_exported_pparams && Glib::file_test(cached_exported_filename, Glib::FILE_TEST_IS_REGULAR)) {
        idle_sentToGimp(nullptr, nullptr, cached_exported_filename);
        return;
    }

    cached_exported_image = ipc->getInitialImage();
    cached_exported_pparams = pparams;
    cached_exported_filename.clear();
    rtengine::ProcessingJob* job = rtengine::ProcessingJob::create (ipc->getInitialImage(), pparams);
    ProgressConnector<rtengine::IImagefloat*> *ld = new ProgressConnector<rtengine::IImagefloat*>();
    ld->startFunc (sigc::bind (sigc::ptr_fun (&rtengine::processImage), job, err, parent->getProgressListener(), false ),
                   sigc::bind (sigc::mem_fun ( *this, &EditorPanel::idle_sendToGimp ), ld, openThm->getFileName() ));
    saveimgas->set_sensitive (false);
    send_to_external->set_sensitive(false);
}

void EditorPanel::sendToExternalChanged(int)
{
    int index = send_to_external->getSelected();
    auto& options = App::get().mut_options();
    if (index >= 0 && static_cast<unsigned>(index) == options.externalEditors.size()) {
        index = -1;
    }
    options.externalEditorIndex = index;
    if (externalEditorChangedSignal) {
        externalEditorChangedSignal->emit();
    }
}

void EditorPanel::sendToExternalPressed()
{
    const auto& options = App::get().options();
    if (options.externalEditorIndex == -1) {
        // "Other" external editor. Show app chooser dialog to let user pick.
        RTAppChooserDialog *dialog = getAppChooserDialog();
        dialog->show();
    } else {
        struct ExternalEditor editor = options.externalEditors.at(options.externalEditorIndex);
        external_editor_info = {
            editor.name,
            editor.command,
            editor.native_command};
        sendToExternal();
    }
}


bool EditorPanel::saveImmediately (const Glib::ustring &filename, const SaveFormat &sf)
{
    rtengine::procparams::ProcParams pparams;
    ipc->getParams (&pparams);

    rtengine::ProcessingJob *job = rtengine::ProcessingJob::create (ipc->getInitialImage(), pparams);

    // save immediately
    rtengine::IImagefloat *img = rtengine::processImage (job, err, nullptr, false);
    if (!img) {
        return false;
    }

    const int err = publishImage(img, filename, sf, true, App::get().isGimpPlugin());
    delete img;
    return !err;
}


void EditorPanel::openPreviousEditorImage()
{
    if (!App::get().isSimpleEditor() && fPanel && !fname.empty()) {
        fPanel->fileCatalog->openNextPreviousEditorImage (fname, NAV_PREVIOUS);
    }
}

void EditorPanel::openNextEditorImage()
{
    if (!App::get().isSimpleEditor() && fPanel && !fname.empty()) {
        fPanel->fileCatalog->openNextPreviousEditorImage (fname, NAV_NEXT);
    }
}

void EditorPanel::syncFileBrowser()   // synchronize filebrowser with image in Editor
{
    if (!App::get().isSimpleEditor() && fPanel && !fname.empty()) {
        fPanel->fileCatalog->selectImage (fname, false);
    }
}

ExternalEditorChangedSignal * EditorPanel::getExternalEditorChangedSignal()
{
    return externalEditorChangedSignal;
}

void EditorPanel::setExternalEditorChangedSignal(ExternalEditorChangedSignal *signal)
{
    if (externalEditorChangedSignal) {
        externalEditorChangedSignalConnection.disconnect();
    }
    externalEditorChangedSignal = signal;
    if (signal) {
        externalEditorChangedSignalConnection = signal->connect(
                sigc::mem_fun(*this, &EditorPanel::updateExternalEditorSelection));
    }
}

void EditorPanel::histogramProfile_toggled()
{
    auto& options = App::get().mut_options();
    options.rtSettings.HistogramWorking = toggleHistogramProfile->get_active();
    colorMgmtToolBar->updateHistogram();
}

bool EditorPanel::idle_sendToGimp ( ProgressConnector<rtengine::IImagefloat*> *pc, Glib::ustring fname)
{

    rtengine::IImagefloat* img = pc->returnValue();
    delete pc;

    const auto& options = App::get().options();
    if (img) {
        // get file name base
        Glib::ustring shortname = removeExtension(Glib::path_get_basename(fname));
        Glib::ustring dirname;
        switch (options.editor_out_dir) {
        case Options::EDITOR_OUT_DIR_CURRENT:
            dirname = Glib::path_get_dirname(fname);
            break;
        case Options::EDITOR_OUT_DIR_CUSTOM:
            dirname = options.editor_custom_out_dir;
            break;
        default: // Options::EDITOR_OUT_DIR_TEMP
            dirname = getTmpDirectory();
            break;
        }
        Glib::ustring fullFileName = Glib::build_filename(dirname, shortname);

        SaveFormat sf;
        sf.format = "tif";
        if (options.editor_float32) {
            sf.tiffBits = 32;
            sf.tiffFloat = true;
        } else {
            sf.tiffBits = 16;
            sf.tiffFloat = false;
        }

        sf.tiffUncompressed = true;
        sf.saveParams = true;

        Glib::ustring fileName = Glib::ustring::compose ("%1.%2", fullFileName, sf.format);

        // TODO: Just list all file with a suitable name instead of brute force...
        int tries = 1;
        while (Glib::file_test (fileName, Glib::FILE_TEST_EXISTS) && tries < 1000) {
            fileName = Glib::ustring::compose ("%1-%2.%3", fullFileName, tries, sf.format);
            tries++;
        }

        if (tries == 1000) {
            delete img;
            return false;
        }

        ProgressConnector<int> *ld = new ProgressConnector<int>();
        img->setSaveProgressListener (parent->getProgressListener());
        ld->startFunc (sigc::bind (sigc::mem_fun (img, &rtengine::IImagefloat::saveAsTIFF), fileName, sf.tiffBits, sf.tiffFloat, sf.tiffUncompressed, sf.bigTiff),
                       sigc::bind (sigc::mem_fun (*this, &EditorPanel::idle_sentToGimp), ld, img, fileName));
    } else {
        Glib::ustring msg_ = Glib::ustring ("<b> Error during image processing\n</b>");
        Gtk::MessageDialog msgd (*parent, msg_, true, Gtk::MESSAGE_ERROR, Gtk::BUTTONS_OK, true);
        msgd.run ();
        saveimgas->set_sensitive (true);
        send_to_external->set_sensitive(send_to_external->getEntryCount());
    }

    return false;
}

bool EditorPanel::idle_sentToGimp (ProgressConnector<int> *pc, rtengine::IImagefloat* img, Glib::ustring filename)
{
    if (img) {
        delete img;
        cached_exported_filename = filename;
    }
    int errore = 0;
    setProgressState(false);
    if (pc) {
        errore = pc->returnValue();
        delete pc;
    }

    if ((!img && Glib::file_test(filename, Glib::FILE_TEST_IS_REGULAR)) || (img && !errore)) {
        saveimgas->set_sensitive (true);
        send_to_external->set_sensitive(send_to_external->getEntryCount());
        parent->setProgressStr ("");
        parent->setProgress (0.);
        bool success = false;

        setUserOnlyPermission(Gio::File::create_for_path(filename), false);

        success = ExtProgStore::openInExternalEditor(filename, external_editor_info);

        if (!success) {
            Gtk::MessageDialog msgd (*parent, M ("MAIN_MSG_CANNOTSTARTEDITOR"), false, Gtk::MESSAGE_ERROR, Gtk::BUTTONS_OK, true);
            msgd.set_secondary_text (M ("MAIN_MSG_CANNOTSTARTEDITOR_SECONDARY"));
            msgd.set_title (M ("MAIN_BUTTON_SENDTOEDITOR"));
            msgd.run ();
        }
    }

    return false;
}

RTAppChooserDialog *EditorPanel::getAppChooserDialog()
{
    if (!app_chooser_dialog.get()) {
        app_chooser_dialog.reset(new RTAppChooserDialog("image/tiff"));
        app_chooser_dialog->signal_response().connect(
            sigc::mem_fun(*this, &EditorPanel::onAppChooserDialogResponse)
        );
        app_chooser_dialog->set_modal();
    }

    return app_chooser_dialog.get();
}

void EditorPanel::onAppChooserDialogResponse(int responseId)
{
    switch (responseId) {
        case Gtk::RESPONSE_OK: {
            getAppChooserDialog()->close();
            const auto app_info = getAppChooserDialog()->get_app_info();
            external_editor_info = {
                app_info->get_name(),
                app_info->get_commandline(),
                false};
            sendToExternal();
            break;
        }
        case Gtk::RESPONSE_CANCEL:
        case Gtk::RESPONSE_CLOSE:
            getAppChooserDialog()->close();
            break;
        default:
            break;
    }
}

void EditorPanel::updateExternalEditorSelection()
{
    const auto& options = App::get().options();
    int index = send_to_external->getSelected();
    if (index >= 0 && static_cast<unsigned>(index) == options.externalEditors.size()) {
        index = -1;
    }
    if (options.externalEditorIndex != index) {
        send_to_external->setSelected(
            options.externalEditorIndex >= 0 ? options.externalEditorIndex : options.externalEditors.size());
    }
}

void EditorPanel::historyBeforeLineChanged (const rtengine::procparams::ProcParams& params)
{
    if (beforeIpc) {
        ProcParams beforeParams = params;
        // Keep the submitted framing when switching snapshots. A geometry
        // edit delivered after this history event updates it independently.
        beforeGeometry_.apply(beforeParams);
        ProcParams previous;
        beforeIpc->getParams(&previous);
        if (previous == beforeParams) {
            return;
        }
        ProcParams* pparams = beforeIpc->beginUpdateParams ();
        *pparams = std::move(beforeParams);
        beforeIpc->endUpdateParams (rtengine::EvProfileChanged);  // starts the IPC processing
    }
}

void EditorPanel::beforeAfterToggled ()
{

    if (!ipc) {
        return;
    }

    // Image switches with before/after active keep the half/half split in
    // place and swap only the before pane's content. Tearing the whole
    // split down made the after image re-fit at full width and snap back
    // to half width every switch — the visible "fidget".
    const bool splitPacked = beforeBox
        && beforeBox->get_parent() == static_cast<Gtk::Widget*>(beforeAfterBox);
    const bool keepSplit = beforeAfter->get_active() && splitPacked;

    if (!keepSplit) {
        removeIfThere (beforeAfterBox,  beforeBox, false);
        beforeAfterBox->set_homogeneous (false);
    }

    if (beforeIarea) {
        // Cancel any pending async load
        if (beforeAfterCancel_) {
            beforeAfterCancel_->store(true);
            beforeAfterCancel_.reset();
        }

        // Same teardown as the main processor in close(): stop it, detach
        // everything that could call back, hand its crop back to it, and
        // let the cleanup thread wait for the pass in flight. Waiting here
        // (stopProcessing) froze the GUI for up to one pipeline stage on
        // every switch made with before/after on.
        if (beforeIpc) {
            beforeIpc->signalStop();
            detachEditorProcessorListeners(beforeIpc);

            if (beforeIarea->imageArea) {
                if (beforeIarea->imageArea->mainCropWindow) {
                    beforeIarea->imageArea->mainCropWindow->cropHandler.disconnectCrop();
                }

                beforeIarea->imageArea->setPreviewHandler(nullptr);
                beforeIarea->imageArea->setImProcCoordinator(nullptr);
            }
        }

        iareapanel->setBeforeAfterViews (nullptr, iareapanel);
        iareapanel->imageArea->iLinkedImageArea = nullptr;
        iareapanel->imageArea->isBeforeView = false;
        if (!keepSplit) {
            iareapanel->imageArea->inBeforeAfterSplit = false;
        }
        delete beforeIarea;
        beforeIarea = nullptr;

        if (beforeIpc) {
            beforeIpc->setPreviewImageListener (nullptr);
        }

        delete beforePreviewHandler;
        beforePreviewHandler = nullptr;

        if (beforeIpc) {
            rtengine::StagedImageProcessor* old = beforeIpc;
            beforeIpc = nullptr;
            EditorCleanupExecutor::instance().enqueue([old]() {
                old->stopProcessing();
                rtengine::StagedImageProcessor::destroy(old);
            });
        }

        beforeIpc = nullptr;

        // Only when the split was dissolved does the after pane's size
        // change and need a re-fit; a content-only refresh keeps geometry.
        if (!keepSplit && iareapanel && iareapanel->imageArea) {
            idle_register.add([this]() -> bool {
                if (iareapanel && iareapanel->imageArea) {
                    Gtk::Allocation alloc = iareapanel->imageArea->get_allocation();
                    iareapanel->imageArea->on_resized(alloc);
                    iareapanel->imageArea->initialImageArrived();
                    iareapanel->imageArea->queue_draw();
                }
                return false;
            });
        }
    }

    if (beforeAfter->get_active ()) {

        // Cancel any previous async load
        if (beforeAfterCancel_) beforeAfterCancel_->store(true);
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        beforeAfterCancel_ = cancel;

        beforeIarea = new ImageAreaPanel ();

        // Snug positioning applies to the after pane from the first frame —
        // waiting for the async before-load made it start centered and hop.
        iareapanel->imageArea->inBeforeAfterSplit = true;

        if (!keepSplit) {
            beforeBox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
            beforeAfterBox->pack_start (*beforeBox);
            beforeAfterBox->reorder_child (*beforeBox, 0);
            beforeAfterBox->set_homogeneous (true);
        }

        beforeBox->pack_start (*beforeIarea);

        // Show UI immediately — before panel appears as empty frame
        // while the image loads asynchronously in the background.
        beforeAfterBox->show_all ();

        // Load the before image on a background thread to avoid
        // blocking the GUI during RAW file decoding.
        const auto loadFname = isrc->getImageSource()->getFileName();
        const bool loadIsRaw = openThm->getType() == FT_Raw;
        const unsigned int loadSession = openSession_;

        EDITOR_OPEN_LOG("[editorOpen] before-pane load queued file=%s\n", loadFname.c_str());

        std::thread([this, loadFname, loadIsRaw, loadSession, cancel]() {
            int errorCode = 0;
            auto* beforeImg = FilePanel::loadAuxiliaryInitialImage(loadFname, loadIsRaw, &errorCode, cancel);

            if (!beforeImg || errorCode || cancel->load()) {
                // Reference counted, like every InitialImage.
                if (beforeImg) beforeImg->decreaseRef();
                return;
            }

            auto attachPolls = std::make_shared<int>(0);

            Glib::signal_timeout().connect(
                [this, beforeImg, loadFname, loadSession, cancel, attachPolls]() -> bool {
                if (cancel->load()
                    || loadSession != openSession_
                    || fname != loadFname
                    || !beforeIarea) {
                    beforeImg->decreaseRef();
                    return false;
                }

                // The decode was allowed to overlap the edited image's first
                // pass because it is one cheap thread; standing up a second
                // ImProcCoordinator is not, so that waits for the frame the
                // user is actually looking at.
                if (!firstEnginePreviewReady_ && ++*attachPolls < kBeforePaneAttachMaxPolls) {
                    return true;
                }

                beforePreviewHandler = new PreviewHandler (
                    [loadFname]() {
                        EDITOR_OPEN_LOG("[editorOpen] before-pane first frame file=%s\n", loadFname.c_str());
                    });

                beforeIpc = rtengine::StagedImageProcessor::create (beforeImg);
                beforeIpc->setBackgroundPriority (true);
                beforeIpc->setPreviewScale (10);
                beforeIpc->setPreviewImageListener (beforePreviewHandler);
                Glib::ustring monitorProfile;
                rtengine::RenderingIntent intent;
                if (ipc) {
                    ipc->getMonitorProfile(monitorProfile, intent);
                    beforeIpc->setMonitorProfile(monitorProfile, intent);
                }

                // Apply the "before" params BEFORE connecting to the image area,
                // so the IPC starts processing with the correct params from the start.
                {
                    rtengine::procparams::ProcParams beforeParams;
                    if (!history->getBeforeLineParams(beforeParams)) {
                        beforeParams = ProcParams();
                    }
                    if (ipc) {
                        ProcParams currentParams;
                        ipc->getParams(&currentParams);
                        beforeGeometry_.update(currentParams);
                    } else {
                        beforeGeometry_.update(beforeParams);
                    }
                    beforeGeometry_.apply(beforeParams);
                    ProcParams* pp = beforeIpc->beginUpdateParams();
                    *pp = std::move(beforeParams);
                    beforeIpc->endUpdateParams(rtengine::EvProfileChanged);
                }

                beforeIarea->imageArea->setPreviewHandler (beforePreviewHandler);
                beforeIarea->imageArea->setImProcCoordinator (beforeIpc);

                // Paint the coarse whole-image frame as soon as the before
                // pipeline produces one. Without this the pane draws only
                // through its crop window, so it stays blank for the extra
                // ~200ms that the detail crop takes -- the after side has had
                // its thumbnail up since the switch began. initialImageArrived()
                // clears the flag when the crop finally lands.
                beforeIarea->imageArea->setQuickPreviewFit (true);

                beforeIarea->imageArea->setPreviewModePanel (iareapanel->imageArea->previewModePanel);
                beforeIarea->imageArea->setIndicateClippedPanel (iareapanel->imageArea->indClippedPanel);
                iareapanel->imageArea->iLinkedImageArea = beforeIarea->imageArea;
                beforeIarea->imageArea->iLinkedImageArea = iareapanel->imageArea;
                beforeIarea->imageArea->setBeforeLockHandlers (
                    [this]() { return isBeforeLocked(); },
                    [this](bool locked) { setBeforeLocked(locked); });
                beforeIarea->imageArea->isBeforeView = true;
                iareapanel->imageArea->isBeforeView = false;
                beforeIarea->imageArea->inBeforeAfterSplit = true;
                iareapanel->imageArea->inBeforeAfterSplit = true;

                iareapanel->setBeforeAfterViews (beforeIarea, iareapanel);
                beforeIarea->setBeforeAfterViews (beforeIarea, iareapanel);

                // Trigger mainCropWindow creation now that IPC is set
                if (!beforeIarea->imageArea->mainCropWindow &&
                        beforeIarea->imageArea->get_width() > 1) {
                    Gtk::Allocation alloc = beforeIarea->imageArea->get_allocation();
                    beforeIarea->imageArea->on_resized(alloc);
                }

                // A fresh CropWindow starts at the minimum zoom (1%), so the
                // pane's first crop used to render at ~8x the wrong scale and
                // was thrown away the moment initialImageArrived() synced the
                // zoom from the after side -- two renders where one will do.
                // setZoom() suppresses the sync back, so this does not drag the
                // after pane with it (which is why no refit happens here).
                {
                    const double afterZoom = iareapanel->imageArea->getZoom();
                    if (afterZoom > 0.0) {
                        beforeIarea->imageArea->setZoom(afterZoom);
                    }
                    EDITOR_OPEN_LOG("[editorOpen] before-pane crop zoom set=%.4f after=%.4f\n",
                        beforeIarea->imageArea->getZoom(), afterZoom);
                }

                // Clip the before pane to the crop exactly like the after
                // pane. No refit: the pane's zoom is synced from the after
                // side, and forcing a fit here would drag that side with it.
                beforeIarea->imageArea->setCropPreviewSolid (
                    iareapanel->imageArea->isCropPreviewSolid(), false);

                EDITOR_OPEN_LOG("[editorOpen] before-pane attached file=%s\n", loadFname.c_str());
                return false;
            },
            kBeforePaneAttachPollMs);
        }).detach();
    }
}

bool EditorPanel::isBeforeLocked () const
{
    return history && history->blistenerLock;
}

void EditorPanel::setBeforeLocked (bool locked)
{
    if (!history || history->blistenerLock == locked) {
        return;
    }

    history->clearBeforePin();
    history->blistenerLock = locked;

    // Refresh the before view to reflect the new mode
    rtengine::procparams::ProcParams params;
    if (history->getBeforeLineParams(params)) {
        historyBeforeLineChanged(params);
    }
}

void EditorPanel::histogramChanged(
    const LUTu& histRed,
    const LUTu& histGreen,
    const LUTu& histBlue,
    const LUTu& histLuma,
    const LUTu& histToneCurve,
    const LUTu& histLCurve,
    const LUTu& histCCurve,
    const LUTu& histLCAM,
    const LUTu& histCCAM,
    const LUTu& histRedRaw,
    const LUTu& histGreenRaw,
    const LUTu& histBlueRaw,
    const LUTu& histChroma,
    const LUTu& histLRETI,
    int vectorscopeScale,
    const array2D<int>& vectorscopeHC,
    const array2D<int>& vectorscopeHS,
    int waveformScale,
    const array2D<int>& waveformRed,
    const array2D<int>& waveformGreen,
    const array2D<int>& waveformBlue,
    const array2D<int>& waveformLuma
)
{
    if (histogramAttached_) {
        // Serialize the snapshot handoff with detachment. This copies scope
        // data and posts an idle, without waiting for a GTK paint.
        std::lock_guard<std::mutex> lock(histogramDeliveryMutex_);
        if (histogramAttached_) {
            histogramPanel->histogramChanged(histRed, histGreen, histBlue, histLuma, histChroma, histRedRaw, histGreenRaw, histBlueRaw, vectorscopeScale, vectorscopeHC, vectorscopeHS, waveformScale, waveformRed, waveformGreen, waveformBlue, waveformLuma);
        }
    }

    tpc->updateCurveBackgroundHistogram(histToneCurve, histLCurve, histCCurve, histLCAM, histCCAM, histRed, histGreen, histBlue, histLuma, histLRETI);
}

void EditorPanel::setObservable(rtengine::HistogramObservable* observable)
{
    histogram_observable = observable;
}

bool EditorPanel::updateHistogram(void) const
{
    const auto scope = histogram_scope_type.load();
    return scope == ScopeType::HISTOGRAM || scope == ScopeType::NONE;
}

// Curve backgrounds only need LRGB. Other scopes can be skipped entirely
// without a panel. Processing threads read the published state, never a
// GTK widget pointer that can disappear during a position change.
bool EditorPanel::updateHistogramRaw(void) const
{
    const auto scope = histogram_scope_type.load();
    return histogramAttached_ && (scope == ScopeType::HISTOGRAM_RAW || scope == ScopeType::NONE);
}

bool EditorPanel::updateVectorscopeHC(void) const
{
    const auto scope = histogram_scope_type.load();
    return histogramAttached_ && (scope == ScopeType::VECTORSCOPE_HC || scope == ScopeType::NONE);
}

bool EditorPanel::updateVectorscopeHS(void) const
{
    const auto scope = histogram_scope_type.load();
    return histogramAttached_ && (scope == ScopeType::VECTORSCOPE_HS || scope == ScopeType::NONE);
}

bool EditorPanel::updateWaveform(void) const
{
    const auto scope = histogram_scope_type.load();
    return histogramAttached_ && (scope == ScopeType::WAVEFORM || scope == ScopeType::PARADE || scope == ScopeType::NONE);
}

void EditorPanel::scopeTypeChanged(ScopeType new_type)
{
    histogram_scope_type = new_type;
    histogramAttached_ = histogramPanel != nullptr;

    if (!histogram_observable) {
        return;
    }

    // Make sure the new scope is updated since we only actively update the
    // current scope.
    switch (new_type) {
        case ScopeType::HISTOGRAM:
            histogram_observable->requestUpdateHistogram();
            break;
        case ScopeType::HISTOGRAM_RAW:
            histogram_observable->requestUpdateHistogramRaw();
            break;
        case ScopeType::VECTORSCOPE_HC:
            histogram_observable->requestUpdateVectorscopeHC();
            break;
        case ScopeType::VECTORSCOPE_HS:
            histogram_observable->requestUpdateVectorscopeHS();
            break;
        case ScopeType::PARADE:
        case ScopeType::WAVEFORM:
            histogram_observable->requestUpdateWaveform();
            break;
        case ScopeType::NONE:
            break;
    }
}

bool EditorPanel::CheckSidePanelsVisibility()
{
    if (tbTopPanel_1) {
        return tbTopPanel_1->get_active() || tbRightPanel_1->get_active() || hidehp->get_active();
    }

    return tbRightPanel_1->get_active() || hidehp->get_active();
}

void EditorPanel::toggleSidePanels()
{
    // Maximize preview panel:
    // toggle top AND right AND history panels

    bool bAllSidePanelsVisible;
    bAllSidePanelsVisible = CheckSidePanelsVisibility();

    if (tbTopPanel_1) {
        tbTopPanel_1->set_active (!bAllSidePanelsVisible);
    }

    tbRightPanel_1->set_active (!bAllSidePanelsVisible);
    hidehp->set_active (!bAllSidePanelsVisible);

    if (!bAllSidePanelsVisible) {
        tbShowHideSidePanels->set_image (*iShowHideSidePanels);
    } else {
        tbShowHideSidePanels->set_image (*iShowHideSidePanels_exit);
    }
}

void EditorPanel::toggleSidePanelsZoomFit()
{
    toggleSidePanels();

    // fit image preview
    // !!! TODO this does not want to work... seems to have an effect on a subsequent key press
    // iarea->imageArea->zoomPanel->zoomFitClicked();
}

void EditorPanel::tbShowHideSidePanels_managestate()
{
    bool bAllSidePanelsVisible;
    bAllSidePanelsVisible = CheckSidePanelsVisibility();
    ShowHideSidePanelsconn.block (true);

    tbShowHideSidePanels->set_active (!bAllSidePanelsVisible);

    ShowHideSidePanelsconn.block (false);
}

PreviewModePanel* EditorPanel::getPreviewModePanel()
{
    return iareapanel ? iareapanel->imageArea->previewModePanel : nullptr;
}

IndicateClippedPanel* EditorPanel::getIndicateClippedPanel()
{
    return iareapanel ? iareapanel->imageArea->indClippedPanel : nullptr;
}

// Color management accessors delegating to ColorManagementToolbar
int EditorPanel::getRenderingIntent () const { return colorMgmtToolBar ? colorMgmtToolBar->getIntent () : 0; }
void EditorPanel::setRenderingIntent (int i) { if (colorMgmtToolBar) colorMgmtToolBar->setIntent (i); }
bool EditorPanel::getSoftProofing () const { return colorMgmtToolBar ? colorMgmtToolBar->getSoftProof () : false; }
void EditorPanel::setSoftProofing (bool a) { if (colorMgmtToolBar) colorMgmtToolBar->setSoftProof (a); }
bool EditorPanel::getGamutCheck () const { return colorMgmtToolBar ? colorMgmtToolBar->getGamutCheck () : false; }
void EditorPanel::setGamutCheck (bool a) { if (colorMgmtToolBar) colorMgmtToolBar->setGamutCheck (a); }
int EditorPanel::getMonitorProfileIndex () const { return colorMgmtToolBar ? colorMgmtToolBar->getProfileIndex () : 0; }
void EditorPanel::setMonitorProfileIndex (int i) { if (colorMgmtToolBar) colorMgmtToolBar->setProfileIndex (i); }
int EditorPanel::getMonitorProfileCount () const { return colorMgmtToolBar ? colorMgmtToolBar->getProfileCount () : 0; }
Glib::ustring EditorPanel::getMonitorProfileName (int i) const { return colorMgmtToolBar ? colorMgmtToolBar->getProfileName (i) : ""; }

void EditorPanel::updateExternalEditorWidget(int selectedIndex, const std::vector<ExternalEditor> &editors)
{
    // Remove the editors.
    while (send_to_external->getEntryCount()) {
        send_to_external->removeEntry(send_to_external->getEntryCount() - 1);
    }

    // Create new radio button group because they cannot be reused: https://developer-old.gnome.org/gtkmm/3.16/classGtk_1_1RadioButtonGroup.html#details.
    send_to_external_radio_group = Gtk::RadioButtonGroup();

    // Add the editors.
    for (unsigned i = 0; i < editors.size(); i++) {
        const auto & name = editors[i].name.empty() ? Glib::ustring(" ") : editors[i].name;
        if (!editors[i].icon_serialized.empty()) {
            Glib::RefPtr<Gio::Icon> gioIcon;
            GError *e = nullptr;
            GVariant *icon_variant = g_variant_parse(
                nullptr, editors[i].icon_serialized.c_str(), nullptr, nullptr, &e);

            if (e) {
                std::cerr
                    << "Error loading external editor icon from \""
                    << editors[i].icon_serialized << "\": " << e->message
                    << std::endl;
                gioIcon = Glib::RefPtr<Gio::Icon>();
            } else {
                gioIcon = Gio::Icon::deserialize(Glib::VariantBase(icon_variant));
            }

            send_to_external->insertEntry(i, gioIcon, name, &send_to_external_radio_group);
        } else {
            send_to_external->insertEntry(i, "palette-brush", name, &send_to_external_radio_group);
        }
    }

#ifndef __APPLE__
    send_to_external->addEntry("palette-brush", M("GENERAL_OTHER"), &send_to_external_radio_group);
#endif
    send_to_external->set_sensitive(send_to_external->getEntryCount());
    send_to_external->setSelected(selectedIndex);
    send_to_external->show();
}

void EditorPanel::updateProfiles (const Glib::ustring &printerProfile, rtengine::RenderingIntent printerIntent, bool printerBPC)
{
}

void EditorPanel::updateTPVScrollbar (bool hide)
{
    tpc->updateTPVScrollbar (hide);
}

void EditorPanel::updateHistogramPosition (int oldPosition, int newPosition)
{
    const auto& options = App::get().options();

    switch (newPosition) {
        case 0:

            // No histogram
            if (oldPosition) {
                // Finish any snapshot in flight and prevent later deliveries.
                // Do not hold the lock across GTK removal or destruction.
                {
                    std::lock_guard<std::mutex> lock(histogramDeliveryMutex_);
                    histogramAttached_ = false;
                }
                if (oldPosition == 2) {
                    removeIfThere(histogramRow_, histogramPanel, false);
                }
                delete histogramPanel;
                histogramPanel = nullptr;
            }

            // else no need to create it
            break;

        case 1:

            // Histogram on the left pane — remove placeholder if present
            if (auto* child1 = leftbox->get_child1()) {
                if (child1 != histogramPanel) {
                    leftbox->remove(*child1);
                }
            }
            if (oldPosition == 0) {
                // There was no Histogram before, so we create it
                histogramPanel = Gtk::manage (new HistogramPanel ());
                leftbox->pack1(*histogramPanel, false, false);
            } else if (oldPosition == 2) {
                // The histogram was on the right side, so we move it to the left
                histogramPanel->reference();
                removeIfThere (histogramRow_, histogramPanel, false);
                leftbox->pack1(*histogramPanel, false, false);
                histogramPanel->unreference();
            }

            leftbox->set_position(options.histogramHeight);
            histogramPanel->setControlsContainer(nullptr);
            histogramPanel->setMinimumPlotHeight(-1);
            histogramPanel->reorder (Gtk::POS_LEFT);
            break;

        case 2:
        default:

            // Histogram on the right pane (inside histogramRow_, beside filmstrip button)
            if (oldPosition == 0) {
                // There was no Histogram before, so we create it
                histogramPanel = Gtk::manage (new HistogramPanel ());
                histogramRow_->pack_start (*histogramPanel);
            } else if (oldPosition == 1) {
                // The histogram was on the left side, so we move it to the right
                histogramPanel->reference();
                removeIfThere (leftbox, histogramPanel, false);
                histogramRow_->pack_start (*histogramPanel);
                histogramPanel->unreference();
            }

            histogramPanel->setControlsContainer(histogramControlsRow_);
            histogramPanel->setMinimumPlotHeight(RTScalable::scalePixelSize(156));
            histogramPanel->reorder (Gtk::POS_RIGHT);
            break;
    }

    if (histogramPanel) {
        histogramPanel->setPanelListener(this);
    }

    iareapanel->imageArea->setPointerMotionHListener (histogramPanel);

}

void EditorPanel::updateToolPanelToolLocations(
    const std::vector<Glib::ustring> &favorites, bool cloneFavoriteTools)
{
    if (tpc) {
        tpc->updateToolLocations(favorites, cloneFavoriteTools);
    }
}

void EditorPanel::defaultMonitorProfileChanged (const Glib::ustring &profile_name, bool auto_monitor_profile)
{
    colorMgmtToolBar->defaultMonitorProfileChanged (profile_name, auto_monitor_profile);
}
