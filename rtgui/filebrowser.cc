/*
 *  This file is part of RawTherapee.
 *
 *  Copyright (c) 2004-2010 Gabor Horvath <hgabor@rawtherapee.com>
 *  Copyright (c) 2011 Oliver Duis <www.oliverduis.de>
 *  Copyright (c) 2011 Michael Ezra <www.michaelezra.com>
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
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <glibmm/ustring.h>
#include <giomm/appinfo.h>

#ifdef _WIN32
#include "rtengine/leanwindows.h"
#include <gdk/gdkwin32.h>
#endif

#include "filebrowser.h"
#include "shortcutdigit.h"
#include "browserwork.h"
#include "browserbulk.h"
#include "phototagwidgets.h"

#include "autoedit.h"
#include "autolookpreview.h"
#include "backgroundtasks.h"
#include "steepperflog.h"
#include "batchqueue.h"
#include "clipboard.h"
#include "dirbrowser.h"
#include "editorpanel.h"
#include "filepanel.h"
#include "inspector.h"
#include "multilangmgr.h"
#include "options.h"
#include "paramsedited.h"
#include "previewloader.h"
#include "profilestorecombobox.h"
#include "procparamchangers.h"
#include "rtimage.h"
#include "rtscalable.h"
#include "threadutils.h"
#include "thumbnail.h"
#include "thumbimageupdater.h"

#include "rtengine/dfmanager.h"
#include "rtengine/ffmanager.h"
#include "rtengine/iimage.h"
#include "rtengine/imagesource.h"
#include "rtengine/rawpipeline.h"
#include "rtengine/perspectivecorrection.h"
#include "rtengine/procparams.h"

#ifdef _OPENMP
#include <omp.h>
#endif

#ifdef _WIN32
#include "rtengine/leanwindows.h"
#include <shellapi.h>
#endif

namespace
{

using QuickWarmClock = std::chrono::steady_clock;

std::atomic<unsigned> quickPreviewCacheWarmGeneration{0};

using AutoEditMode = SteepAutoEditMode;


void prepareAutoLevelImageSource(
    rtengine::ImageSource* source,
    const rtengine::procparams::ProcParams& params)
{
    if (!source || !source->isRAW()) {
        return;
    }

    auto raw = params.raw;
    raw.bayersensor.method = rtengine::procparams::RAWParams::BayerSensor::getMethodString(
        rtengine::procparams::RAWParams::BayerSensor::Method::FAST);
    raw.xtranssensor.method = rtengine::procparams::RAWParams::XTransSensor::getMethodString(
        rtengine::procparams::RAWParams::XTransSensor::Method::FAST);
    // Line detection runs on a ~900 px copy: single-pixel defects are below
    // its resolution. The full-sensor stuck-pixel scan cost time per file
    // and fed the per-camera defect memory as a side effect of levelling.
    raw.stuckPixelFix = false;
    raw.hotPixelFilter = false;
    raw.deadPixelFilter = false;

    source->setCurrentFrame(raw.bayersensor.imageNum);
    rtengine::RawPipeline::preprocess(*source, raw, params.lensProf, params.coarse, false);
    double contrastThreshold = 0.0;
    source->demosaic(raw, false, contrastThreshold);
}

struct AutoEditBatchState {
    SteepAutoLook look = steepAutoLook();
    std::vector<Thumbnail*> thumbnails;
    AutoEditMode mode = AutoEditMode::Neutral;
    std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
    std::atomic<bool> analysisFinished{false};
    size_t applied = 0;
    bool finalized = false;

    ~AutoEditBatchState()
    {
        for (auto* thumbnail : thumbnails) {
            thumbnail->decreaseRef();
        }
    }
};

struct AutoLevelBatchItem {
    Thumbnail* thumbnail = nullptr;
    Glib::ustring filename;
    bool isRaw = false;
    rtengine::procparams::ProcParams params;
};

struct AutoLevelBatchState {
    std::vector<AutoLevelBatchItem> items;
    std::vector<std::pair<Thumbnail*, rtengine::procparams::ProcParams>> readyResults;
    std::mutex resultsMutex;
    std::shared_ptr<std::atomic<bool>> cancel;
    std::atomic<bool> analysisFinished{false};
    std::atomic<size_t> analyzed{0};
    std::atomic<size_t> applied{0};
    std::atomic<size_t> alreadyLevel{0};
    std::atomic<size_t> loadFailures{0};
    std::atomic<size_t> detectionFailures{0};
    std::atomic<double> lastAppliedAngle{0.0};
    size_t prepareIndex = 0;

    ~AutoLevelBatchState()
    {
        for (auto& item : items) {
            item.thumbnail->decreaseRef();
        }
    }
};

long long quickWarmDurationMs(
    const QuickWarmClock::time_point& start,
    const QuickWarmClock::time_point& end)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
}

void lowerQuickPreviewWarmThreadPriority()
{
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
}

// For work on a shared, persistent thread: the lowered priority must not
// outlive the job that asked for it.
struct ScopedLowThreadPriority {
    ScopedLowThreadPriority()
    {
        lowerQuickPreviewWarmThreadPriority();
    }
    ~ScopedLowThreadPriority()
    {
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
#endif
    }
};

struct QuickPreviewCacheWarmItem {
    Thumbnail* thumbnail;
};

class QuickPreviewCacheWarmTask final
{
public:
    QuickPreviewCacheWarmTask(
        std::vector<QuickPreviewCacheWarmItem>&& items,
        unsigned generation,
        int height)
        : items_(std::move(items)),
          generation_(generation),
          height_(height)
    {
    }

    ~QuickPreviewCacheWarmTask()
    {
        for (auto& item : items_) {
            item.thumbnail->decreaseRef();
        }
    }

    void run()
    {
        const auto start = QuickWarmClock::now();
        size_t loaded = 0;
        size_t missed = 0;
        size_t remaining = 0;

        for (size_t i = 0; i < items_.size(); ++i) {
            if (quickPreviewCacheWarmGeneration.load(std::memory_order_acquire) != generation_) {
                remaining = items_.size() - i;
                break;
            }

            double scale = 1.0;
            auto pixbuf = items_[i].thumbnail->tryLoadCachedPreviewPixbuf(height_, scale);
            if (pixbuf) {
                ++loaded;
            } else {
                ++missed;
            }
        }

        fileBrowserPerfLog(
            "[quickWarm] %s duration=%lldms loaded=%zu missed=%zu remaining=%zu total=%zu\n",
            remaining > 0 ? "canceled" : "done",
            quickWarmDurationMs(start, QuickWarmClock::now()),
            loaded,
            missed,
            remaining,
            items_.size());
    }

private:
    std::vector<QuickPreviewCacheWarmItem> items_;
    unsigned generation_;
    int height_;
};

class QuickPreviewCacheWarmExecutor final
{
public:
    void enqueue(std::unique_ptr<QuickPreviewCacheWarmTask> task)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // A navigation burst only needs the newest neighborhood. Replacing
            // pending work also releases its thumbnail references immediately.
            pending_ = std::move(task);
            if (!workerStarted_) {
                workerStarted_ = true;
                std::thread([this]() { run(); }).detach();
            }
        }
        cv_.notify_one();
    }

    void cancelPending()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_.reset();
    }

private:
    void run()
    {
        lowerQuickPreviewWarmThreadPriority();
#ifdef _OPENMP
        // Cached-preview warming is latency-insensitive and persistent. A
        // single OpenMP lane avoids retaining a fresh team per navigation.
        omp_set_num_threads(1);
#endif
        for (;;) {
            std::unique_ptr<QuickPreviewCacheWarmTask> task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() { return pending_ != nullptr; });
                task = std::move(pending_);
            }
            task->run();
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::unique_ptr<QuickPreviewCacheWarmTask> pending_;
    bool workerStarted_ = false;
};

QuickPreviewCacheWarmExecutor& quickPreviewCacheWarmExecutor()
{
    static auto* executor = new QuickPreviewCacheWarmExecutor();
    return *executor;
}

void scheduleCachedQuickPreviewWarm(std::vector<QuickPreviewCacheWarmItem>&& items, int previewHeight)
{
    if (items.empty()) {
        return;
    }

    const unsigned generation = quickPreviewCacheWarmGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
    const int height = std::max(1, previewHeight);
    quickPreviewCacheWarmExecutor().enqueue(
        std::make_unique<QuickPreviewCacheWarmTask>(std::move(items), generation, height));
}

void cancelCachedQuickPreviewWarmJobs()
{
    quickPreviewCacheWarmGeneration.fetch_add(1, std::memory_order_acq_rel);
    quickPreviewCacheWarmExecutor().cancelPending();
}

std::string foldedBrowserPathKey(const Glib::ustring& path)
{
    std::string key = path.casefold().raw();
    std::replace(key.begin(), key.end(), '\\', '/');

    return key;
}

std::string browserPathKey(const Glib::ustring& path)
{
    if (Glib::path_is_absolute(path)) {
        return foldedBrowserPathKey(path);
    }

    const std::string rawPath = path.raw();
    Glib::ustring normalized = path;

    try {
        Glib::RefPtr<Gio::File> file;

        if (rawPath.rfind("file:", 0) == 0) {
            file = Gio::File::create_for_uri(path);
        } else {
            file = Gio::File::create_for_path(path);
        }

        const Glib::ustring nativePath = file->get_path();
        if (!nativePath.empty()) {
            normalized = nativePath;
        } else {
            const Glib::ustring parseName = file->get_parse_name();
            if (!parseName.empty()) {
                normalized = parseName;
            }
        }
    } catch (const Glib::Exception&) {
    }

    return foldedBrowserPathKey(normalized);
}

Glib::ustring getLowercaseExtension (const Glib::ustring& filename)
{
    const Glib::ustring basename = Glib::path_get_basename(filename.lowercase());

    const Glib::ustring::size_type pos = basename.find_last_of ('.');
    if (pos >= basename.length () - 1) {
        return {};
    }

    return basename.substr(pos + 1);
}

bool isRawOriginalExtension(const Glib::ustring& extension)
{
    static const std::set<Glib::ustring> rawExtensions = {
        "3fr", "arw", "arq", "cr2", "cr3", "crf", "crw", "dcr", "dng",
        "fff", "iiq", "kdc", "mef", "mos", "mrw", "nef", "nrw", "orf",
        "ori", "pef", "raf", "raw", "rw2", "rwl", "rwz", "sr2", "srf",
        "srw", "x3f"
    };

    return rawExtensions.find(extension) != rawExtensions.end();
}

bool isLikely8BitJpegExtension(const Glib::ustring& extension)
{
    return extension == "jpg" || extension == "jpeg" || extension == "jpe";
}

size_t nonRawBytesPerPixel(rtengine::IIOSampleFormat sampleFormat)
{
    if (sampleFormat & rtengine::IIOSF_UNSIGNED_CHAR) {
        return 4;
    }
    if (sampleFormat & rtengine::IIOSF_UNSIGNED_SHORT) {
        return 8;
    }

    return 16;
}

size_t estimateInitialImageBytes(
    int width,
    int height,
    bool isRaw,
    rtengine::eSensorType sensorType,
    rtengine::IIOSampleFormat sampleFormat,
    unsigned int frameCount)
{
    if (width <= 0 || height <= 0) {
        return 0;
    }

    const size_t bytesPerPixel = isRaw
        ? ((sensorType == rtengine::ST_BAYER || sensorType == rtengine::ST_FUJI_XTRANS) ? 6 : 12)
        : nonRawBytesPerPixel(sampleFormat);

    const size_t frames = isRaw ? std::max(1u, frameCount) : 1u;
    return static_cast<size_t>(width) * static_cast<size_t>(height) * bytesPerPixel * frames;
}

int getExtensionRank(const Glib::ustring& extension)
{
    const auto& originalExtensions = App::get().options().parsedExtensions;

    for (size_t i = 0; i < originalExtensions.size(); ++i) {
        if (originalExtensions[i] == extension) {
            return static_cast<int>(i);
        }
    }

    return std::numeric_limits<int>::max() / 4;
}

int getOriginalPriority(const ThumbBrowserEntryBase* entry)
{
    const Glib::ustring extension = getLowercaseExtension(entry->filename);

    if (extension.empty()) {
        return std::numeric_limits<int>::max() / 2;
    }

    // Prefer true RAW files over companion rendered files with the same stem.
    // In particular, RAF must win over an in-camera JPEG sibling even if the
    // user's extension list happens to place jpg before raf.
    const int family = isRawOriginalExtension(extension) ? 0 : 1;

    return family * 10000 + getExtensionRank(extension);
}

std::string originalFamilyKey(const Glib::ustring& filename)
{
    const auto basename = Glib::path_get_basename(filename.lowercase());

    const auto pos = basename.find_last_of('.');
    if (pos >= basename.length() - 1) {
        return browserPathKey(filename);
    }

    const auto withoutExtension = basename.substr(0, pos);
    const auto dirname = Glib::path_get_dirname(filename);

    return browserPathKey(Glib::build_filename(dirname, withoutExtension));
}

ThumbBrowserEntryBase* selectOriginalEntry (ThumbBrowserEntryBase* original, ThumbBrowserEntryBase* candidate)
{
    if (original == nullptr) {
        return candidate;
    }

    if (getOriginalPriority(candidate) < getOriginalPriority(original)) {
        return candidate;
    }

    return original;
}

std::string browserPathKeyForEntry(const ThumbBrowserEntryBase* entry)
{
    const auto* fileEntry = static_cast<const FileBrowserEntry*>(entry);
    const std::string& entryKey = fileEntry->getBrowserPathKey();

    return entryKey.empty() ? browserPathKey(entry->filename) : entryKey;
}

bool browserPathKeyMatchesEntry(const ThumbBrowserEntryBase* entry, const std::string& key)
{
    const auto* fileEntry = static_cast<const FileBrowserEntry*>(entry);
    const std::string& entryKey = fileEntry->getBrowserPathKey();

    return entryKey.empty() ? browserPathKey(entry->filename) == key : entryKey == key;
}

const std::string& originalFamilyKeyForEntry(FileBrowserEntry* entry)
{
    const std::string& cachedKey = entry->getBrowserOriginalFamilyKey();
    if (!cachedKey.empty()) {
        return cachedKey;
    }

    entry->setBrowserOriginalFamilyKey(originalFamilyKey(entry->filename));
    return entry->getBrowserOriginalFamilyKey();
}

}

// The menu hover and the click run on separate workers. Share only this
// popup's latest recipe. A click which wins the race can compute it itself,
// so it never waits for a cancelled job to start. No GTK thread waits here.
struct FileBrowser::HoverRecipe {
    using Params = rtengine::procparams::ProcParams;

    const Glib::ustring filename;
    const std::string md5;
    const AutoEditMode mode;
    const SteepAutoLook look;
    // Only the single hover worker accesses the contents. A click can
    // consume this row's finished recipe via call_once, but never touches
    // the tone cache being populated for a different row.
    struct ToneCache {
        std::shared_ptr<const Params> source;
        std::unique_ptr<SteepAutoPreview> preview;
    };
    const std::shared_ptr<ToneCache> tone;
    std::once_flag once;
    std::shared_ptr<const Params> source;
    std::unique_ptr<Params> result;
    AutoGradeFeatures features;

    HoverRecipe(Thumbnail& photo, AutoEditMode mode, SteepAutoLook look,
                const std::shared_ptr<HoverRecipe>& previous)
        : filename(photo.getFileName()), md5(photo.getMD5()), mode(mode), look(look),
          tone(previous && !md5.empty() && md5 == previous->md5 && filename == previous->filename
               ? previous->tone : std::make_shared<ToneCache>()) {}

    bool matches(Thumbnail& photo, AutoEditMode requested, const SteepAutoLook& settings) const
    {
        return requested == mode && settings == look && filename == photo.getFileName()
            && !md5.empty() && md5 == photo.getMD5();
    }

    AutoGradeFeatures resolve(Thumbnail& photo, const Params& input, Params& output, bool hovering = false)
    {
        bool computedHere = false;
        std::call_once(once, [&]() {
            source = std::make_shared<const Params>(input);
            result = std::make_unique<Params>();
            SteepAutoPreview* preview = nullptr;
            if (hovering && matches(photo, mode, look)) {
                // sameTone() inside Auto Edit validates the tone controls.
                // Per-look grading, print verification and framing still run.
                if (!tone->source || *tone->source != input) {
                    tone->preview = std::make_unique<SteepAutoPreview>();
                    tone->source = source;
                }
                preview = tone->preview.get();
            }
            features = buildSteepAutoEditParamsFeatures(photo, mode, input, *result, look, preview);
            computedHere = true;
        });
        // Keep framing, existing grain and all other source-dependent
        // choices correct if the photo changed while the popup was open.
        if (!computedHere && (!features.valid || *source != input)) {
            return buildSteepAutoEditParamsFeatures(photo, mode, input, output, look);
        }
        output = *result;
        return features;
    }
};

FileBrowser::FileBrowser () :
    editExternal(nullptr),
    menuRank(nullptr),
    menuLabel(nullptr),
    menuFileOperations(nullptr),
    menuExtProg(nullptr),
    miOpenDefaultViewer(nullptr),
    selectDF(nullptr),
    thisIsDF(nullptr),
    autoDF(nullptr),
    selectFF(nullptr),
    thisIsFF(nullptr),
    autoFF(nullptr),
    clearFromCache(nullptr),
    clearFromCacheFull(nullptr),
    colorLabel_actionData(nullptr),
    bppcl(nullptr),
    tbl(nullptr),
    filterPassThrough_(true),
    numFiltered(0),
    exportPanel(nullptr),
    autoEditHoverPool_(new Glib::ThreadPool(1, true)),
    autoEditBatchPool_(new Glib::ThreadPool(1, true)),
    autoEditHoverGeneration_(std::make_shared<std::atomic<unsigned>>(0))
{
    session_id_ = 0;
    selectionNotifyIdlePending_ = false;

    ProfileStore::getInstance()->addListener(this);
    const auto& options = App::get().options();

    int p = 0;
    pmenu = new Gtk::Menu ();
    steep::autolook::changed().connect(sigc::mem_fun(*getDrawingArea(), &Gtk::Widget::queue_draw));
    steep::autolook::tileFinished().connect(sigc::track_obj([this](const Glib::ustring& path) {
        if (!getDrawingArea()->get_mapped()) {
            return;
        }
        // A local repaint only visits the damaged cell. Advance the single
        // speculative job explicitly, including when the tile just completed
        // has scrolled away. Never keep entry pointers in background jobs.
        MYREADERLOCK(l, entryRW);
        for (auto* entry : visibleEntries_) {
            if (entry->thumbnail && entry->thumbnail->getFileName() == path) {
                ThumbBrowserBase::redrawNeeded(entry);
            }
            entry->requestVisibleLook();
        }
    }, *this));

    // GTK freezes a popup window's repaints until a configure event
    // confirms each move/resize request. On Windows, a request the OS
    // treats as a no-op is never confirmed, the freeze leaks, and the
    // reused menu window stops repainting: fully frozen menus pop up
    // BLANK, partially frozen ones mix stale and fresh pixels (the
    // state-aware flag icons losing their pole after flag changes).
    // A fresh native window cannot be frozen, so make every popup a
    // first popup: destroy the menu's window whenever it closes.
    pmenu->signal_hide().connect([this]() {
        // A short timeout, not a default-priority idle: those starve for
        // over a second under load and the guard then silently skipped,
        // letting the next popup reuse the frozen window.
        Glib::signal_timeout().connect([this]() -> bool {
            if (!pmenu || pmenu->get_visible()) {
                return false;  // reopened; the next hide re-arms
            }
            Gtk::Widget* top = pmenu->get_toplevel();
            const bool doIt = top && top->get_realized() && !top->get_mapped();
            if (g_getenv("STEEP_MENU_SELFTEST") || g_getenv("STEEP_MENU_WATCH")) {
                if (FILE* log = fopen((Glib::get_tmp_dir() + "/steep_menu_log.txt").c_str(), "a")) {
                    fprintf(log, "[hide] top=%p realized=%d mapped=%d -> unrealize=%d\n",
                            (void*)top, top ? (int)top->get_realized() : -1,
                            top ? (int)top->get_mapped() : -1, (int)doIt);
                    fclose(log);
                }
            }
            if (doIt) {
                gtk_widget_unrealize(GTK_WIDGET(top->gobj()));
            }
            return false;
        }, 30);
    });

    /***********************
     * Inline quick actions at the very top: one-click flag / rank /
     * color-label for the whole selection, no submenu digging. The
     * buttons route through menuItemActivated() using the hidden
     * identity items created further down.
     ***********************/
    {
        // GtkMenu grabs all input while open, so real buttons inside menu
        // items never receive clicks. The icons are plain images; presses
        // are hit-tested at the menu level against each icon's allocation.
        struct InlineZone {
            Gtk::Widget* widget = nullptr;                      // fixed hit target
            Gtk::Widget* visual = nullptr;                      // icon hover feedback
            std::function<void()> action;                       // click
            std::function<Gtk::MenuItem*()> hoverPreview;       // optional
            std::function<Gtk::Menu*()> hoverMenu;              // hover-opens options
            Glib::ustring tip;                                  // hover-pause tooltip
            bool keepMenuOpen = false;                          // dropdowns
        };
        auto inlineZones = std::make_shared<std::vector<InlineZone>>();

        // Caption sits above its icon row in a small dim font, so the icons
        // form a compact, evenly spaced strip underneath. An empty caption
        // yields a bare icon strip (flag/rank/color rows are self-evident).
        auto makeInlineRow = [](const Glib::ustring& caption) {
            auto* item = Gtk::manage(new Gtk::MenuItem());
            item->set_name("InlineActionRow");
            auto* vbox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 0));
            vbox->set_halign(Gtk::ALIGN_START);
            vbox->set_margin_top(2);
            vbox->set_margin_bottom(1);
            if (!caption.empty()) {
                auto* label = Gtk::manage(new Gtk::Label());
                // The small rung of the user's UI font, not a fixed 9.3pt.
                label->set_markup("<span size='" + std::to_string(steepui::uiFontMarkupSize(0.85))
                                  + "' alpha='60%'>"
                                  + Glib::Markup::escape_text(caption) + "</span>");
                label->set_xalign(0.0);
                label->set_halign(Gtk::ALIGN_START);
                // Align exactly with the first action slot below.
                label->set_margin_start(0);
                vbox->pack_start(*label, Gtk::PACK_SHRINK);
            }
            auto* row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
            row->set_halign(Gtk::ALIGN_START);
            vbox->pack_start(*row, Gtk::PACK_SHRINK);
            item->add(*vbox);

            // Prelight suppression lives in themes/common/widgets.css
            // (#InlineActionRow) — only icon slots are click targets.
            return std::make_pair(item, row);
        };

        auto makeInlineImage = [](Gtk::Box* row, const char* icon) {
            auto* slot = Gtk::manage(new Gtk::EventBox());
            slot->set_visible_window(false);
            // The slot must fit the DPI-SCALED icon. A hardcoded 28 was
            // smaller than the icon at >100% display scaling, so icons
            // overflowed and drew only their middle strip — with the pick
            // flag's pole living or dying on a ±1px centering rounding
            // that differed between first map and re-show.
            const int slotSize = RTScalable::scalePixelSize(28);
            slot->set_size_request(slotSize, slotSize);
            slot->set_halign(Gtk::ALIGN_START);
            slot->set_valign(Gtk::ALIGN_CENTER);

            auto* img = Gtk::manage(new RTImage(icon, Gtk::ICON_SIZE_LARGE_TOOLBAR));
            // FILL, not CENTER: the image's natural size can measure
            // smaller than the painted icon (8px wide under the theme),
            // and a re-shown widget clips painting to its allocation —
            // rendering only the icon's middle strip (a pick flag drawn
            // without its pole). Filling the 28px slot keeps the
            // allocation larger than anything the icon paints.
            img->set_halign(Gtk::ALIGN_FILL);
            img->set_valign(Gtk::ALIGN_FILL);
            // The theme's `image { padding }` mis-measures these icons
            // (width 8 for a 24px surface) and shifts the drawn surface
            // off-center, which is what clipped the pick flag's pole.
            // The zero-box fix lives in themes/common/widgets.css
            // (#InlineActionRow image) — verify with STEEP_MENU_SELFTEST
            // if anything about these icons changes.
            // Dimmed at rest; the hover tracker below raises the icon under
            // the pointer to full opacity so the target is unmistakable.
            img->set_opacity(0.65);
            slot->add(*img);
            row->pack_start(*slot, Gtk::PACK_SHRINK);
            return std::make_pair(
                static_cast<Gtk::Widget*>(slot),
                static_cast<Gtk::Widget*>(img));
        };

        auto addInlineIcon = [this, inlineZones, makeInlineImage](
                                 Gtk::Box* row, const char* icon,
                                 const Glib::ustring& tooltip,
                                 std::function<Gtk::MenuItem*()> target,
                                 bool hoverPreviews = false) {
            const auto inlineImage = makeInlineImage(row, icon);
            InlineZone zone;
            zone.widget = inlineImage.first;
            zone.visual = inlineImage.second;
            zone.tip = tooltip;
            zone.action = [this, target]() {
                menuItemActivated(target());
            };
            if (hoverPreviews) {
                zone.hoverPreview = target;
                zone.tip += "\n" + M("FILEBROWSER_LOOK_HINT");
            }
            inlineZones->push_back(std::move(zone));
        };

        auto addInlineAction = [inlineZones, makeInlineImage](
                                   Gtk::Box* row, const char* icon,
                                   const Glib::ustring& tooltip,
                                   std::function<void()> action,
                                   bool keepMenuOpen = false) {
            const auto inlineImage = makeInlineImage(row, icon);
            InlineZone zone;
            zone.widget = inlineImage.first;
            zone.visual = inlineImage.second;
            zone.tip = tooltip;
            zone.action = std::move(action);
            zone.keepMenuOpen = keepMenuOpen;
            inlineZones->push_back(std::move(zone));
        };

        // Flags: pick / unflag / reject — each icon shows only when the
        // selection isn't already in that state (rightClicked() toggles
        // them per popup) — plus rotate ccw/cw to the right
        auto flagRow = makeInlineRow("");
        addInlineIcon(flagRow.second, "menu-flag-pick", M("FILEBROWSER_POPUPPICK"),
                      [this]() -> Gtk::MenuItem* { return pickFlag; });
        inlineFlagPickIcon_ = inlineZones->back().widget;
        addInlineIcon(flagRow.second, "menu-flag-unflagged", M("FILEBROWSER_POPUPUNFLAG"),
                      [this]() -> Gtk::MenuItem* { return unflagFlag; });
        inlineFlagUnflagIcon_ = inlineZones->back().widget;
        addInlineIcon(flagRow.second, "menu-flag-reject", M("FILEBROWSER_POPUPREJECT"),
                      [this]() -> Gtk::MenuItem* { return rejectFlag; });
        inlineFlagRejectIcon_ = inlineZones->back().widget;
        addInlineAction(flagRow.second, "rotate-left-90", M("TP_COARSETRAF_TOOLTIP_ROTLEFT"),
                        [this]() { requestRotateSelected(270); });
        inlineZones->back().widget->set_margin_start(10);
        addInlineAction(flagRow.second, "rotate-right-90", M("TP_COARSETRAF_TOOLTIP_ROTRIGHT"),
                        [this]() { requestRotateSelected(90); });
        pmenu->attach(*flagRow.first, 0, 1, p, p + 1);
        p++;

        // Rank: none + 1..5 stars
        auto rankRow = makeInlineRow("");
        addInlineIcon(rankRow.second, "menu-star-empty", M("FILEBROWSER_POPUPUNRANK"),
                      [this]() -> Gtk::MenuItem* { return rank[0]; });
        for (int i = 1; i <= 5; i++) {
            addInlineIcon(rankRow.second,
                          Glib::ustring::compose("menu-star-%1", i).c_str(),
                          M(Glib::ustring::compose("FILEBROWSER_POPUPRANK%1", i)),
                          [this, i]() -> Gtk::MenuItem* { return rank[i]; });
        }
        pmenu->attach(*rankRow.first, 0, 1, p, p + 1);
        p++;

        // Color labels: none + 5 colors
        static const std::array<const char*, 6> inlineClabelIcons = {
            "circle-empty-gray-small", "label-red-small", "label-yellow-small",
            "label-green-small", "label-blue-small", "label-purple-small"
        };
        auto colorRow = makeInlineRow("");
        for (int i = 0; i <= 5; i++) {
            addInlineIcon(colorRow.second, inlineClabelIcons[i],
                          M(Glib::ustring::compose("FILEBROWSER_POPUPCOLORLABEL%1", i)),
                          [this, i]() -> Gtk::MenuItem* { return colorlabel[i]; });
        }
        pmenu->attach(*colorRow.first, 0, 1, p, p + 1);
        p++;

        // Keep tags beside the other selection metadata, directly below labels.
        editTagsItem_ = Gtk::manage(new Gtk::MenuItem());
        auto* tagsRow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 10));
        auto* tagsLabel = Gtk::manage(new Gtk::Label(M("TAGS_MENU")));
        tagsLabel->set_xalign(0);
        tagsRow->pack_start(*tagsLabel, Gtk::PACK_EXPAND_WIDGET);
        addInlineAction(tagsRow, "photo-tags-recent", M("TAGS_RECENT_HINT"),
                        [this]() { showRecentPhotoTags_(); });
        recentTagsIcon_ = inlineZones->back().widget;
        recentTagsIcon_->set_name("PhotoTagsRecent");
        recentTagsIcon_->set_no_show_all(true);
        recentTagsIcon_->get_accessible()->set_name(M("TAGS_RECENT"));
        atk_object_set_role(recentTagsIcon_->get_accessible()->gobj(), ATK_ROLE_PUSH_BUTTON);
        editTagsItem_->add(*tagsRow);
        photoTagsMenu_ = Gtk::manage(new Gtk::Menu());
        // Keep the submenu accessible to keyboard navigation before it
        // first opens. Only count tags when the user opens this submenu.
        auto* placeholder = Gtk::manage(new Gtk::MenuItem(M("TAGS_MANAGE")));
        photoTagsMenu_->append(*placeholder);
        placeholder->show();
        photoTagsMenu_->signal_show().connect(sigc::mem_fun(*this, &FileBrowser::rebuildPhotoTagsMenu_), false);
        editTagsItem_->set_submenu(*photoTagsMenu_);
        pmenu->attach(*editTagsItem_, 0, 1, p, p + 1);
        ++p;

        // Auto looks: edit / grade / film lab / grade+film — hovering an
        // icon live-previews the look on the open image, same as the old
        // submenu entries did
        auto autoRow = makeInlineRow(M("FILEBROWSER_POPUPAUTOEDIT"));
        addInlineIcon(autoRow.second, "palette-brush", M("FILEBROWSER_POPUPAUTOEDITNEUTRAL"),
                      [this]() -> Gtk::MenuItem* { return autoEditMenu; }, true);
        addInlineIcon(autoRow.second, "color-circles", M("FILEBROWSER_POPUPAUTOGRADE"),
                      [this]() -> Gtk::MenuItem* { return autoGrade; }, true);
        addInlineIcon(autoRow.second, "filmstrip-show", M("FILEBROWSER_POPUPFILMLAB"),
                      [this]() -> Gtk::MenuItem* { return autoGradeFilm; }, true);
        addInlineIcon(autoRow.second, "auto-grade-film", M("FILEBROWSER_POPUPAUTOGRADEFILM"),
                      [this]() -> Gtk::MenuItem* { return autoGradedFilm; }, true);
        addInlineIcon(autoRow.second, "ai-denoise", M("FILEBROWSER_POPUPAIDENOISE"),
                      [this]() -> Gtk::MenuItem* { return aiDenoise; });
        addInlineIcon(autoRow.second, "auto-level", M("TP_ROTATE_AUTO_LEVEL"),
                      [this]() -> Gtk::MenuItem* { return autoLevel; });
        addInlineAction(autoRow.second, "curve-settings", M("QUICKEDIT_SETTINGS"), [this]() {
            cancelAutoEditHoverPreview(nullptr, true);
            configureSteepAutoLook(*this);
        });
        inlineZones->back().widget->get_accessible()->set_name(M("QUICKEDIT_SETTINGS"));
        atk_object_set_role(inlineZones->back().widget->get_accessible()->gobj(), ATK_ROLE_PUSH_BUTTON);
        pmenu->attach(*autoRow.first, 0, 1, p, p + 1);
        p++;

        // The submenu is also keyboard-accessible. Right-clicking one of
        // the look icons is a shortcut for the same session-wide setting.
        auto* defaults = Gtk::manage(new Gtk::MenuItem(M("FILEBROWSER_LOOK_MENU")));
        auto* choices = Gtk::manage(new Gtk::Menu());
        defaults->set_submenu(*choices);
        Gtk::RadioMenuItem::Group group;
        for (int i = steep::autolook::Off; i <= int(AutoEditMode::GradedFilm); ++i) {
            const auto label = M(i == steep::autolook::Off ? "FILEBROWSER_LOOK_OFF"
                                                           : autoEditModeLabel(static_cast<AutoEditMode>(i)));
            auto* choice = Gtk::manage(new Gtk::RadioMenuItem(group, label));
            choices->append(*choice);
            choice->signal_toggled().connect([this, choice, i]() {
                if (choice->get_active() && i != steep::autolook::mode()) {
                    cancelAutoEditHoverPreview(nullptr, true);
                    steep::autolook::select(i);
                }
            });
            pmenu->signal_show().connect([choice, i]() {
                if (i == steep::autolook::mode()) choice->set_active(true);
            });
        }
        choices->append(*Gtk::manage(new Gtk::SeparatorMenuItem()));
        auto* notice = Gtk::manage(new Gtk::MenuItem(M("FILEBROWSER_LOOK_OPEN")));
        notice->set_sensitive(false);
        choices->append(*notice);
        choices->show_all();
        pmenu->signal_show().connect([defaults]() {
            const int active = steep::autolook::mode();
            auto label = M("FILEBROWSER_LOOK_MENU");
            if (active != steep::autolook::Off) {
                label += " · " + M(autoEditModeLabel(static_cast<AutoEditMode>(active)));
            }
            defaults->set_label(label);
        });
        pmenu->attach(*defaults, 0, 1, p, p + 1);
        ++p;

        // Processing profile operations: copy (all) / copy-settings dropdown /
        // paste / paste partial / apply dropdown
        auto profileRow = makeInlineRow(M("FILEBROWSER_POPUPPROFILEOPERATIONS"));
        addInlineIcon(profileRow.second, "menu-profile-copy", M("FILEBROWSER_COPYPROFILE"),
                      [this]() -> Gtk::MenuItem* { return copyprof; });
        addInlineAction(profileRow.second, "arrow-down-small", M("FILEBROWSER_COPYPROFILE_SETTINGS"),
                        [this]() {
                            if (inlineCopySettingsMenu_) {
                                if (!copySettingsPopover_) {
                                    copySettingsPopover_ = std::make_unique<steepui::MenuListPopover>(*this, *inlineCopySettingsMenu_);
                                    copySettingsPopover_->reference();
                                }
                                int x = 0, y = 0;
                                get_pointer(x, y);
                                copySettingsPopover_->set_pointing_to(Gdk::Rectangle(x, y, 1, 1));
                                copySettingsPopover_->popup();
                            }
                        });
        addInlineIcon(profileRow.second, "menu-profile-paste", M("FILEBROWSER_PASTEPROFILE"),
                      [this]() -> Gtk::MenuItem* { return pasteprof; });
        addInlineIcon(profileRow.second, "menu-profile-partial", M("FILEBROWSER_PARTIALPASTEPROFILE"),
                      [this]() -> Gtk::MenuItem* { return partpasteprof; });
        addInlineAction(profileRow.second, "menu-profile-apply", M("FILEBROWSER_APPLYPROFILE"),
                        [this]() {
                            if (inlineApplyMenu_) {
                                inlineApplyMenu_->popup_at_pointer(nullptr);
                            }
                        });
        addInlineIcon(profileRow.second, "menu-profile-clear", M("FILEBROWSER_CLEARPROFILE"),
                      [this]() -> Gtk::MenuItem* { return clearprof; });
        pmenu->attach(*profileRow.first, 0, 1, p, p + 1);
        p++;

        // File actions: open / export queue / fast export / duplicate /
        // add to target album (visible only when a target album is set)
        auto actionsRow = makeInlineRow(M("FILEBROWSER_POPUPACTIONS"));
        addInlineIcon(actionsRow.second, "menu-open", M("FILEBROWSER_POPUPOPEN"),
                      [this]() -> Gtk::MenuItem* { return open; });
        addInlineAction(actionsRow.second, "folder-open-small", M("FILEBROWSER_OPENSOURCEFOLDER"),
                        [this]() { openSourceFolder(); });
        addInlineIcon(actionsRow.second, "gears", M("FILEBROWSER_POPUPPROCESS"),
                      [this]() -> Gtk::MenuItem* { return develop; });
        addInlineAction(actionsRow.second, "menu-save", M("FILEBROWSER_POPUPSAVEIMAGE"),
                        [this]() { m_save_image_requested.emit(); });
        addInlineIcon(actionsRow.second, "menu-duplicate", M("FILEBROWSER_POPUPDUPLICATE"),
                      [this]() -> Gtk::MenuItem* { return duplicate; });
        addInlineAction(actionsRow.second, "external-editor", M("MAIN_BUTTON_SENDTOEDITOR"),
                        [this]() { m_external_editor_requested.emit(); });
        addInlineIcon(actionsRow.second, "add-to-album", M("EDITOR_ADD_TO_ALBUM_TOOLTIP"),
                      [this]() -> Gtk::MenuItem* { return addToAlbum; });
        inlineAddToAlbumIcon_ = inlineZones->back().widget;
        pmenu->attach(*actionsRow.first, 0, 1, p, p + 1);
        p++;

        pmenu->attach(*Gtk::manage(new Gtk::SeparatorMenuItem()), 0, 1, p, p + 1);
        p++;

        // Hit-test each fixed slot exactly. The former padded image
        // rectangles overlapped neighboring actions and their captions.
        auto hitZoneAt = [inlineZones](double xRoot, double yRoot) -> InlineZone* {
            for (auto& zone : *inlineZones) {
                Gtk::Widget* widget = zone.widget;
                if (!widget->get_visible()) {
                    continue;
                }
                Gtk::Widget* toplevel = widget->get_toplevel();
                if (!toplevel || !toplevel->get_window()) {
                    continue;
                }

                int inTopX = 0;
                int inTopY = 0;
                if (!widget->translate_coordinates(*toplevel, 0, 0, inTopX, inTopY)) {
                    continue;
                }
                int topX = 0;
                int topY = 0;
                toplevel->get_window()->get_origin(topX, topY);

                const double w = widget->get_allocated_width();
                const double h = widget->get_allocated_height();
                const double ix = xRoot - (topX + inTopX);
                const double iy = yRoot - (topY + inTopY);

                if (ix >= 0.0 && iy >= 0.0 && ix < w && iy < h) {
                    return &zone;
                }
            }
            return nullptr;
        };

        pmenu->signal_button_press_event().connect(
            [this, hitZoneAt](GdkEventButton* event) -> bool {
                if (!event || (event->button != 1 && event->button != 3)) {
                    return false;
                }

                InlineZone* hit = hitZoneAt(event->x_root, event->y_root);
                if (!hit) {
                    return false;
                }
                if (event->button == 3) {
                    if (!hit->hoverPreview) return false;
                    const auto* item = hit->hoverPreview();
                    const auto look = item == autoGradedFilm ? AutoEditMode::GradedFilm
                        : item == autoGradeFilm ? AutoEditMode::GradeFilm
                        : item == autoGrade ? AutoEditMode::Grade : AutoEditMode::Neutral;
                    cancelAutoEditHoverPreview(nullptr, true);
                    pmenu->popdown();
                    steep::autolook::select(steep::autolook::mode() == int(look)
                        ? steep::autolook::Off : int(look));
                    return true;
                }

                const auto action = hit->action;
                if (!hit->keepMenuOpen) {
                    pmenu->popdown();
                }
                action();
                return true;
            },
            false);

        // Hover feedback: the icon under the pointer goes full-opacity,
        // auto-look icons live-preview their result on the open image, and
        // pausing over any icon shows what it does. GTK's own tooltips
        // cannot fire through the menu grab, so the tip is a small popup
        // window managed by the hover tracker.
        struct HoverState {
            InlineZone* zone = nullptr;
            sigc::connection tipTimer;
            sigc::connection menuTimer;
            sigc::connection menuPoll;
            Gtk::Menu* openSubmenu = nullptr;
            double pointerX = 0.0;
            double pointerY = 0.0;
        };
        auto hoverState = std::make_shared<HoverState>();

        // While a tools submenu is open it owns the input grab, and native
        // Windows popups deliver motion to it sparsely and unreliably - the
        // motion-driven close below sometimes never fired at all. So the
        // authoritative open/close decision is this 35ms GDK pointer poll
        // (same pattern that fixed the auto-edit hover previews): stay open
        // over the submenu or its anchor icon, close the moment the pointer
        // rests anywhere else over the context menu, stay for click-away
        // when it leaves both windows.
        auto startToolsMenuPoll = std::make_shared<std::function<void(Gtk::Menu*, Gtk::Widget*)>>();
        *startToolsMenuPoll = [this, hoverState](Gtk::Menu* sub, Gtk::Widget* anchor) {
            hoverState->menuPoll.disconnect();
            hoverState->menuPoll = Glib::signal_timeout().connect(
                [this, hoverState, sub, anchor]() -> bool {
                    if (hoverState->openSubmenu != sub || !sub->get_visible()) {
                        return false;
                    }

                    auto subWindow = sub->get_window();
                    auto display = sub->get_display();
                    if (!subWindow || !display) {
                        return true;
                    }
                    auto seat = display->get_default_seat();
                    auto device = seat ? seat->get_pointer() : Glib::RefPtr<Gdk::Device>();
                    if (!device) {
                        return true;
                    }

                    int rootX = 0;
                    int rootY = 0;
                    gdk_device_get_position(device->gobj(), nullptr, &rootX, &rootY);

                    int subX = 0;
                    int subY = 0;
                    subWindow->get_origin(subX, subY);
                    const int subW = sub->get_allocated_width();
                    const int subH = sub->get_allocated_height();
                    constexpr int pad = 14;

                    if (rootX >= subX - pad && rootY >= subY - pad
                            && rootX < subX + subW + pad && rootY < subY + subH + pad) {
                        return true;
                    }

                    if (anchor) {
                        if (auto anchorWindow = anchor->get_window()) {
                            int ax = 0;
                            int ay = 0;
                            anchorWindow->get_origin(ax, ay);
                            const auto alloc = anchor->get_allocation();
                            const int ax0 = ax + alloc.get_x() - pad;
                            const int ay0 = ay + alloc.get_y() - pad;
                            const int ax1 = ax + alloc.get_x() + alloc.get_width() + pad;
                            const int ay1 = ay + alloc.get_y() + alloc.get_height() + pad;

                            if (rootX >= ax0 && rootY >= ay0 && rootX < ax1 && rootY < ay1) {
                                return true;
                            }
                        }
                    }

                    if (auto menuWindow = pmenu->get_window()) {
                        int px = 0;
                        int py = 0;
                        menuWindow->get_origin(px, py);
                        const int pw = pmenu->get_allocated_width();
                        const int ph = pmenu->get_allocated_height();

                        if (rootX >= px && rootY >= py && rootX < px + pw && rootY < py + ph) {
                            sub->popdown();
                            if (hoverState->openSubmenu == sub) {
                                hoverState->openSubmenu = nullptr;
                            }
                            return false;
                        }
                    }

                    return true;
                },
                35,
                G_PRIORITY_DEFAULT_IDLE);
        };

        // Remembers the item last chosen from each tools submenu, so clicking
        // that tool's icon again repeats it instead of making the user walk
        // the submenu a second time. Hovering still opens the menu to pick
        // something else.
        auto lastToolChoice = std::make_shared<std::map<Gtk::Menu*, Gtk::MenuItem*>>();

        if (!inlineTipWindow_) {
            inlineTipWindow_ = new Gtk::Window(Gtk::WINDOW_POPUP);
            inlineTipWindow_->set_type_hint(Gdk::WINDOW_TYPE_HINT_TOOLTIP);
            inlineTipWindow_->get_style_context()->add_class("tooltip");
            inlineTipLabel_ = Gtk::manage(new Gtk::Label());
            inlineTipLabel_->set_margin_start(6);
            inlineTipLabel_->set_margin_end(6);
            inlineTipLabel_->set_margin_top(2);
            inlineTipLabel_->set_margin_bottom(2);
            inlineTipWindow_->add(*inlineTipLabel_);
        }

        auto hideTip = [this, hoverState]() {
            hoverState->tipTimer.disconnect();
            hoverState->menuTimer.disconnect();
            if (inlineTipWindow_) {
                inlineTipWindow_->hide();
            }
        };

        auto setHover = [this, hoverState, hideTip, startToolsMenuPoll](InlineZone* hovered, double x, double y) {
            hoverState->pointerX = x;
            hoverState->pointerY = y;

            if (hoverState->zone == hovered) {
                return;
            }

            hideTip();

            // queue_draw the whole slot, not just the image: the theme can
            // shrink the image's own clip below the painted icon, and a
            // partial repaint of that strip mixes fresh and stale pixels
            // on Windows' reused menu backing store.
            InlineZone* previous = hoverState->zone;
            if (previous) {
                previous->visual->set_opacity(0.65);
                previous->widget->queue_draw();
            }
            hoverState->zone = hovered;
            if (hovered) {
                hovered->visual->set_opacity(1.0);
                hovered->widget->queue_draw();

                if (hovered->hoverMenu) {
                    // Hovering a tools icon opens its options menu below the
                    // icon (no tooltip for these — the menu IS the answer)
                    hoverState->menuTimer = Glib::signal_timeout().connect(
                        [this, hoverState, startToolsMenuPoll]() -> bool {
                            InlineZone* zone = hoverState->zone;
                            if (zone && zone->hoverMenu) {
                                if (hoverState->openSubmenu) {
                                    hoverState->openSubmenu->popdown();
                                }
                                Gtk::Menu* sub = zone->hoverMenu();
                                if (sub) {
                                    hoverState->openSubmenu = sub;
                                    sub->popup_at_widget(zone->widget,
                                                         Gdk::GRAVITY_SOUTH_WEST,
                                                         Gdk::GRAVITY_NORTH_WEST,
                                                         nullptr);
                                    (*startToolsMenuPoll)(sub, zone->widget);
                                }
                            }
                            return false;
                        },
                        220);
                } else if (!hovered->tip.empty()) {
                    hoverState->tipTimer = Glib::signal_timeout().connect(
                        [this, hoverState]() -> bool {
                            if (hoverState->zone && inlineTipWindow_ && inlineTipLabel_) {
                                inlineTipLabel_->set_markup(
                                    "<span size='small'>"
                                    + Glib::Markup::escape_text(hoverState->zone->tip)
                                    + "</span>");
                                inlineTipWindow_->move(
                                    static_cast<int>(hoverState->pointerX) + 14,
                                    static_cast<int>(hoverState->pointerY) + 20);
                                inlineTipWindow_->show_all();
                            }
                            return false;
                        },
                        450);
                }
            }

            const bool hadPreview = previous && previous->hoverPreview;
            const bool hasPreview = hovered && hovered->hoverPreview;
            if (hasPreview) {
                startAutoEditHoverPreview(hovered->hoverPreview());
            } else if (hadPreview) {
                cancelAutoEditHoverPreview(nullptr, true);
            }
        };

        pmenu->add_events(Gdk::POINTER_MOTION_MASK | Gdk::LEAVE_NOTIFY_MASK);
        pmenu->signal_motion_notify_event().connect(
            [hitZoneAt, setHover](GdkEventMotion* event) -> bool {
                if (event) {
                    setHover(hitZoneAt(event->x_root, event->y_root), event->x_root, event->y_root);
                }
                return false;
            },
            false);
        pmenu->signal_leave_notify_event().connect(
            [setHover, hoverState](GdkEventCrossing* event) -> bool {
                // Moving onto an open tools submenu leaves pmenu's window.
                // Dropping the hover here would cancel the icon highlight and
                // the hover machinery mid-travel, so keep it while that menu
                // is up — it closes on click-away, Escape, or a choice.
                if (hoverState->openSubmenu) {
                    return false;
                }

                setHover(nullptr,
                         event ? event->x_root : 0.0,
                         event ? event->y_root : 0.0);
                return false;
            },
            false);
        pmenu->signal_hide().connect([setHover, hideTip]() {
            hideTip();
            setHover(nullptr, 0.0, 0.0);
        });

        // NOTE: the surrounding scope stays open until the bottom tools row
        // so the row-building lambdas remain available for it.

    pmenu->attach (*Gtk::manage(open = new MyImageMenuItem (M("FILEBROWSER_POPUPOPEN"), "menu-open")), 0, 1, p, p + 1);
    p++;
    open->set_no_show_all(true);
    open->hide();
    if (options.inspectorWindow) {
        pmenu->attach (*Gtk::manage(inspect = new MyImageMenuItem (M("FILEBROWSER_POPUPINSPECT"), "menu-inspect")), 0, 1, p, p + 1);
        p++;
    }
    pmenu->attach (*Gtk::manage(develop = new MyImageMenuItem (M("FILEBROWSER_POPUPPROCESS"), "gears")), 0, 1, p, p + 1);
    p++;
    develop->set_no_show_all(true);
    develop->hide();
    pmenu->attach (*Gtk::manage(developfast = new MyImageMenuItem (M("FILEBROWSER_POPUPPROCESSFAST"), "menu-develop-fast")), 0, 1, p, p + 1);
    p++;
    developfast->set_no_show_all(true);
    developfast->hide();
    pmenu->attach (*Gtk::manage(saveImage = new MyImageMenuItem (M("FILEBROWSER_POPUPSAVEIMAGE"), "menu-save")), 0, 1, p, p + 1);
    p++;
    saveImage->set_no_show_all(true);
    saveImage->hide();  // surfaced in the Actions quick-action row

    pmenu->attach (*Gtk::manage(new Gtk::SeparatorMenuItem ()), 0, 1, p, p + 1);
    p++;

    /***********************
     * AI & Quick Actions
     ***********************/
    pmenu->attach (*Gtk::manage(aiDenoise = new MyImageMenuItem (M("FILEBROWSER_POPUPAIDENOISE"), "ai-denoise")), 0, 1, p, p + 1);
    p++;
    aiDenoise->set_no_show_all(true);
    aiDenoise->hide();
    {
        int position = 0;
        Gtk::Menu* submenu = Gtk::manage(new Gtk::Menu());
        submenu->attach(
            *Gtk::manage(autoGrade = new MyImageMenuItem(M("FILEBROWSER_POPUPAUTOGRADE"), "color-circles")),
            0, 1, position, position + 1);
        ++position;
        submenu->attach(
            *Gtk::manage(autoGradeFilm = new MyImageMenuItem(M("FILEBROWSER_POPUPFILMLAB"), "filmstrip-show")),
            0, 1, position, position + 1);
        ++position;
        submenu->attach(
            *Gtk::manage(autoGradedFilm = new MyImageMenuItem(M("FILEBROWSER_POPUPAUTOGRADEFILM"), "auto-grade-film")),
            0, 1, position, position + 1);
        submenu->show_all();

        // The auto looks live in the inline quick-action row at the top of
        // the menu; this item (and its submenu) remain hidden as identity
        // targets for menuItemActivated() and the hover-preview machinery.
        autoEditMenu = Gtk::manage(new MyImageMenuItem(M("FILEBROWSER_POPUPAUTOEDIT"), "palette-brush"));
        autoEditMenu->set_submenu(*submenu);
        pmenu->attach(*autoEditMenu, 0, 1, p, p + 1);
        autoEditMenu->set_no_show_all(true);
        autoEditMenu->hide();
    }
    p++;
    pmenu->attach (*Gtk::manage(autoLevel = new MyImageMenuItem (M("TP_ROTATE_AUTO_LEVEL"), "auto-level")), 0, 1, p, p + 1);
    p++;
    autoLevel->set_no_show_all(true);
    autoLevel->hide();
    pmenu->attach (*Gtk::manage(duplicate = new MyImageMenuItem (M("FILEBROWSER_POPUPDUPLICATE"), "menu-duplicate")), 0, 1, p, p + 1);
    p++;
    duplicate->set_no_show_all(true);
    duplicate->hide();
    pmenu->attach (*Gtk::manage(openSourceFolder_ = new MyImageMenuItem (M("FILEBROWSER_POPUPOPENSOURCEFOLDER"), "folder-open")), 0, 1, p, p + 1);
    p++;
    openSourceFolder_->set_no_show_all(true);
    openSourceFolder_->hide();
    photoTagsConnection_ = PhotoTags::instance().changed().connect([this]() {
        // Apply a copy: applyFilter may update the browser's own filter.
        const auto current = filter;
        applyFilter(current);
    });

    pmenu->attach (*Gtk::manage(addToAlbum = new MyImageMenuItem (M("EDITOR_ADD_TO_ALBUM_TOOLTIP"), "add-to-album")), 0, 1, p, p + 1);
    p++;
    addToAlbum->set_no_show_all(true);
    addToAlbum->hide();
    pmenu->attach (*Gtk::manage(setAlbumCover = new MyImageMenuItem (M("FILEBROWSER_POPUPSETALBUMCOVER"), "menu-album-cover")), 0, 1, p, p + 1);
    p++;

    pmenu->attach (*Gtk::manage(new Gtk::SeparatorMenuItem ()), 0, 1, p, p + 1);
    p++;
    pmenu->attach (*Gtk::manage(selall = new MyImageMenuItem (M("FILEBROWSER_POPUPSELECTALL"), "menu-select-all")), 0, 1, p, p + 1);
    p++;
    // Hidden: Ctrl+A accelerator still routes through this identity item
    selall->set_no_show_all(true);
    selall->hide();

    /***********************
     * sort
     ***********************/
    const std::array<std::string, 2> cnameSortOrders = {
        M("SORT_ASCENDING"),
        M("SORT_DESCENDING"),
    };

    const std::array<std::string, Options::SORT_METHOD_COUNT> cnameSortMethods = {
        M("SORT_BY_NAME"),
        M("SORT_BY_DATE"),
        M("SORT_BY_EXIF"),
        M("SORT_BY_RANK"),
        M("SORT_BY_LABEL"),
        M("SORT_BY_FILETYPE"),
    };

    pmenu->attach (*Gtk::manage(menuSort = new MyImageMenuItem (M("FILEBROWSER_POPUPSORTBY"), "menu-sort")), 0, 1, p, p + 1);
    p++;
    menuSort->set_no_show_all(true);
    menuSort->hide();
    Gtk::Menu* submenuSort = Gtk::manage (new Gtk::Menu ());
    Gtk::RadioButtonGroup sortOrderGroup, sortMethodGroup;
    for (size_t i = 0; i < cnameSortOrders.size(); i++) {
        submenuSort->attach (*Gtk::manage(sortOrder[i] = new Gtk::RadioMenuItem (sortOrderGroup, cnameSortOrders[i])), 0, 1, p, p + 1);
        p++;
        sortOrder[i]->set_active (i == options.sortDescending);
    }
    submenuSort->attach (*Gtk::manage(new Gtk::SeparatorMenuItem ()), 0, 1, p, p + 1);
    p++;
    for (size_t i = 0; i < cnameSortMethods.size(); i++) {
        submenuSort->attach (*Gtk::manage(sortMethod[i] = new Gtk::RadioMenuItem (sortMethodGroup, cnameSortMethods[i])), 0, 1, p, p + 1);
        p++;
        sortMethod[i]->set_active (i == options.sortMethod);
    }
    submenuSort->show_all ();
    menuSort->set_submenu (*submenuSort);

    /***********************
     * rank / color labels / pick flags — identity items only.
     * The visible UI is the inline quick-action rows at the top of the
     * menu; these MyImageMenuItems remain as hidden targets so
     * menuItemActivated(), keyboard shortcuts, and the inline buttons
     * share one activation path. They live in a hidden submenu so the
     * menu keeps ownership of their lifetime.
     ***********************/
    std::array<std::string, 6> rankIcons = {"menu-star-empty", "menu-star-1", "menu-star-2", "menu-star-3", "menu-star-4", "menu-star-5"};
    std::array<std::string, 6> clabelActiveIcons = {"circle-empty-gray-small", "label-red-small", "label-yellow-small", "label-green-small", "label-blue-small", "label-purple-small"};

    {
        auto* hiddenActions = Gtk::manage(new MyImageMenuItem(M("FILEBROWSER_POPUPRANK"), "menu-sort-rank"));
        Gtk::Menu* hiddenSub = Gtk::manage(new Gtk::Menu());
        int hp = 0;

        hiddenSub->attach(*Gtk::manage(rank[0] = new MyImageMenuItem(M("FILEBROWSER_POPUPUNRANK"), rankIcons[0])), 0, 1, hp, hp + 1);
        hp++;
        for (int i = 1; i <= 5; i++) {
            hiddenSub->attach(*Gtk::manage(rank[i] = new MyImageMenuItem(M(Glib::ustring::compose("%1%2", "FILEBROWSER_POPUPRANK", i)), rankIcons[i])), 0, 1, hp, hp + 1);
            hp++;
        }
        for (int i = 0; i <= 5; i++) {
            hiddenSub->attach(*Gtk::manage(colorlabel[i] = new MyImageMenuItem(M(Glib::ustring::compose("%1%2", "FILEBROWSER_POPUPCOLORLABEL", i)), clabelActiveIcons[i])), 0, 1, hp, hp + 1);
            hp++;
        }
        hiddenSub->attach(*Gtk::manage(pickFlag = new MyImageMenuItem(M("FILEBROWSER_POPUPPICK"), "menu-flag-pick")), 0, 1, hp, hp + 1);
        hp++;
        hiddenSub->attach(*Gtk::manage(unflagFlag = new MyImageMenuItem(M("FILEBROWSER_POPUPUNFLAG"), "menu-flag-unflagged")), 0, 1, hp, hp + 1);
        hp++;
        hiddenSub->attach(*Gtk::manage(rejectFlag = new MyImageMenuItem(M("FILEBROWSER_POPUPREJECT"), "menu-flag-reject")), 0, 1, hp, hp + 1);
        hp++;

        hiddenActions->set_submenu(*hiddenSub);
        pmenu->attach(*hiddenActions, 0, 1, p, p + 1);
        p++;
        hiddenActions->set_no_show_all(true);
        hiddenActions->hide();
    }

    /***********************
     * external programs
     * *********************/
    if (!App::get().isGimpPlugin()) {
        pmenu->attach(*Gtk::manage(
            editExternal = new MyImageMenuItem(M("MAIN_BUTTON_SENDTOEDITOR"), "external-editor")),
            0, 1, p, p + 1);
        p++;
        editExternal->set_no_show_all(true);
        editExternal->hide();  // surfaced in the Actions quick-action row
    }

#if defined(_WIN32)
    Gtk::manage(miOpenDefaultViewer = new MyImageMenuItem (M("FILEBROWSER_OPENDEFAULTVIEWER"), "external-editor"));
#else
    Gtk::manage(miOpenDefaultViewer = new MyImageMenuItem (M("FILEBROWSER_OPENPROCESSED"), "external-editor"));
#endif

    // Build a list of menu items
    mMenuExtProgs.clear();
    amiExtProg = nullptr;

    for (const auto& action : extProgStore->getActions ()) {
        if (action.target == 1 || action.target == 2) {
            mMenuExtProgs[action.getFullName ()] = &action;
        }
    }

    // Attach them to menu
    if (!mMenuExtProgs.empty() || miOpenDefaultViewer) {
        amiExtProg = new Gtk::MenuItem*[mMenuExtProgs.size()];
        int itemNo = 0;

        if (options.menuGroupExtProg) {
            pmenu->attach (*Gtk::manage(menuExtProg = new Gtk::MenuItem (M("FILEBROWSER_EXTPROGMENU"))), 0, 1, p, p + 1);
            p++;
            Gtk::Menu* submenuExtProg = Gtk::manage (new Gtk::Menu());

            if (miOpenDefaultViewer) {
                submenuExtProg->attach (*miOpenDefaultViewer, 0, 1, p, p + 1);
                p++;
            }
            for (auto it = mMenuExtProgs.begin(); it != mMenuExtProgs.end(); it++, itemNo++) {
                submenuExtProg->attach (*Gtk::manage(amiExtProg[itemNo] = new Gtk::MenuItem ((*it).first)), 0, 1, p, p + 1);
                p++;
            }

            submenuExtProg->show_all ();
            menuExtProg->set_submenu (*submenuExtProg);
            menuExtProg->set_no_show_all(true);
            menuExtProg->hide();  // surfaced via the bottom tools row
        } else {
            if (miOpenDefaultViewer) {
                pmenu->attach (*miOpenDefaultViewer, 0, 1, p, p + 1);
                p++;
            }
            for (auto it = mMenuExtProgs.begin(); it != mMenuExtProgs.end(); it++, itemNo++) {
                pmenu->attach (*Gtk::manage(amiExtProg[itemNo] = new Gtk::MenuItem ((*it).first)), 0, 1, p, p + 1);
                p++;
            }
        }

        pmenu->attach (*Gtk::manage(new Gtk::SeparatorMenuItem ()), 0, 1, p, p + 1);
        p++;
    } else if (editExternal) {
        pmenu->attach (*Gtk::manage(new Gtk::SeparatorMenuItem ()), 0, 1, p, p + 1);
        p++;
    }

    /***********************
     * File Operations
     * *********************/
    if (options.menuGroupFileOperations) {
        pmenu->attach (*Gtk::manage(menuFileOperations = new MyImageMenuItem (M("FILEBROWSER_POPUPFILEOPERATIONS"), "menu-trash")), 0, 1, p, p + 1);
        p++;
        Gtk::Menu* submenuFileOperations = Gtk::manage (new Gtk::Menu ());

        submenuFileOperations->attach (*Gtk::manage(trash = new MyImageMenuItem (M("FILEBROWSER_POPUPTRASH"), "menu-trash")), 0, 1, p, p + 1);
        p++;
        submenuFileOperations->attach (*Gtk::manage(untrash = new MyImageMenuItem (M("FILEBROWSER_POPUPUNTRASH"), "menu-trash-restore")), 0, 1, p, p + 1);
        p++;
        submenuFileOperations->attach (*Gtk::manage(new Gtk::SeparatorMenuItem ()), 0, 1, p, p + 1);
        p++;
        submenuFileOperations->attach (*Gtk::manage(rename = new MyImageMenuItem (M("FILEBROWSER_POPUPRENAME"), "menu-rename")), 0, 1, p, p + 1);
        p++;
        submenuFileOperations->attach (*Gtk::manage(remove = new MyImageMenuItem (M("FILEBROWSER_POPUPREMOVE"), "menu-delete")), 0, 1, p, p + 1);
        p++;
        submenuFileOperations->attach (*Gtk::manage(removeInclProc = new MyImageMenuItem (M("FILEBROWSER_POPUPREMOVEINCLPROC"), "menu-delete-all")), 0, 1, p, p + 1);
        p++;
        submenuFileOperations->attach (*Gtk::manage(new Gtk::SeparatorMenuItem ()), 0, 1, p, p + 1);
        p++;
        submenuFileOperations->attach (*Gtk::manage(copyTo = new MyImageMenuItem (M("FILEBROWSER_POPUPCOPYTO"), "menu-copy-to")), 0, 1, p, p + 1);
        p++;
        submenuFileOperations->attach (*Gtk::manage(moveTo = new MyImageMenuItem (M("FILEBROWSER_POPUPMOVETO"), "menu-move-to")), 0, 1, p, p + 1);
        p++;

        submenuFileOperations->show_all ();
        menuFileOperations->set_submenu (*submenuFileOperations);
        menuFileOperations->set_no_show_all(true);
        menuFileOperations->hide();  // surfaced via the bottom tools row
    } else {
        pmenu->attach (*Gtk::manage(trash = new MyImageMenuItem (M("FILEBROWSER_POPUPTRASH"), "menu-trash")), 0, 1, p, p + 1);
        p++;
        pmenu->attach (*Gtk::manage(untrash = new MyImageMenuItem (M("FILEBROWSER_POPUPUNTRASH"), "menu-trash-restore")), 0, 1, p, p + 1);
        p++;
        pmenu->attach (*Gtk::manage(new Gtk::SeparatorMenuItem ()), 0, 1, p, p + 1);
        p++;
        pmenu->attach (*Gtk::manage(rename = new MyImageMenuItem (M("FILEBROWSER_POPUPRENAME"), "menu-rename")), 0, 1, p, p + 1);
        p++;
        pmenu->attach (*Gtk::manage(remove = new MyImageMenuItem (M("FILEBROWSER_POPUPREMOVE"), "menu-delete")), 0, 1, p, p + 1);
        p++;
        pmenu->attach (*Gtk::manage(removeInclProc = new MyImageMenuItem (M("FILEBROWSER_POPUPREMOVEINCLPROC"), "menu-delete-all")), 0, 1, p, p + 1);
        p++;
        pmenu->attach (*Gtk::manage(new Gtk::SeparatorMenuItem ()), 0, 1, p, p + 1);
        p++;
        pmenu->attach (*Gtk::manage(copyTo = new MyImageMenuItem (M("FILEBROWSER_POPUPCOPYTO"), "menu-copy-to")), 0, 1, p, p + 1);
        p++;
        pmenu->attach (*Gtk::manage(moveTo = new MyImageMenuItem (M("FILEBROWSER_POPUPMOVETO"), "menu-move-to")), 0, 1, p, p + 1);
        p++;
    }

    pmenu->attach (*Gtk::manage(new Gtk::SeparatorMenuItem ()), 0, 1, p, p + 1);
    p++;

    /***********************
     * Profile Operations
     * *********************/

    // Build "Copy Settings..." submenu with group drill-downs
    auto buildCopyFilterSubmenu = [this]() {
        Gtk::Menu* topMenu = Gtk::manage(new Gtk::Menu());
        copyFilters_.clear();
        int p = 0;

        // Prevent menu close on CheckMenuItem click
        auto preventClose = [](Gtk::CheckMenuItem* item) {
            item->signal_button_release_event().connect(
                [item](GdkEventButton*) {
                    item->set_active(!item->get_active());
                    return true;
                }, false);
        };

        // Prevent menu close on plain MenuItem click
        auto preventCloseAction = [](Gtk::MenuItem* item, std::function<void()> action) {
            item->get_style_context()->add_class("keep-open");
            item->signal_activate().connect(action);
            item->signal_button_release_event().connect(
                [action](GdkEventButton*) {
                    action();
                    return true;
                }, false);
        };

        // Global "Copy All" / "Copy None"
        auto* copyAll = Gtk::manage(new MyImageMenuItem(M("GENERAL_ALL"), "menu-select-all"));
        preventCloseAction(copyAll, [this]() {
            for (auto& kv : copyFilters_) kv.second->set_active(true);
        });
        topMenu->attach(*copyAll, 0, 1, p, p + 1); p++;

        auto* copyNone = Gtk::manage(new MyImageMenuItem(M("GENERAL_NONE"), "menu-select-none"));
        preventCloseAction(copyNone, [this]() {
            for (auto& kv : copyFilters_) kv.second->set_active(false);
        });
        topMenu->attach(*copyNone, 0, 1, p, p + 1); p++;

        topMenu->attach(*Gtk::manage(new Gtk::SeparatorMenuItem()), 0, 1, p, p + 1); p++;

        // Add a group MenuItem with submenu of individual CheckMenuItems
        // Each submenu gets All/None toggles at the top
        auto addGroup = [&](const Glib::ustring& groupLabel,
                            const std::vector<std::pair<std::string, Glib::ustring>>& items) {
            Gtk::MenuItem* groupItem = Gtk::manage(new Gtk::MenuItem(groupLabel));
            topMenu->attach(*groupItem, 0, 1, p, p + 1);
            p++;

            Gtk::Menu* sub = Gtk::manage(new Gtk::Menu());
            int s = 0;

            // Collect children for group-level All/None
            std::vector<Gtk::CheckMenuItem*> children;
            for (const auto& kv : items) {
                auto* item = Gtk::manage(new Gtk::CheckMenuItem(kv.second));
                item->set_active(true);
                copyFilters_[kv.first] = item;
                preventClose(item);
                children.push_back(item);
            }

            // Group All / None
            auto* grpAll = Gtk::manage(new MyImageMenuItem(M("GENERAL_ALL"), "menu-select-all"));
            preventCloseAction(grpAll, [children]() {
                for (auto* c : children) c->set_active(true);
            });
            sub->attach(*grpAll, 0, 1, s, s + 1); s++;

            auto* grpNone = Gtk::manage(new MyImageMenuItem(M("GENERAL_NONE"), "menu-select-none"));
            preventCloseAction(grpNone, [children]() {
                for (auto* c : children) c->set_active(false);
            });
            sub->attach(*grpNone, 0, 1, s, s + 1); s++;

            sub->attach(*Gtk::manage(new Gtk::SeparatorMenuItem()), 0, 1, s, s + 1); s++;

            // Individual items
            for (auto* item : children) {
                sub->attach(*item, 0, 1, s, s + 1);
                s++;
            }

            sub->show_all();
            groupItem->set_submenu(*sub);
        };

        // Basic (no Local Contrast, no Tone Mapping/EPD/Fattal)
        addGroup(M("PARTIALPASTE_BASICGROUP"), {
            {"wb",            M("PARTIALPASTE_WHITEBALANCE")},
            {"toneCurve",     M("PARTIALPASTE_EXPOSURE")},
            {"sh",            M("PARTIALPASTE_SHADOWSHIGHLIGHTS")},
            {"toneEqualizer", M("PARTIALPASTE_TONE_EQUALIZER")},
        });

        // Detail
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

        // Color (no Color Appearance, no ICM)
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

        // Lens
        addGroup(M("PARTIALPASTE_LENSGROUP"), {
            {"distortion",   M("PARTIALPASTE_DISTORTION")},
            {"cacorrection", M("PARTIALPASTE_CACORRECTION")},
            {"vignetting",   M("PARTIALPASTE_VIGNETTING")},
            {"lensProf",     M("PARTIALPASTE_LENSPROFILE")},
        });

        // Composition (no Post-Crop Vignetting)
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

        // Advanced
        addGroup(M("PARTIALPASTE_ADVANCEDGROUP"), {
            {"retinex", M("PARTIALPASTE_RETINEX")},
            {"wavelet", M("PARTIALPASTE_EQUALIZER")},
            {"spot",    M("PARTIALPASTE_SPOT")},
            {"cg",      M("PARTIALPASTE_COMPRESSGAMUT")},
        });

        // Selective Editing — single item directly in top menu
        auto* locallabItem = Gtk::manage(new Gtk::CheckMenuItem(M("PARTIALPASTE_LOCALLABGROUP")));
        locallabItem->set_active(true);
        copyFilters_["locallab"] = locallabItem;
        preventClose(locallabItem);
        topMenu->attach(*locallabItem, 0, 1, p, p + 1);
        p++;

        topMenu->show_all();
        return topMenu;
    };

    // Profile operations are surfaced as an inline quick-action row at the
    // top of the menu; the items here stay hidden as identity targets so
    // menuItemActivated(), accelerators (Ctrl+C/V…), and the inline row
    // share one activation path.
    {
        pmenu->attach (*Gtk::manage(menuProfileOperations = new MyImageMenuItem (M("FILEBROWSER_POPUPPROFILEOPERATIONS"), "menu-profile-apply")), 0, 1, p, p + 1);
        p++;

        Gtk::Menu* submenuProfileOperations = Gtk::manage (new Gtk::Menu ());

        submenuProfileOperations->attach (*Gtk::manage(copyprof = new MyImageMenuItem (M("FILEBROWSER_COPYPROFILE"), "menu-profile-copy")), 0, 1, p, p + 1);
        p++;
        submenuProfileOperations->attach (*Gtk::manage(copyprofSettings = new MyImageMenuItem (M("FILEBROWSER_COPYPROFILE_SETTINGS"), "gears")), 0, 1, p, p + 1);
        p++;
        submenuProfileOperations->attach (*Gtk::manage(pasteprof = new MyImageMenuItem (M("FILEBROWSER_PASTEPROFILE"), "menu-profile-paste")), 0, 1, p, p + 1);
        p++;
        submenuProfileOperations->attach (*Gtk::manage(partpasteprof = new MyImageMenuItem (M("FILEBROWSER_PARTIALPASTEPROFILE"), "menu-profile-partial")), 0, 1, p, p + 1);
        p++;
        submenuProfileOperations->attach (*Gtk::manage(applyprof = new MyImageMenuItem (M("FILEBROWSER_APPLYPROFILE"), "menu-profile-apply")), 0, 1, p, p + 1);
        p++;
        submenuProfileOperations->attach (*Gtk::manage(applypartprof = new MyImageMenuItem (M("FILEBROWSER_APPLYPROFILE_PARTIAL"), "menu-profile-apply-partial")), 0, 1, p, p + 1);
        p++;
        submenuProfileOperations->attach (*Gtk::manage(resetdefaultprof = new MyImageMenuItem (M("FILEBROWSER_RESETDEFAULTPROFILE"), "menu-profile-reset")), 0, 1, p, p + 1);
        p++;
        submenuProfileOperations->attach (*Gtk::manage(clearprof = new MyImageMenuItem (M("FILEBROWSER_CLEARPROFILE"), "menu-profile-clear")), 0, 1, p, p + 1);
        p++;

        submenuProfileOperations->show_all ();
        menuProfileOperations->set_submenu (*submenuProfileOperations);
        menuProfileOperations->set_no_show_all(true);
        menuProfileOperations->hide();
    }

    // Standalone dropdowns for the inline profile row: copy-settings
    // filters and the apply options
    inlineCopySettingsMenu_ = buildCopyFilterSubmenu();

    inlineApplyMenu_ = new Gtk::Menu();
    {
        int ap = 0;
        const auto addApplyForward = [this, &ap](const Glib::ustring& label, const char* icon,
                                                 std::function<Gtk::MenuItem*()> identity) {
            auto* item = Gtk::manage(new MyImageMenuItem(label, icon));
            item->signal_activate().connect([this, identity]() {
                menuItemActivated(identity());
            });
            inlineApplyMenu_->attach(*item, 0, 1, ap, ap + 1);
            ++ap;
        };
        addApplyForward(M("FILEBROWSER_APPLYPROFILE"), "menu-profile-apply",
                        [this]() -> Gtk::MenuItem* { return applyprof; });
        addApplyForward(M("FILEBROWSER_APPLYPROFILE_PARTIAL"), "menu-profile-apply-partial",
                        [this]() -> Gtk::MenuItem* { return applypartprof; });
        addApplyForward(M("FILEBROWSER_RESETDEFAULTPROFILE"), "menu-profile-reset",
                        [this]() -> Gtk::MenuItem* { return resetdefaultprof; });
        addApplyForward(M("FILEBROWSER_CLEARPROFILE"), "menu-profile-clear",
                        [this]() -> Gtk::MenuItem* { return clearprof; });
        inlineApplyMenu_->show_all();
    }


    pmenu->attach (*Gtk::manage(menuDF = new MyImageMenuItem (M("FILEBROWSER_DARKFRAME"), "menu-darkframe")), 0, 1, p, p + 1);
    p++;
    menuDF->set_no_show_all(true);
    menuDF->hide();
    pmenu->attach (*Gtk::manage(menuFF = new MyImageMenuItem (M("FILEBROWSER_FLATFIELD"), "menu-flatfield")), 0, 1, p, p + 1);
    p++;
    menuFF->set_no_show_all(true);
    menuFF->hide();
    pmenu->attach (*Gtk::manage(cachemenu = new MyImageMenuItem (M("FILEBROWSER_CACHE"), "menu-cache-clear")), 0, 1, p, p + 1);
    p++;
    cachemenu->set_no_show_all(true);
    cachemenu->hide();

    // The entries dispatch against the current selection at activation time.
    // Keep their menu identities stable across popups and repeated actions.
    {
        // submenuDF
        int rowIndex = 0;
        Gtk::Menu* submenuDF = Gtk::manage (new Gtk::Menu ());
        submenuDF->attach (*Gtk::manage(selectDF = new MyImageMenuItem (M("FILEBROWSER_SELECTDARKFRAME"), "menu-darkframe")), 0, 1, rowIndex, rowIndex + 1);
        rowIndex++;
        submenuDF->attach (*Gtk::manage(autoDF = new MyImageMenuItem (M("FILEBROWSER_AUTODARKFRAME"), "menu-darkframe-auto")), 0, 1, rowIndex, rowIndex + 1);
        rowIndex++;
        submenuDF->attach (*Gtk::manage(thisIsDF = new MyImageMenuItem (M("FILEBROWSER_MOVETODARKFDIR"), "menu-darkframe-move")), 0, 1, rowIndex, rowIndex + 1);
        selectDF->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), selectDF));
        autoDF->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), autoDF));
        thisIsDF->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), thisIsDF ));
        submenuDF->show_all ();
        menuDF->set_submenu (*submenuDF);

        // submenuFF
        rowIndex = 0;
        Gtk::Menu* submenuFF = Gtk::manage (new Gtk::Menu ());
        submenuFF->attach (*Gtk::manage(selectFF = new MyImageMenuItem (M("FILEBROWSER_SELECTFLATFIELD"), "menu-flatfield")), 0, 1, rowIndex, rowIndex + 1);
        rowIndex++;
        submenuFF->attach (*Gtk::manage(autoFF = new MyImageMenuItem (M("FILEBROWSER_AUTOFLATFIELD"), "menu-flatfield-auto")), 0, 1, rowIndex, rowIndex + 1);
        rowIndex++;
        submenuFF->attach (*Gtk::manage(thisIsFF = new MyImageMenuItem (M("FILEBROWSER_MOVETOFLATFIELDDIR"), "menu-flatfield-move")), 0, 1, rowIndex, rowIndex + 1);
        selectFF->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), selectFF));
        autoFF->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), autoFF));
        thisIsFF->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), thisIsFF ));
        submenuFF->show_all ();
        menuFF->set_submenu (*submenuFF);

        // build cache sub menu
        rowIndex = 0;
        Gtk::Menu* cachesubmenu = Gtk::manage (new Gtk::Menu ());
        cachesubmenu->attach (*Gtk::manage(clearFromCache = new MyImageMenuItem (M("FILEBROWSER_CACHECLEARFROMPARTIAL"), "menu-cache-partial")), 0, 1, rowIndex, rowIndex + 1);
        rowIndex++;
        cachesubmenu->attach (*Gtk::manage(clearFromCacheFull = new MyImageMenuItem (M("FILEBROWSER_CACHECLEARFROMFULL"), "menu-cache-clear")), 0, 1, rowIndex, rowIndex + 1);
        rowIndex++;
        clearFromCache->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), clearFromCache));
        clearFromCacheFull->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), clearFromCacheFull));
        cachesubmenu->show_all ();
        cachemenu->set_submenu (*cachesubmenu);
    }

        // Bottom tools group: hovering (or clicking) an icon opens that
        // tool's options menu directly below it (sort, file operations,
        // open-with, dark frame, flat field, cache)
        {
            auto addSubmenuTool = [this, inlineZones, makeInlineImage,
                                   hitZoneAt, setHover, hoverState, lastToolChoice,
                                   startToolsMenuPoll](
                                      Gtk::Box* row, const char* icon,
                                      const Glib::ustring& tooltip,
                                      std::function<Gtk::MenuItem*()> parent) {
                const auto inlineImage = makeInlineImage(row, icon);
                auto* slot = inlineImage.first;
                const auto getMenu = [parent]() -> Gtk::Menu* {
                    Gtk::MenuItem* item = parent();
                    return item ? item->get_submenu() : nullptr;
                };
                InlineZone zone;
                zone.widget = slot;
                zone.visual = inlineImage.second;
                zone.tip = tooltip;
                zone.keepMenuOpen = true;
                zone.hoverMenu = getMenu;
                zone.action = [this, slot, getMenu, hoverState, lastToolChoice, startToolsMenuPoll]() {
                    Gtk::Menu* sub = getMenu();

                    if (!sub) {
                        return;
                    }

                    // Second click on the icon repeats the last choice made
                    // from this menu — the common case is doing the same file
                    // operation to several images in a row.
                    const auto remembered = lastToolChoice->find(sub);

                    if (remembered != lastToolChoice->end() && remembered->second
                            && remembered->second->get_sensitive()) {
                        Gtk::MenuItem* const repeat = remembered->second;

                        if (hoverState->openSubmenu) {
                            hoverState->openSubmenu->popdown();
                            hoverState->openSubmenu = nullptr;
                        }

                        pmenu->popdown();
                        repeat->activate();
                        return;
                    }

                    hoverState->openSubmenu = sub;
                    sub->popup_at_widget(slot,
                                         Gdk::GRAVITY_SOUTH_WEST,
                                         Gdk::GRAVITY_NORTH_WEST,
                                         nullptr);
                    (*startToolsMenuPoll)(sub, slot);
                };
                inlineZones->push_back(std::move(zone));

                // While this tool's menu is open it owns the input grab, so
                // pmenu no longer sees motion. Track motion here instead:
                // moving over a different tools icon switches menus, moving
                // back over other menu rows closes this one.
                if (Gtk::Menu* sub = getMenu()) {
                    // Remember what gets picked here so the icon can repeat it.
                    for (Gtk::Widget* child : sub->get_children()) {
                        if (auto* item = dynamic_cast<Gtk::MenuItem*>(child)) {
                            item->signal_activate().connect([this, lastToolChoice, hoverState, sub, item]() {
                                (*lastToolChoice)[sub] = item;

                                // An action was taken (delete, sort, cache...):
                                // the whole context menu is done, not just
                                // the tool's own menu.
                                if (!item->get_submenu()) {
                                    if (hoverState->openSubmenu == sub) {
                                        hoverState->openSubmenu = nullptr;
                                    }

                                    pmenu->popdown();
                                }
                            });
                        }
                    }

                    sub->add_events(Gdk::POINTER_MOTION_MASK);
                    sub->signal_motion_notify_event().connect(
                        [this, sub, hitZoneAt, setHover, hoverState](GdkEventMotion* event) -> bool {
                            if (!event) {
                                return false;
                            }

                            if (auto win = sub->get_window()) {
                                int wx = 0;
                                int wy = 0;
                                win->get_origin(wx, wy);
                                const int mw = sub->get_allocated_width();
                                const int mh = sub->get_allocated_height();

                                // Pointer inside the submenu itself: leave it
                                // be so GTK highlights the item under it.
                                if (event->x_root >= wx && event->y_root >= wy
                                        && event->x_root < wx + mw
                                        && event->y_root < wy + mh) {
                                    return false;
                                }

                                // Crossing the gap between the icon and the
                                // menu. This submenu belongs to pmenu's shell,
                                // so forwarding motion here lets GTK select
                                // whatever pmenu row is under the pointer and
                                // pop the menu down mid-travel. Swallow it:
                                // the menu must survive the journey into it.
                                constexpr int travelMargin = 16;

                                if (event->x_root >= wx - travelMargin
                                        && event->y_root >= wy - travelMargin
                                        && event->x_root < wx + mw + travelMargin
                                        && event->y_root < wy + mh + travelMargin) {
                                    return true;
                                }
                            }

                            // Well away from the menu. Another tools icon
                            // switches menus; anywhere else over the context
                            // menu CLOSES this one — while it is up it owns
                            // the input grab, so leaving it open deadened
                            // every other row until a click-away. Outside
                            // both windows it stays for click-away/Escape.
                            InlineZone* over = hitZoneAt(event->x_root, event->y_root);
                            if (over && over->hoverMenu) {
                                setHover(over, event->x_root, event->y_root);
                                return false;
                            }

                            if (auto pwin = pmenu->get_window()) {
                                int px = 0;
                                int py = 0;
                                pwin->get_origin(px, py);
                                const int pw = pmenu->get_allocated_width();
                                const int ph = pmenu->get_allocated_height();

                                if (event->x_root >= px && event->y_root >= py
                                        && event->x_root < px + pw
                                        && event->y_root < py + ph) {
                                    sub->popdown();
                                    if (hoverState->openSubmenu == sub) {
                                        hoverState->openSubmenu = nullptr;
                                    }
                                    // Hand the row under the pointer its
                                    // normal hover behaviour immediately.
                                    setHover(over, event->x_root, event->y_root);
                                }
                            }
                            return false;
                        },
                        false);
                    sub->signal_deactivate().connect([sub, hoverState]() {
                        if (hoverState->openSubmenu == sub) {
                            hoverState->openSubmenu = nullptr;
                            hoverState->menuPoll.disconnect();
                        }
                    });
                }
            };

            auto toolsRow = makeInlineRow(M("FILEBROWSER_POPUPTOOLS"));
            addSubmenuTool(toolsRow.second, "menu-sort", M("FILEBROWSER_POPUPSORTBY"),
                           [this]() -> Gtk::MenuItem* { return menuSort; });
            if (menuFileOperations) {
                addSubmenuTool(toolsRow.second, "menu-trash", M("FILEBROWSER_POPUPFILEOPERATIONS"),
                               [this]() -> Gtk::MenuItem* { return menuFileOperations; });
            }
            if (menuExtProg) {
                addSubmenuTool(toolsRow.second, "open-with", M("FILEBROWSER_EXTPROGMENU"),
                               [this]() -> Gtk::MenuItem* { return menuExtProg; });
            }
            addSubmenuTool(toolsRow.second, "menu-darkframe", M("FILEBROWSER_DARKFRAME"),
                           [this]() -> Gtk::MenuItem* { return menuDF; });
            addSubmenuTool(toolsRow.second, "menu-flatfield", M("FILEBROWSER_FLATFIELD"),
                           [this]() -> Gtk::MenuItem* { return menuFF; });
            addSubmenuTool(toolsRow.second, "menu-cache-clear", M("FILEBROWSER_CACHE"),
                           [this]() -> Gtk::MenuItem* { return cachemenu; });
            pmenu->attach(*toolsRow.first, 0, 1, p, p + 1);
            p++;
        }
    }  // end of inline quick-action scope

    // Compact styling for the remaining regular menu items. Stays in code
    // (not widgets.css): the bare selectors must apply to THIS menu tree
    // only — screen-wide they would restyle every menu including combobox
    // popups, and submenus are separate CSS toplevels an ID can't reach.
    // Parse once per process (repeated CSS parsing crashed on Windows).
    {
        static const auto compactCss = []() {
            auto p = Gtk::CssProvider::create();
            p->load_from_data(
                "menuitem { padding: 2px 8px; min-height: 0; }"
                "menuitem label { font-size: 0.88em; }"
                "separator { margin: 1px 0; }");
            return p;
        }();
        std::function<void(Gtk::Widget*)> applyDeep = [&applyDeep](Gtk::Widget* w) {
            w->get_style_context()->add_provider(compactCss, GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 200);
            if (auto* menuItem = dynamic_cast<Gtk::MenuItem*>(w)) {
                if (auto* sub = menuItem->get_submenu()) {
                    applyDeep(sub);
                }
            }
            if (auto* container = dynamic_cast<Gtk::Container*>(w)) {
                for (auto* child : container->get_children()) {
                    applyDeep(child);
                }
            }
        };
        applyDeep(pmenu);
    }

    pmenu->show_all ();

    // Collapse separator runs: hidden identity sections leave their old
    // separators behind, which would otherwise stack into multiple lines.
    {
        bool lastWasSeparator = true;  // also hides leading separators
        Gtk::Widget* pendingSeparator = nullptr;
        for (auto* child : pmenu->get_children()) {
            const bool isSeparator = dynamic_cast<Gtk::SeparatorMenuItem*>(child) != nullptr;
            if (!isSeparator && !child->get_visible()) {
                continue;  // hidden identity items don't break separator runs
            }
            if (isSeparator) {
                if (lastWasSeparator) {
                    child->set_no_show_all(true);
                    child->hide();
                } else {
                    lastWasSeparator = true;
                    pendingSeparator = child;
                }
            } else {
                lastWasSeparator = false;
                pendingSeparator = nullptr;
            }
        }
        // A separator with nothing visible after it is just a trailing line
        if (pendingSeparator) {
            pendingSeparator->set_no_show_all(true);
            pendingSeparator->hide();
        }
    }

    /***********************
     * Accelerators
     * *********************/
    pmaccelgroup = Gtk::AccelGroup::create ();
    pmenu->set_accel_group (pmaccelgroup);
    selall->add_accelerator ("activate", pmenu->get_accel_group(), GDK_KEY_a, Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
    trash->add_accelerator ("activate", pmenu->get_accel_group(), GDK_KEY_Delete, (Gdk::ModifierType)0, Gtk::ACCEL_VISIBLE);
    untrash->add_accelerator ("activate", pmenu->get_accel_group(), GDK_KEY_Delete, Gdk::SHIFT_MASK, Gtk::ACCEL_VISIBLE);
    open->add_accelerator ("activate", pmenu->get_accel_group(), GDK_KEY_Return, (Gdk::ModifierType)0, Gtk::ACCEL_VISIBLE);
    if (options.inspectorWindow)
        inspect->add_accelerator ("activate", pmenu->get_accel_group(), GDK_KEY_f, (Gdk::ModifierType)0, Gtk::ACCEL_VISIBLE);
    develop->add_accelerator ("activate", pmenu->get_accel_group(), GDK_KEY_B, Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
    developfast->add_accelerator ("activate", pmenu->get_accel_group(), GDK_KEY_B, Gdk::CONTROL_MASK | Gdk::SHIFT_MASK, Gtk::ACCEL_VISIBLE);
    copyprof->add_accelerator ("activate", pmenu->get_accel_group(), GDK_KEY_C, Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
    pasteprof->add_accelerator ("activate", pmenu->get_accel_group(), GDK_KEY_V, Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
    partpasteprof->add_accelerator ("activate", pmenu->get_accel_group(), GDK_KEY_V, Gdk::CONTROL_MASK | Gdk::SHIFT_MASK, Gtk::ACCEL_VISIBLE);
    copyTo->add_accelerator ("activate", pmenu->get_accel_group(), GDK_KEY_C, Gdk::CONTROL_MASK | Gdk::SHIFT_MASK, Gtk::ACCEL_VISIBLE);
    moveTo->add_accelerator ("activate", pmenu->get_accel_group(), GDK_KEY_M, Gdk::CONTROL_MASK | Gdk::SHIFT_MASK, Gtk::ACCEL_VISIBLE);

    // Bind to event handlers
    open->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), open));

    if (options.inspectorWindow) {
        inspect->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), inspect));
    }

    for (int i = 0; i < 2; i++) {
        sortOrder[i]->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), sortOrder[i]));
    }

    for (int i = 0; i < Options::SORT_METHOD_COUNT; i++) {
        sortMethod[i]->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), sortMethod[i]));
    }

    for (int i = 0; i < 6; i++) {
        rank[i]->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), rank[i]));
    }

    for (int i = 0; i < 6; i++) {
        colorlabel[i]->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), colorlabel[i]));
    }

    pickFlag->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), pickFlag));
    rejectFlag->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), rejectFlag));
    unflagFlag->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), unflagFlag));

    for (size_t i = 0; i < mMenuExtProgs.size(); i++) {
        amiExtProg[i]->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), amiExtProg[i]));
    }

    if (miOpenDefaultViewer) {
        miOpenDefaultViewer->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), miOpenDefaultViewer));
    }

    trash->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), trash));
    untrash->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), untrash));
    develop->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), develop));
    developfast->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), developfast));
    saveImage->signal_activate().connect ([this]() { m_save_image_requested.emit(); });
    if (editExternal) {
        editExternal->signal_activate().connect([this]() { m_external_editor_requested.emit(); });
    }
    rename->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), rename));
    remove->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), remove));
    removeInclProc->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), removeInclProc));
    selall->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), selall));
    copyTo->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), copyTo));
    moveTo->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), moveTo));
    copyprof->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), copyprof));
    pasteprof->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), pasteprof));
    partpasteprof->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), partpasteprof));
    applyprof->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), applyprof));
    applypartprof->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), applypartprof));
    resetdefaultprof->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), resetdefaultprof));
    clearprof->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), clearprof));
    cachemenu->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), cachemenu));
    aiDenoise->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), aiDenoise));
    autoGrade->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), autoGrade));
    autoGradeFilm->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), autoGradeFilm));
    autoGradedFilm->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), autoGradedFilm));
    auto* autoEditSubmenu = dynamic_cast<Gtk::Menu*>(autoEditMenu->get_submenu());
    const auto armAutoEditHoverTracking = [this, autoEditSubmenu]() {
        if (!autoEditSubmenu) {
            return;
        }
        // Gtk occasionally misses submenu crossing/prelight events on native
        // Windows popups. Track the actual GDK pointer while this submenu is
        // open so Film Lab highlights and previews on the first hover.
        autoEditHoverTrackingConnection_.disconnect();
        autoEditHoverTrackingConnection_ = Glib::signal_timeout().connect(
            [this, autoEditSubmenu]() -> bool {
                if (!pmenu->get_visible()) {
                    return false;
                }
                if (!autoEditSubmenu->get_visible()) {
                    return true;
                }

                auto display = autoEditSubmenu->get_display();
                if (!display) {
                    return true;
                }
                auto seat = display->get_default_seat();
                auto device = seat ? seat->get_pointer() : Glib::RefPtr<Gdk::Device>();
                if (!device) {
                    return true;
                }

                const auto pointerIsOver = [&device](Gtk::MenuItem* menuItem) {
                    auto window = menuItem->get_window();
                    if (!window) {
                        return false;
                    }

                    int pointerX = 0;
                    int pointerY = 0;
                    Gdk::ModifierType modifiers;
                    window->get_device_position(device, pointerX, pointerY, modifiers);
                    const auto allocation = menuItem->get_allocation();
                    return pointerX >= allocation.get_x()
                        && pointerY >= allocation.get_y()
                        && pointerX < allocation.get_x() + allocation.get_width()
                        && pointerY < allocation.get_y() + allocation.get_height();
                };

                Gtk::MenuItem* hoveredItem = pointerIsOver(autoGradedFilm)
                    ? static_cast<Gtk::MenuItem*>(autoGradedFilm)
                    : pointerIsOver(autoGradeFilm)
                      ? static_cast<Gtk::MenuItem*>(autoGradeFilm)
                      : pointerIsOver(autoGrade)
                        ? static_cast<Gtk::MenuItem*>(autoGrade)
                        : nullptr;
                if (hoveredItem) {
                    gtk_menu_shell_select_item(
                        GTK_MENU_SHELL(autoEditSubmenu->gobj()),
                        GTK_WIDGET(hoveredItem->gobj()));
                    startAutoEditHoverPreview(hoveredItem);
                }
                return true;
            },
            35,
            G_PRIORITY_DEFAULT_IDLE);
    };
    // The submenu opens two ways: keyboard/pointer selection of the parent
    // item, and the inline "Auto looks" icon's hover-menu, which calls
    // popup_at_widget and never fires the parent's select signal. The
    // pointer poll is the only reliable hover source on native Windows
    // popups, so arm it from the submenu's own map signal - that fires for
    // every opening path - and keep the select hook for redundancy (arming
    // twice is safe: it replaces the previous poll connection).
    autoEditMenu->signal_select().connect(armAutoEditHoverTracking);
    if (autoEditSubmenu) {
        autoEditSubmenu->signal_map().connect(armAutoEditHoverTracking);
    }
    autoGrade->signal_select().connect(sigc::bind(sigc::mem_fun(*this, &FileBrowser::startAutoEditHoverPreview), autoGrade));
    autoGradeFilm->signal_select().connect(sigc::bind(sigc::mem_fun(*this, &FileBrowser::startAutoEditHoverPreview), autoGradeFilm));
    autoGradedFilm->signal_select().connect(sigc::bind(sigc::mem_fun(*this, &FileBrowser::startAutoEditHoverPreview), autoGradedFilm));
    const auto connectAutoEditHoverEvents = [this](Gtk::MenuItem* item) {
        item->add_events(Gdk::ENTER_NOTIFY_MASK | Gdk::POINTER_MOTION_MASK);
        item->signal_enter_notify_event().connect([this, item](GdkEventCrossing*) -> bool {
            startAutoEditHoverPreview(item);
            return false;
        });
        item->signal_motion_notify_event().connect([this, item](GdkEventMotion*) -> bool {
            startAutoEditHoverPreview(item);
            return false;
        });
    };
    connectAutoEditHoverEvents(autoGrade);
    connectAutoEditHoverEvents(autoGradeFilm);
    connectAutoEditHoverEvents(autoGradedFilm);
    pmenu->signal_deactivate().connect([this]() {
        autoEditHoverTrackingConnection_.disconnect();
        cancelAutoEditHoverPreview(nullptr, true);
    });
    autoLevel->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), autoLevel));
    duplicate->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuItemActivated), duplicate));

    addToAlbum->signal_activate().connect([this]() {
        if (!addToAlbumSetter_) return;

        Glib::ustring selectedFile;
        {
            MYREADERLOCK(l, entryRW);
            if (selected.size() == 1) {
                selectedFile = static_cast<FileBrowserEntry*>(selected[0])->filename;
            }
        }

        if (!selectedFile.empty()) {
            addToAlbumSetter_(selectedFile);
        }
    });

    openSourceFolder_->signal_activate().connect([this]() {
        if (!sourceFolderOpener_) return;
        Glib::ustring fname;
        {
            MYREADERLOCK(l, entryRW);
            if (selected.size() == 1) {
                fname = (static_cast<FileBrowserEntry*>(selected[0]))->filename;
            }
        }
        if (!fname.empty()) {
            // After the lock: navigating rebuilds the entries.
            Glib::signal_idle().connect_once([this, fname]() { sourceFolderOpener_(fname); });
        }
    });

    setAlbumCover->signal_activate().connect([this]() {
        if (!albumCoverSetter_) return;
        MYREADERLOCK(l, entryRW);
        if (selected.size() == 1) {
            Glib::ustring fname = (static_cast<FileBrowserEntry*>(selected[0]))->filename;
            albumCoverSetter_(fname);
        }
    });

    // A separate pop-up menu for Color Labels
    int c = 0;
    pmenuColorLabels = new Gtk::Menu();

    static const std::array<const char*, 6> popClabelIcons = {
        "circle-empty-gray-small", "label-red-small", "label-yellow-small",
        "label-green-small", "label-blue-small", "label-purple-small"
    };
    for (int i = 0; i <= 5; i++) {
        pmenuColorLabels->attach(*Gtk::manage(colorlabel_pop[i] = new MyImageMenuItem(M(Glib::ustring::compose("%1%2", "FILEBROWSER_POPUPCOLORLABEL", i)), popClabelIcons[i])), 0, 1, c, c + 1);
        c++;
    }

    pmenuColorLabels->show_all();

    // Has to be located after creation of applyprof and applypartprof
    updateProfileList ();

    // Bind to event handlers
    for (int i = 0; i <= 5; i++) {
        colorlabel_pop[i]->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::menuColorlabelActivated), colorlabel_pop[i]));
    }

#ifdef _WIN32
    // STEEP_MENU_SELFTEST=1: autonomously reproduce the flag-row
    // hide/reshow popup cycle and dump true screen pixels (CAPTUREBLT
    // catches layered menu windows) plus widget states to %TEMP%.
    // Diagnostic-only; inert without the env var.
    if (g_getenv("STEEP_MENU_SELFTEST") || g_getenv("STEEP_MENU_WATCH")) {
        auto dump = [this](const char* tag) {
            const std::string logPath = Glib::get_tmp_dir() + "/steep_menu_log.txt";
            FILE* log = fopen(logPath.c_str(), "a");
            auto win = pmenu->get_window();
            if (!win) {
                if (log) { fprintf(log, "[%s] no window\n", tag); fclose(log); }
                return;
            }
            HWND hwnd = (HWND)GDK_WINDOW_HWND(win->gobj());
            // Only synthetic (event-less) popups can open BELOW the main
            // window; raise those so the grab captures the menu. Real
            // popups are already topmost — leave their z-order alone.
            if (g_getenv("STEEP_MENU_SELFTEST")) {
                SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                Sleep(60);
            }
            RECT r;
            GetWindowRect(hwnd, &r);
            const int w = r.right - r.left, h = r.bottom - r.top;
            HDC sdc = GetDC(nullptr);
            HDC mdc = CreateCompatibleDC(sdc);
            HBITMAP bmp = CreateCompatibleBitmap(sdc, w, h);
            SelectObject(mdc, bmp);
            BitBlt(mdc, 0, 0, w, h, sdc, r.left, r.top, SRCCOPY | CAPTUREBLT);
            BITMAPINFO bi = {};
            bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
            bi.bmiHeader.biWidth = w;
            bi.bmiHeader.biHeight = -h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            auto surf = Cairo::ImageSurface::create(Cairo::FORMAT_RGB24, w, h);
            GetDIBits(mdc, bmp, 0, h, surf->get_data(), &bi, DIB_RGB_COLORS);
            surf->mark_dirty();
            // GTK's own belief of the same instant: offscreen widget draw
            // (must run on the GUI thread; it is small and fast).
            Gtk::Allocation ma = pmenu->get_allocation();
            auto ws = Cairo::ImageSurface::create(
                Cairo::FORMAT_ARGB32,
                std::max(1, ma.get_width()), std::max(1, ma.get_height()));
            {
                auto wcr = Cairo::Context::create(ws);
                steepui::setSource(wcr, themeColor(*pmenu, "steep_surface_3", Gdk::RGBA("#2e3340")), 1.0);
                wcr->paint();
                gtk_widget_draw(GTK_WIDGET(pmenu->gobj()), wcr->cobj());
            }
            // PNG encoding is the slow part — keep it off the GUI thread.
            steep::runBackground([surf, ws, tagStr = std::string(tag)]() {
                surf->write_to_png(Glib::get_tmp_dir() + "/steep_menu_" + tagStr + ".png");
                ws->write_to_png(Glib::get_tmp_dir() + "/steep_menu_" + tagStr + "_widget.png");
            });
            DeleteObject(bmp);
            DeleteDC(mdc);
            ReleaseDC(nullptr, sdc);
            if (log) {
                fprintf(log, "[%s] hwnd=%p hwndVisible=%d rect=(%ld,%ld %dx%d)\n",
                        tag, (void*)hwnd, (int)IsWindowVisible(hwnd), r.left, r.top, w, h);
                int i = 0;
                for (Gtk::Widget* slot : {inlineFlagPickIcon_, inlineFlagUnflagIcon_, inlineFlagRejectIcon_}) {
                    Gtk::Allocation a = slot->get_allocation();
                    Gtk::Widget* img = dynamic_cast<Gtk::Bin*>(slot)
                        ? static_cast<Gtk::Bin*>(slot)->get_child() : nullptr;
                    Gtk::Allocation ia = img ? img->get_allocation() : Gtk::Allocation();
                    int minW = -1, natW = -1, minH = -1, natH = -1;
                    int st = -1, sw = -1, sh = -1;
                    double dsx = 0.0, dsy = 0.0;
                    if (img) {
                        img->get_preferred_width(minW, natW);
                        img->get_preferred_height(minH, natH);
                        GtkImage* gi = GTK_IMAGE(img->gobj());
                        st = (int)gtk_image_get_storage_type(gi);
                        if (st == GTK_IMAGE_SURFACE) {
                            cairo_surface_t* cs = nullptr;
                            g_object_get(gi, "surface", &cs, nullptr);
                            if (cs) {
                                sw = cairo_image_surface_get_width(cs);
                                sh = cairo_image_surface_get_height(cs);
                                cairo_surface_get_device_scale(cs, &dsx, &dsy);
                                cairo_surface_destroy(cs);
                            }
                        }
                    }
                    fprintf(log,
                        "[%s] slot%d vis=%d map=%d a=(%d,%d %dx%d) img map=%d a=(%d,%d %dx%d) op=%.2f pref=(%d/%d x %d/%d) st=%d surf=%dx%d ds=(%.2f,%.2f)\n",
                        tag, i++, (int)slot->get_visible(), (int)slot->get_mapped(),
                        a.get_x(), a.get_y(), a.get_width(), a.get_height(),
                        img ? (int)img->get_mapped() : -1,
                        ia.get_x(), ia.get_y(), ia.get_width(), ia.get_height(),
                        img ? img->get_opacity() : -1.0,
                        minW, natW, minH, natH, st, sw, sh, dsx, dsy);
                }
                fclose(log);
            }
        };
        // STEEP_MENU_WATCH: dump on every REAL popup (map), once, with
        // rolling ids — reproduce the artifact by hand and the dumps
        // capture screen truth vs GTK's render at the same instant.
        if (g_getenv("STEEP_MENU_WATCH")) {
            auto watchCount = std::make_shared<int>(0);
            pmenu->signal_map().connect([this, watchCount, dump]() {
                const int id = ++(*watchCount);
                Glib::signal_timeout().connect_once([this, id, dump]() {
                    if (pmenu->get_mapped()) {
                        dump(("w" + std::to_string(id)).c_str());
                    }
                }, 450);
            });
        }

        if (g_getenv("STEEP_MENU_SELFTEST")) {
        auto stage = std::make_shared<int>(0);
        // Vary the popup position per stage: a same-rect re-popup never
        // gets a configure event, so GTK's freeze-until-configure keeps
        // the window from ever painting — a real pathology, but not the
        // user's (real popups open at the moving pointer).
        auto popupAt = [this](int xOff) {
            Gdk::Rectangle r(40 + xOff, 40, 1, 1);
            pmenu->popup_at_rect(get_window(), r,
                                 Gdk::GRAVITY_SOUTH_WEST,
                                 Gdk::GRAVITY_NORTH_WEST, nullptr);
        };
        auto pickImage = [this]() -> Gtk::Widget* {
            auto* bin = dynamic_cast<Gtk::Bin*>(inlineFlagPickIcon_);
            return bin ? bin->get_child() : nullptr;
        };
        Glib::signal_timeout().connect([this, stage, dump, popupAt, pickImage]() -> bool {
            switch (*stage) {
            case 0:
                if (!get_mapped()) {
                    return true;  // wait for the browser to be on screen
                }
                popupAt(0);
                break;
            case 1:
                dump("s1_all");
                pmenu->popdown();
                inlineFlagPickIcon_->set_visible(false);
                break;
            case 2:
                popupAt(60);
                break;
            case 3:
                dump("s2_pickhidden");
                pmenu->popdown();
                inlineFlagPickIcon_->set_visible(true);
                inlineFlagUnflagIcon_->set_visible(false);
                break;
            case 4:
                popupAt(120);
                break;
            case 5:
                dump("s3_reshown");
                // simulate the pointer poll raising the icon under the
                // pointer, exactly like setHover does
                if (auto* img = pickImage()) {
                    img->set_opacity(1.0);
                    inlineFlagPickIcon_->queue_draw();
                }
                break;
            case 6:
                dump("s4_hover_on");
                if (auto* img = pickImage()) {
                    img->set_opacity(0.65);
                    inlineFlagPickIcon_->queue_draw();
                }
                break;
            case 7:
                dump("s5_hover_off");
                pmenu->popdown();
                inlineFlagUnflagIcon_->set_visible(true);
                return false;
            }
            ++(*stage);
            return true;
        }, 700);
        }
    }
#endif
}

FileBrowser::~FileBrowser ()
{
    photoTagsConnection_.disconnect();
    recentTagsPopover_.reset();
    autoEditHoverTrackingConnection_.disconnect();
    cancelAutoEditHoverPreview(nullptr, false);
    if (autoEditBatchCancel_) {
        autoEditBatchCancel_->store(true, std::memory_order_release);
    }
    autoEditHoverPool_.reset();
    autoEditBatchPool_.reset();
    if (autoLevelCancel_) {
        autoLevelCancel_->store(true, std::memory_order_release);
    }
    autoLevelPollConnection_.disconnect();
    if (autoLevelDone_.valid()) {
        autoLevelDone_.get();
    }
    if (autoCullCancel_) {
        autoCullCancel_->store(true, std::memory_order_release);
    }
    autoCullPollConnection_.disconnect();
    if (autoCullDone_.valid()) {
        autoCullDone_.get();
    }
    autoCullUndo_.clear();

    // Flush any deferred rating persistence synchronously so no rank/label/
    // pick change is lost on teardown.
    persistConn_.disconnect();
    while (!persistQueue_.empty()) {
        Thumbnail* thm = persistQueue_.front();
        persistQueue_.pop_front();
        thm->updateCache();
        thm->decreaseRef();
    }
    idle_register.destroy();

    // Cancel deferred deletion callback and flush remaining entries
    deletionConnection_.disconnect();
    for (auto* entry : pendingDeletion_) {
        delete entry;
    }
    pendingDeletion_.clear();

    ProfileStore::getInstance()->removeListener(this);
    delete pmenu;
    delete pmenuColorLabels;
    copySettingsPopover_.reset();
    delete inlineCopySettingsMenu_;
    delete inlineApplyMenu_;
    delete inlineTipWindow_;
    delete[] amiExtProg;
}

std::vector<Glib::ustring> FileBrowser::selectedTagPaths_()
{
    std::vector<Glib::ustring> paths;
    MYREADERLOCK(lock, entryRW);
    paths.reserve(selected.size());
    for (auto* entry : selected) paths.push_back(entry->filename);
    return paths;
}

void FileBrowser::rebuildPhotoTagsMenu_()
{
    const auto paths = std::make_shared<const std::vector<Glib::ustring>>(selectedTagPaths_());
    for (auto* child : photoTagsMenu_->get_children()) photoTagsMenu_->remove(*child);
    const auto definitions = PhotoTags::instance().definitions();
    std::map<std::string, size_t> counts;
    for (const auto& path : *paths) for (const auto& key : PhotoTags::instance().tags(path)) ++counts[key];
    auto* heading = Gtk::manage(new Gtk::MenuItem(Glib::ustring::compose(M("TAGS_SELECTION"), paths->size())));
    heading->set_sensitive(false);
    photoTagsMenu_->append(*heading);
    const auto recentTags = PhotoTags::instance().recentTags();
    if (!recentTags.empty()) {
        auto* recent = Gtk::manage(new Gtk::MenuItem(M("TAGS_RECENT")));
        auto* recentMenu = Gtk::manage(new Gtk::Menu());
        const auto last = PhotoTags::instance().lastAppliedTags();
        if (!last.empty()) {
            auto* repeat = Gtk::manage(new Gtk::MenuItem(M("TAGS_REPEAT_LAST")));
            repeat->signal_activate().connect([this, paths, last]() {
                applyPhotoTags(dynamic_cast<Gtk::Window*>(get_toplevel()), *paths, last);
            });
            recentMenu->append(*repeat);
            recentMenu->append(*Gtk::manage(new Gtk::SeparatorMenuItem()));
        }
        for (const auto& key : recentTags) {
            const auto d = definitions.find(key);
            if (d == definitions.end()) continue;
            auto* item = Gtk::manage(new Gtk::MenuItem(d->second.name));
            item->set_tooltip_text(d->second.description);
            item->signal_activate().connect([this, paths, key]() {
                applyPhotoTags(dynamic_cast<Gtk::Window*>(get_toplevel()), *paths, {key});
            });
            recentMenu->append(*item);
        }
        recentMenu->show_all();
        recent->set_submenu(*recentMenu);
        photoTagsMenu_->append(*recent);
    }
    photoTagsMenu_->append(*Gtk::manage(new Gtk::SeparatorMenuItem()));
    for (const auto& d : definitions) {
        auto* item = Gtk::manage(new Gtk::CheckMenuItem(Glib::ustring::compose("%1  (%2/%3)", d.second.name, counts[d.first], paths->size())));
        item->set_active(!paths->empty() && counts[d.first] == paths->size());
        item->set_inconsistent(counts[d.first] > 0 && counts[d.first] < paths->size());
        item->set_tooltip_text(d.second.description + "\n" + M("TAGS_QUICK_HINT"));
        item->signal_activate().connect([this, paths, key = d.first, item]() {
            // A mixed selection always adds the tag; only a fully checked row removes it.
            const bool add = item->get_inconsistent() || item->get_active();
            applyPhotoTags(dynamic_cast<Gtk::Window*>(get_toplevel()), *paths,
                           add ? PhotoTags::Tags{key} : PhotoTags::Tags{},
                           add ? PhotoTags::Tags{} : PhotoTags::Tags{key});
        });
        photoTagsMenu_->append(*item);
    }
    photoTagsMenu_->append(*Gtk::manage(new Gtk::SeparatorMenuItem()));
    auto* manage = Gtk::manage(new Gtk::MenuItem(M("TAGS_MANAGE")));
    manage->signal_activate().connect([this, paths]() {
        editPhotoTags(dynamic_cast<Gtk::Window*>(get_toplevel()), *paths);
    });
    photoTagsMenu_->append(*manage);
    for (auto* child : photoTagsMenu_->get_children()) child->show_all();
}

void FileBrowser::showRecentPhotoTags_()
{
    const auto paths = std::make_shared<const std::vector<Glib::ustring>>(selectedTagPaths_());
    if (paths->empty()) return;
    if (!recentTagsPopover_) recentTagsPopover_ = std::make_unique<steepui::ListPopover>(*this);
    recentTagsPopover_->clear();
    const auto definitions = PhotoTags::instance().definitions();
    const auto last = PhotoTags::instance().lastAppliedTags();
    if (!last.empty()) {
        Glib::ustring names;
        for (const auto& key : last) {
            const auto it = definitions.find(key);
            if (it == definitions.end()) continue;
            if (!names.empty()) names += " · ";
            names += it->second.name;
        }
        auto* repeat = recentTagsPopover_->addItem(M("TAGS_REPEAT_LAST"), [this, paths, last]() {
            recentTagsPopover_->popdown();
            applyPhotoTags(dynamic_cast<Gtk::Window*>(get_toplevel()), *paths, last);
        });
        repeat->set_tooltip_text(names);
        recentTagsPopover_->addSeparator();
    }
    for (const auto& key : PhotoTags::instance().recentTags()) {
        const auto d = definitions.find(key);
        if (d == definitions.end()) continue;
        auto* row = recentTagsPopover_->addItem(d->second.name, [this, paths, key]() {
            recentTagsPopover_->popdown();
            applyPhotoTags(dynamic_cast<Gtk::Window*>(get_toplevel()), *paths, {key});
        });
        row->set_tooltip_text(d->second.description);
    }
    int x = 0, y = 0;
    get_pointer(x, y);
    recentTagsPopover_->set_pointing_to(Gdk::Rectangle(x, y, 1, 1));
    recentTagsPopover_->show_all();
    recentTagsPopover_->popup();
}

void FileBrowser::rightClicked ()
{
    autoEditHoverRecipe_.reset();
    const bool hasRecentTags = !PhotoTags::instance().recentTags().empty();
    {
        MYREADERLOCK(l, entryRW);
        editTagsItem_->set_sensitive(!selected.empty());
        if (recentTagsIcon_) recentTagsIcon_->set_visible(!selected.empty() && hasRecentTags);

        trash->set_sensitive (false);
        untrash->set_sensitive (false);

        for (size_t i = 0; i < selected.size(); i++)
            if ((static_cast<FileBrowserEntry*>(selected[i]))->thumbnail->getTrashed()) {
                untrash->set_sensitive (true);
                break;
            }

        for (size_t i = 0; i < selected.size(); i++)
            if (!(static_cast<FileBrowserEntry*>(selected[i]))->thumbnail->getTrashed()) {
                trash->set_sensitive (true);
                break;
            }

        pasteprof->set_sensitive (clipboard.hasProcParams());
        partpasteprof->set_sensitive (clipboard.hasProcParams());
        copyprof->set_sensitive (selected.size() == 1);
        clearprof->set_sensitive (!selected.empty());
        copyTo->set_sensitive (!selected.empty());
        moveTo->set_sensitive (!selected.empty());
        autoEditMenu->set_sensitive(!quickActionRunning_ && !selected.empty());
        autoLevel->set_sensitive(!quickActionRunning_ && !selected.empty());
    }

    // Save-image and external-editor live in the inline Actions row now;
    // their identity items stay hidden in every mode.
    saveImage->hide();
    if (editExternal) {
        editExternal->hide();
    }

    // "Set as album cover" — only when viewing an album and exactly one image is selected
    {
        MYREADERLOCK(l2, entryRW);
        // The inline actions-row icon replaces the old menu item; it only
        // appears when a target album has actually been configured.
        if (inlineAddToAlbumIcon_) {
            const bool available = addToAlbumSetter_
                && (!addToAlbumAvailable_ || addToAlbumAvailable_())
                && selected.size() == 1;
            inlineAddToAlbumIcon_->set_visible(available);
        }

        // Flag icons: offer only the transitions that would change
        // something — an icon hides when every selected image already
        // carries that pick state.
        {
            // Empty selection degrades to the unflagged default.
            bool anyNotPicked = selected.empty(), anyNotUnflagged = false, anyNotRejected = selected.empty();
            for (const auto entry : selected) {
                const int pick = entry->thumbnail ? entry->thumbnail->getPick() : 0;
                anyNotPicked   |= pick != 1;
                anyNotUnflagged |= pick != 0;
                anyNotRejected |= pick != -1;
            }
            if (inlineFlagPickIcon_) {
                inlineFlagPickIcon_->set_visible(anyNotPicked);
            }
            if (inlineFlagUnflagIcon_) {
                inlineFlagUnflagIcon_->set_visible(anyNotUnflagged);
            }
            if (inlineFlagRejectIcon_) {
                inlineFlagRejectIcon_->set_visible(anyNotRejected);
            }
        }

        if (isInAlbumMode_ && isInAlbumMode_() && selected.size() == 1) {
            setAlbumCover->show();
        } else {
            setAlbumCover->hide();
        }

        // Offered when the photo's own folder is not the one on show:
        // global scope, albums, subfolders listed recursively.
        openSourceFolder_->set_visible(selected.size() == 1 && sourceFolderElsewhere_
            && sourceFolderElsewhere_(static_cast<FileBrowserEntry*>(selected[0])->filename));
    }

    pmenu->popup (3, this->eventTime);
}

void FileBrowser::doubleClicked (ThumbBrowserEntryBase* entry)
{

    if (tbl && entry) {
        openRequested({static_cast<FileBrowserEntry*>(entry)});
    }
}

void FileBrowser::addEntry (FileBrowserEntry* entry)
{
    const unsigned int sid = session_id();

    idle_register.add(
        [this, entry, sid]() -> bool
        {
            if (sid != session_id()) {
                delete entry;
            } else {
                addEntry_(entry);
            }

            return false;
        }
    );
}

void FileBrowser::reserveEntries (std::size_t additionalEntries)
{
    if (additionalEntries == 0) {
        return;
    }

    MYWRITERLOCK(l, entryRW);
    const std::size_t target = fd.size() + additionalEntries;
    fd.reserve(target);
    entryKeys_.reserve(target);
    entriesByKey_.reserve(target);
    if (filter.showOriginal) {
        originalFamilies_.reserve(target);
    }
}

void FileBrowser::addOriginalFamilyEntry_(ThumbBrowserEntryBase* entry)
{
    originalFamilies_[originalFamilyKeyForEntry(static_cast<FileBrowserEntry*>(entry))].push_back(entry);
}

void FileBrowser::ensureOriginalFamiliesCurrent_()
{
    if (originalFamiliesCurrent_) {
        return;
    }

    originalFamilies_.clear();
    originalFamilies_.reserve(fd.size());

    for (auto* entry : fd) {
        addOriginalFamilyEntry_(entry);
    }

    originalFamiliesCurrent_ = true;
}

void FileBrowser::clearOriginalMarks_()
{
    for (auto* entry : fd) {
        entry->setOriginal(nullptr);
    }

    originalFamilies_.clear();
    originalFamilies_.rehash(0);
    originalFamiliesCurrent_ = false;
}

void FileBrowser::markEntryIndexDirty_()
{
    entryIndex_.clear();
}

void FileBrowser::startAutoEditHoverPreview(Gtk::MenuItem* item)
{
    const auto itemName = [this](Gtk::MenuItem* which) -> const char* {
        return which == autoGradedFilm ? "gradedFilm"
            : which == autoGradeFilm ? "gradeFilm"
            : which == autoGrade ? "grade"
            : which == autoEditMenu ? "parent"
            : which ? "other" : "null";
    };

    if (!item || quickActionRunning_) {
        fileBrowserPerfLog("[autoEditHover] enter item=%s REJECT quickAction=%d\n",
                           itemName(item), quickActionRunning_ ? 1 : 0);
        return;
    }
    // Native popup themes may clear GTK's implicit prelight between motion
    // events. Reassert it before the same-item early return as well.
    item->set_state_flags(Gtk::STATE_FLAG_PRELIGHT, false);
    if (autoEditHoverItem_ == item
            && (autoEditHoverDelayConnection_.connected()
                || autoEditHoverInFlight_
                || !autoEditHoverPreviewFile_.empty())) {
        fileBrowserPerfLog(
            "[autoEditHover] enter item=%s LATCHED delay=%d inflight=%d preview='%s'\n",
            itemName(item),
            autoEditHoverDelayConnection_.connected() ? 1 : 0,
            autoEditHoverInFlight_ ? 1 : 0,
            autoEditHoverPreviewFile_.c_str());
        return;
    }

    fileBrowserPerfLog("[autoEditHover] enter item=%s ARM (was item=%s)\n",
                       itemName(item), itemName(autoEditHoverItem_));
    cancelAutoEditHoverPreview(nullptr, true);
    autoEditHoverItem_ = item;

    autoEditHoverDelayConnection_ = Glib::signal_timeout().connect(
        [this, item]() -> bool {
            if (autoEditHoverItem_ != item || quickActionRunning_) {
                fileBrowserPerfLog("[autoEditHover] delay DROPPED itemChanged=%d quickAction=%d\n",
                                   autoEditHoverItem_ != item ? 1 : 0,
                                   quickActionRunning_ ? 1 : 0);
                return false;
            }

            FileBrowserEntry* entry = nullptr;
            {
                MYREADERLOCK(l, entryRW);
                if (!selected.empty()) {
                    entry = static_cast<FileBrowserEntry*>(selected.back());
                }
            }
            if (!entry || !entry->thumbnail || !autoEditHoverPool_) {
                autoEditHoverItem_ = nullptr;
                autoEditHoverInFlight_ = false;
                return false;
            }

            const AutoEditMode mode = item == autoGradedFilm
                ? AutoEditMode::GradedFilm
                : item == autoGradeFilm
                 ? AutoEditMode::GradeFilm
                 : item == autoGrade
                  ? AutoEditMode::Grade
                  : AutoEditMode::Neutral;
            fileBrowserPerfLog(
                "[autoEditHover] start mode=%s file=%s\n",
                autoEditModeName(mode),
                entry->filename.c_str());
            const auto desired = entry->getDesiredPreviewSize();
            const Glib::ustring filename = entry->filename;
            Thumbnail* const thumbnail = entry->thumbnail;
            thumbnail->increaseRef();
            const unsigned generation = autoEditHoverGeneration_->fetch_add(1, std::memory_order_acq_rel) + 1;
            const auto generationState = autoEditHoverGeneration_;
            autoEditHoverInFlight_ = true;

            const auto held = std::shared_ptr<Thumbnail>(thumbnail, [](Thumbnail* p) { p->decreaseRef(); });
            autoEditHoverRecipe_ = std::make_shared<HoverRecipe>(*thumbnail, mode, steepAutoLook(), autoEditHoverRecipe_);
            autoEditHoverPool_->push([this, generationState, generation, mode, desired, filename, held, recipe = autoEditHoverRecipe_]() {
                if (generationState->load(std::memory_order_acquire) != generation) {
                    return;
                }

                // Keep the full analysis base through the tile render.
                // The captured reference outlives this guard on every exit.
                Thumbnail::BaseHold keepBase(held.get());
                rtengine::procparams::ProcParams params;
                try {
                    const auto sourceParams = held->getProcParamsCopy();
                    if (generationState->load(std::memory_order_acquire) != generation) {
                        return;
                    }
                    recipe->resolve(*held, sourceParams, params, true);
                } catch (...) {
                    idle_register.add([this, generationState, generation]() {
                        if (generationState->load(std::memory_order_acquire) == generation) {
                            autoEditHoverInFlight_ = false;
                            autoEditHoverItem_ = nullptr;
                        }
                        return false;
                    });
                    return;
                }
                if (generationState->load(std::memory_order_acquire) != generation) {
                    return;
                }

                // Start the full editor preview as soon as the parameters are
                // ready. Thumbnail rendering continues independently below.
                auto editorParams = params;
                idle_register.add(
                    [this, generationState, generation, filename, editorParams = std::move(editorParams)]() -> bool {
                        if (generationState->load(std::memory_order_acquire) != generation) {
                            return false;
                        }

                        const bool editorApplied = tbl
                            && tbl->transientEditPreviewRequested(filename, &editorParams, false);
                        fileBrowserPerfLog(
                            "[autoEditHover] editor-preview %s file=%s\n",
                            editorApplied ? "applied" : "no-matching-editor",
                            filename.c_str());
                        // Only an editor that actually took the preview may
                        // claim the "already showing" latch. Setting it here
                        // unconditionally - before the thumbnail render even
                        // finished - wedged the hover: a first-attempt render
                        // failure left nothing visible while the same-item
                        // guard blocked every re-hover until the pointer
                        // visited a different item.
                        if (editorApplied) {
                            autoEditHoverPreviewFile_ = filename;
                        }
                        return false;
                    });

                if (generationState->load(std::memory_order_acquire) != generation) {
                    return;
                }
                double scale = 1.0;
                const int previewHeight = desired.first.scaleToDevice(desired.second).height;
                rtengine::IImage8* image = held->processFullThumbImage(params, previewHeight, scale);

                if (!image || generationState->load(std::memory_order_acquire) != generation) {
                    delete image;

                    // A failed render must unlatch, or the same-item guard
                    // turns one transient failure (thumb source not resident
                    // yet, typically) into a dead menu item. Clearing the
                    // hover item lets the 35ms pointer poll restart the
                    // preview by itself while the pointer stays put.
                    if (generationState->load(std::memory_order_acquire) == generation) {
                        idle_register.add([this, generationState, generation, filename]() -> bool {
                            if (generationState->load(std::memory_order_acquire) == generation
                                    && autoEditHoverPreviewFile_.empty()) {
                                fileBrowserPerfLog(
                                    "[autoEditHover] render failed, unlatching file=%s\n",
                                    filename.c_str());
                                autoEditHoverInFlight_ = false;
                                autoEditHoverItem_ = nullptr;
                            }
                            return false;
                        });
                    }
                    return;
                }

                const auto crop = params.crop;
                idle_register.add([this, generationState, generation, mode, desired, filename, image, scale, crop]() -> bool {
                    if (generationState->load(std::memory_order_acquire) != generation) {
                        delete image;
                        return false;
                    }

                    auto* current = findEntry(filename);
                    if (!current) {
                        delete image;
                        return false;
                    }

                    ThumbImageUpdateListener::ImageUpdate update(
                        image,
                        desired.first,
                        desired.second,
                        scale,
                        crop);
                    steep::autolook::hover(filename);
                    current->updateImage(update);
                    autoEditHoverInFlight_ = false;
                    autoEditHoverPreviewFile_ = filename;
                    fileBrowserPerfLog(
                        "[autoEditHover] applied mode=%s file=%s\n",
                        autoEditModeName(mode),
                        filename.c_str());
                    return false;
                });
            });

            return false;
        },
        110);
}

void FileBrowser::cancelAutoEditHoverPreview(Gtk::MenuItem* item, bool restore)
{
    if (item && autoEditHoverItem_ != item) {
        return;
    }

    if (autoEditHoverDelayConnection_.connected() || autoEditHoverItem_) {
        fileBrowserPerfLog("[autoEditHover] cancel restore=%d hadDelay=%d\n",
                           restore ? 1 : 0,
                           autoEditHoverDelayConnection_.connected() ? 1 : 0);
    }
    autoEditHoverDelayConnection_.disconnect();
    if (autoEditHoverItem_) {
        autoEditHoverItem_->unset_state_flags(Gtk::STATE_FLAG_PRELIGHT);
    }
    autoEditHoverItem_ = nullptr;
    autoEditHoverInFlight_ = false;
    autoEditHoverGeneration_->fetch_add(1, std::memory_order_acq_rel);

    if (!autoEditHoverPreviewFile_.empty()) {
        const Glib::ustring previewFile = autoEditHoverPreviewFile_;
        if (tbl) {
            tbl->transientEditPreviewRequested(previewFile, nullptr, restore);
        }
        if (auto* entry = findEntry(previewFile)) {
            entry->invalidateTransientPreview(restore);
        }
        autoEditHoverPreviewFile_.clear();
        steep::autolook::hover({});
    }
}

ThumbBrowserEntryBase* FileBrowser::findEntryLocked_(const Glib::ustring& fname)
{
    const std::string fnameKey = browserPathKey(fname);
    const auto entry = entriesByKey_.find(fnameKey);
    if (entry != entriesByKey_.end()) {
        return entry->second;
    }

    for (auto* candidate : fd) {
        if (candidate->filename == fname || browserPathKeyMatchesEntry(candidate, fnameKey)) {
            entriesByKey_[fnameKey] = candidate;
            return candidate;
        }
    }

    return nullptr;
}

std::ptrdiff_t FileBrowser::findEntryIndexLocked_(const Glib::ustring& fname)
{
    const std::string fnameKey = browserPathKey(fname);
    ThumbBrowserEntryBase* mappedEntry = nullptr;
    const auto entry = entriesByKey_.find(fnameKey);
    if (entry != entriesByKey_.end()) {
        mappedEntry = entry->second;
    }

    auto idxIt = entryIndex_.find(fnameKey);

    if (idxIt != entryIndex_.end() && idxIt->second < fd.size()) {
        const auto* indexedEntry = fd[idxIt->second];
        if ((mappedEntry && indexedEntry == mappedEntry)
            || indexedEntry->filename == fname
            || browserPathKeyMatchesEntry(indexedEntry, fnameKey)) {
            return static_cast<std::ptrdiff_t>(idxIt->second);
        }
    }

    if (mappedEntry) {
        const auto found = std::find(fd.begin(), fd.end(), mappedEntry);
        if (found != fd.end()) {
            const auto index = static_cast<size_t>(std::distance(fd.begin(), found));
            entryIndex_[fnameKey] = index;
            return static_cast<std::ptrdiff_t>(index);
        }

        entriesByKey_.erase(fnameKey);
    }

    // Defensive fallback: if a caller observes the list between an unusual
    // mutation and map update, recover once instead of dropping adjacent
    // preload/refresh for this navigation step.
    for (size_t i = 0; i < fd.size(); ++i) {
        if (fd[i]->filename == fname || browserPathKeyMatchesEntry(fd[i], fnameKey)) {
            entriesByKey_[fnameKey] = fd[i];
            entryIndex_[fnameKey] = i;
            return static_cast<std::ptrdiff_t>(i);
        }
    }

    return -1;
}

std::ptrdiff_t FileBrowser::findEntryIndexReadLocked_(const Glib::ustring& fname)
{
    const std::string fnameKey = browserPathKey(fname);
    ThumbBrowserEntryBase* mappedEntry = nullptr;
    const auto entry = entriesByKey_.find(fnameKey);
    if (entry != entriesByKey_.end()) {
        mappedEntry = entry->second;
    }

    const auto idxIt = entryIndex_.find(fnameKey);

    if (idxIt != entryIndex_.end() && idxIt->second < fd.size()) {
        const auto* indexedEntry = fd[idxIt->second];
        if ((mappedEntry && indexedEntry == mappedEntry)
            || indexedEntry->filename == fname
            || browserPathKeyMatchesEntry(indexedEntry, fnameKey)) {
            return static_cast<std::ptrdiff_t>(idxIt->second);
        }
    }

    if (mappedEntry) {
        const auto found = std::find(fd.begin(), fd.end(), mappedEntry);
        if (found != fd.end()) {
            return static_cast<std::ptrdiff_t>(std::distance(fd.begin(), found));
        }
    }

    for (size_t i = 0; i < fd.size(); ++i) {
        if (fd[i]->filename == fname || browserPathKeyMatchesEntry(fd[i], fnameKey)) {
            return static_cast<std::ptrdiff_t>(i);
        }
    }

    return -1;
}

std::ptrdiff_t FileBrowser::findEntryIndexLocked_(ThumbBrowserEntryBase* entry)
{
    if (!entry) {
        return -1;
    }

    const std::string entryKey = browserPathKeyForEntry(entry);
    auto idxIt = entryIndex_.find(entryKey);

    if (idxIt != entryIndex_.end() && idxIt->second < fd.size() && fd[idxIt->second] == entry) {
        return static_cast<std::ptrdiff_t>(idxIt->second);
    }

    const auto found = std::find(fd.begin(), fd.end(), entry);
    if (found == fd.end()) {
        entryIndex_.erase(entryKey);
        entriesByKey_.erase(entryKey);
        return -1;
    }

    const auto index = static_cast<size_t>(std::distance(fd.begin(), found));
    entryIndex_[entryKey] = index;
    entriesByKey_[entryKey] = entry;

    return static_cast<std::ptrdiff_t>(index);
}

void FileBrowser::flushPendingInsertsForSelection_()
{
    if (layoutPaused_()) {
        return;
    }

    bool hasPending = false;
    {
        MyMutex::MyLock lock(pendingMutex_);
        hasPending = !pendingInserts_.empty();
    }

    if (hasPending) {
        redraw();
    }
}

void FileBrowser::entriesOrderChanged_()
{
    markEntryIndexDirty_();
}

void FileBrowser::entriesInserted_(const std::vector<ThumbBrowserEntryBase*>& entries)
{
    entriesByKey_.reserve(entriesByKey_.size() + entries.size());

    for (auto* entry : entries) {
        const auto* fileEntry = static_cast<FileBrowserEntry*>(entry);
        const std::string& entryKey = fileEntry->getBrowserPathKey();
        entriesByKey_[entryKey.empty() ? browserPathKey(entry->filename) : entryKey] = entry;
    }
}

void FileBrowser::removeOriginalFamilyEntry_(ThumbBrowserEntryBase* entry)
{
    if (!originalFamiliesCurrent_) {
        return;
    }

    const std::string familyKey = originalFamilyKeyForEntry(static_cast<FileBrowserEntry*>(entry));
    auto family = originalFamilies_.find(familyKey);

    if (family == originalFamilies_.end()) {
        return;
    }

    auto& entries = family->second;
    entries.erase(std::remove(entries.begin(), entries.end(), entry), entries.end());

    if (entries.empty()) {
        originalFamilies_.erase(family);
    }
}

void FileBrowser::refreshAllOriginalFamilies_()
{
    for (const auto& family : originalFamilies_) {
        ThumbBrowserEntryBase* original = nullptr;

        for (const auto entry : family.second) {
            original = selectOriginalEntry(original, entry);
        }

        for (const auto entry : family.second) {
            entry->setOriginal(entry != original ? original : nullptr);
        }
    }
}

void FileBrowser::refreshOriginalFamily_(const std::string& familyKey)
{
    auto family = originalFamilies_.find(familyKey);

    if (family == originalFamilies_.end()) {
        return;
    }

    ThumbBrowserEntryBase* original = nullptr;

    for (const auto entry : family->second) {
        original = selectOriginalEntry(original, entry);
    }

    for (const auto entry : family->second) {
        entry->setOriginal(entry != original ? original : nullptr);
    }

    if (filter.showOriginal) {
        for (auto* familyEntry : family->second) {
            familyEntry->filtered = !checkFilter(familyEntry);
        }
    }
}

bool FileBrowser::addEntry_ (FileBrowserEntry* entry)
{
    std::vector<FileBrowserEntry*> entries;
    entries.push_back(entry);
    return addEntries_(entries) == 1;
}

std::size_t FileBrowser::addEntries_ (std::vector<FileBrowserEntry*>& entries)
{
    if (entries.empty()) {
        return 0;
    }

    std::vector<ThumbBrowserEntryBase*> acceptedEntries;
    acceptedEntries.reserve(entries.size());
    std::size_t accepted = 0;
    const int thumbnailHeight = getThumbnailHeight();
    const bool maintainOriginalFamilies = filter.showOriginal;
    const bool hasEditedFiles = !editedFiles.empty();

    for (auto* entry : entries) {
        std::string computedEntryKey;
        const std::string& existingEntryKey = entry->getBrowserPathKey();
        const std::string& entryKey = !existingEntryKey.empty()
            ? existingEntryKey
            : (computedEntryKey = browserPathKey(entry->filename));
        if (!entryKeys_.insert(entryKey).second) {
            delete entry;
            continue;
        }
        if (existingEntryKey.empty()) {
            entry->setBrowserPathKey(std::move(computedEntryKey));
        }

        entry->setParent(this);

        entry->selected = false;
        entry->drawable = false;
        entry->framed = hasEditedFiles && editedFiles.find(entry->filename) != editedFiles.end();

        const int rank = entry->thumbnail->getRank();
        const int colorLabel = entry->thumbnail->getColorLabel();
        if (rank > 0 || colorLabel > 0) {
            auto* thumbButtonSet = entry->ensureThumbButtonSet(this);
            thumbButtonSet->setRank(rank);
            thumbButtonSet->setColorLabel(colorLabel);
        }
        if (maintainOriginalFamilies) {
            const std::string familyKey = originalFamilyKeyForEntry(entry);
            addOriginalFamilyEntry_(entry);
            refreshOriginalFamily_(familyKey);
        } else if (filterPassThrough_) {
            entry->filtered = false;
        } else {
            entry->filtered = !checkFilter(entry);
        }
        if (!entry->filtered) {
            ++numFiltered;
        }

        // Establish layout dimensions now, but let the draw/filter paths
        // request rendered thumbnail pixels only for entries that become
        // visible. Large folders should not spend CPU on off-screen thumbs.
        entry->resizeWithoutThumbnailJob(thumbnailHeight);

        entries[accepted++] = entry;
        acceptedEntries.push_back(entry);
    }

    entries.resize(accepted);
    if (accepted > 0 && !maintainOriginalFamilies) {
        originalFamiliesCurrent_ = false;
    }
    insertEntries(acceptedEntries);

    return accepted;
}

FileBrowserEntry* FileBrowser::delEntry (const Glib::ustring& fname)
{
    MYWRITERLOCK(l, entryRW);

    for (std::vector<ThumbBrowserEntryBase*>::iterator i = fd.begin(); i != fd.end(); ++i)
        if ((*i)->filename == fname) {
            ThumbBrowserEntryBase* entry = *i;
            clearVisibleEntries_();
            clearDrawableEntries_();
            if (filter.showOriginal) {
                ensureOriginalFamiliesCurrent_();
            }
            entry->selected = false;
            const std::string entryKey = browserPathKeyForEntry(entry);
            entryKeys_.erase(entryKey);
            entriesByKey_.erase(entryKey);
            const std::string familyKey = originalFamiliesCurrent_
                ? originalFamilyKeyForEntry(static_cast<FileBrowserEntry*>(entry))
                : std::string();
            removeOriginalFamilyEntry_(entry);
            if (filter.showOriginal) {
                refreshOriginalFamily_(familyKey);
            }
            fd.erase (i);
            markEntryIndexDirty_();
            std::vector<ThumbBrowserEntryBase*>::iterator j = std::find (selected.begin(), selected.end(), entry);

            MYWRITERLOCK_RELEASE(l);

            if (j != selected.end()) {
                if (checkFilter (*j)) {
                    numFiltered--;
                }

                selected.erase (j);
                notifySelectionListener ();
            }

            if (lastClicked == entry) {
                lastClicked = nullptr;
            }

            redraw ();

            return (static_cast<FileBrowserEntry*>(entry));
        }

    return nullptr;
}

std::vector<FileBrowserEntry*> FileBrowser::delEntries (const std::set<Glib::ustring>& fnames)
{
    std::vector<FileBrowserEntry*> removed;
    removed.reserve(fnames.size());

    bool selectionChanged = false;

    {
        MYWRITERLOCK(l, entryRW);
        std::unordered_set<std::string> affectedFamilies;
        clearVisibleEntries_();
        clearDrawableEntries_();
        if (filter.showOriginal) {
            ensureOriginalFamiliesCurrent_();
        }

        selectionChanged = steep::browser::detachEntries(fd, selected, lastClicked, anchor, fnames,
            [&](ThumbBrowserEntryBase* entry) {
                if (!entry->filtered) {
                    --numFiltered;
                }
                const std::string entryKey = browserPathKeyForEntry(entry);
                entryKeys_.erase(entryKey);
                entriesByKey_.erase(entryKey);
                if (originalFamiliesCurrent_) {
                    affectedFamilies.insert(originalFamilyKeyForEntry(static_cast<FileBrowserEntry*>(entry)));
                }
                removeOriginalFamilyEntry_(entry);
                removed.push_back(static_cast<FileBrowserEntry*>(entry));
            });
        markEntryIndexDirty_();

        if (filter.showOriginal) {
            for (const auto& familyKey : affectedFamilies) {
                const auto family = originalFamilies_.find(familyKey);
                if (family == originalFamilies_.end()) {
                    continue;
                }
                // Moving the original may unhide its remaining partner.
                // Adjust the count without rescanning unaffected families.
                const auto visible = [&]() {
                    return static_cast<int>(std::count_if(family->second.begin(), family->second.end(),
                        [](const ThumbBrowserEntryBase* e) { return !e->filtered; }));
                };
                const int before = visible();
                refreshOriginalFamily_(familyKey);
                numFiltered += visible() - before;
            }
        }
    }

    if (selectionChanged) {
        notifySelectionListener();
    }

    redraw();

    return removed;
}

void FileBrowser::close ()
{
    autoEditHoverRecipe_.reset();
    ++session_id_;
    clearVisibleEntries_();
    clearDrawableEntries_();

    // Drain any pending deletions from PREVIOUS folder switches immediately.
    // The idle callback runs at G_PRIORITY_LOW which is starved during active
    // loading, causing thousands of old Thumbnails (with image buffers) to
    // accumulate across folder switches.  Free them now before loading more.
    if (deletionConnection_.connected()) {
        deletionConnection_.disconnect();
    }
    for (auto* entry : pendingDeletion_) {
        delete entry;
    }
    pendingDeletion_.clear();

    // Clear any pending batch inserts — move to deferred deletion
    redrawTimeout_.disconnect();
    {
        MyMutex::MyLock lock(pendingMutex_);
        pendingDeletion_.insert(pendingDeletion_.end(),
                                pendingInserts_.begin(),
                                pendingInserts_.end());
        pendingInserts_.clear();
        redrawPending_ = false;
    }

    {
        MYWRITERLOCK(l, entryRW);

        selected.clear ();
        anchor = nullptr;

        MYWRITERLOCK_RELEASE(l); // notifySelectionListener will need read access!

        notifySelectionListener ();

        MYWRITERLOCK_ACQUIRE(l);

        // Move entries to deferred deletion instead of blocking the main thread
        pendingDeletion_.insert(pendingDeletion_.end(), fd.begin(), fd.end());
        fd.clear ();
        entryKeys_.clear();
        entriesByKey_.clear();
        originalFamilies_.clear();
        originalFamilies_.rehash(0);
        originalFamiliesCurrent_ = true;
        entryIndex_.clear();
        lastOpenRequestedFname_.clear();
    }

    lastClicked = nullptr;

    // Schedule batched deletion via idle callback
    if (!pendingDeletion_.empty() && !deletionConnection_.connected()) {
        deletionConnection_ = Glib::signal_idle().connect(
            sigc::mem_fun(*this, &FileBrowser::onDeletionIdle_),
            G_PRIORITY_LOW
        );
    }
}

bool FileBrowser::onDeletionIdle_()
{
    const int BATCH_SIZE = 64;
    int count = 0;

    while (!pendingDeletion_.empty() && count < BATCH_SIZE) {
        delete pendingDeletion_.back();
        pendingDeletion_.pop_back();
        ++count;
    }

    if (pendingDeletion_.empty()) {
        return false; // all done, unregister
    }
    return true; // more to delete, call again
}

void FileBrowser::menuColorlabelActivated (Gtk::MenuItem* m)
{

    std::vector<FileBrowserEntry*> tbe;
    tbe.push_back (static_cast<FileBrowserEntry*>(colorLabel_actionData));

    for (int i = 0; i < 6; i++)
        if (m == colorlabel_pop[i]) {
            colorlabelRequested (tbe, i);
            return;
        }
}

void FileBrowser::menuItemActivated (Gtk::MenuItem* m)
{
    std::vector<FileBrowserEntry*> mselected;

    {
        MYREADERLOCK(l, entryRW);

        for (size_t i = 0; i < selected.size(); i++) {
            mselected.push_back (static_cast<FileBrowserEntry*>(selected[i]));
        }
    }


    if (!tbl || (m != selall && mselected.empty()) ) {
        return;
    }

    for (int i = 0; i < 2; i++)
        if (m == sortOrder[i]) {
            sortOrderRequested (i);
            return;
        }

    for (int i = 0; i < Options::SORT_METHOD_COUNT; i++)
        if (m == sortMethod[i]) {
            sortMethodRequested (i);
            return;
        }

    for (int i = 0; i < 6; i++)
        if (m == rank[i]) {
            rankingRequested (mselected, i);
            return;
        }

    for (int i = 0; i < 6; i++)
        if (m == colorlabel[i]) {
            colorlabelRequested (mselected, i);
            return;
        }

    if (m == pickFlag) {
        pickRequested (mselected, 1);
        return;
    } else if (m == rejectFlag) {
        pickRequested (mselected, -1);
        return;
    } else if (m == unflagFlag) {
        pickRequested (mselected, 0);
        return;
    }

    const auto& options = App::get().options();

    for (size_t j = 0; j < mMenuExtProgs.size(); j++) {
        if (m == amiExtProg[j]) {
            const auto pAct = mMenuExtProgs[m->get_label()];

            // Build vector of all file names
            std::vector<Glib::ustring> selFileNames;

            for (size_t i = 0; i < mselected.size(); i++) {
                Glib::ustring fn = mselected[i]->thumbnail->getFileName();

                // Maybe batch processed version
                if (pAct->target == 2) {
                    fn = Glib::ustring::compose ("%1.%2", BatchQueue::calcAutoFileNameBase(fn), options.saveFormatBatch.format);
                }

                selFileNames.push_back(fn);
            }

            pAct->execute (selFileNames);
            return;
        }
    }

    if (m == open) {
        openRequested(mselected);
    } else if (options.inspectorWindow && m == inspect) {
        inspectRequested(mselected);
    } else if (m == remove) {
        tbl->deleteRequested (mselected, false, true);
    } else if (m == removeInclProc) {
        tbl->deleteRequested (mselected, true, true);
    } else if (m == trash) {
        toTrashRequested (mselected);
    } else if (m == untrash) {
        fromTrashRequested (mselected);
    }

    else if (m == develop) {
        tbl->developRequested (mselected, false);
    } else if (m == developfast) {
        if (exportPanel) {
            // force saving export panel settings
            exportPanel->setExportPanelListener(nullptr);
            exportPanel->FastExportPressed();
            exportPanel->setExportPanelListener(this);
        }
        tbl->developRequested (mselected, true);
    }

    else if (m == rename) {
        tbl->renameRequested (mselected);
    } else if (m == selall) {
        lastClicked = nullptr;
        {
            MYWRITERLOCK(l, entryRW);

            selected.clear();

            for (size_t i = 0; i < fd.size(); ++i) {
                if (checkFilter(fd[i])) {
                    fd[i]->selected = true;
                    selected.push_back(fd[i]);
                }
            }
            if (!anchor && !selected.empty()) {
                anchor = selected[0];
            }
        }
        queue_draw ();
        notifySelectionListener();
    } else if( m == copyTo) {
        tbl->copyMoveRequested (mselected, false);
    }

    else if( m == moveTo) {
        tbl->copyMoveRequested (mselected, true);
    }

    else if (m == autoDF) {
        if (!mselected.empty() && bppcl) {
            bppcl->beginBatchPParamsChange(mselected.size());
        }

        for (size_t i = 0; i < mselected.size(); i++) {
            rtengine::procparams::ProcParams pp = mselected[i]->thumbnail->getProcParams();
            pp.raw.df_autoselect = true;
            pp.raw.dark_frame.clear();
            mselected[i]->thumbnail->setProcParams(pp, nullptr, FILEBROWSER, false);
        }

        if (!mselected.empty() && bppcl) {
            bppcl->endBatchPParamsChange();
        }

    } else if (m == selectDF) {
        if( !mselected.empty() ) {
            rtengine::procparams::ProcParams pp = mselected[0]->thumbnail->getProcParams();
            Gtk::FileChooserDialog fc (getToplevelWindow (this), "Dark Frame", Gtk::FILE_CHOOSER_ACTION_OPEN );
            bindCurrentFolder (fc, App::get().mut_options().lastDarkframeDir);
            fc.add_button( M("GENERAL_CANCEL"), Gtk::RESPONSE_CANCEL);
            fc.add_button( M("GENERAL_APPLY"), Gtk::RESPONSE_APPLY);

            if(!pp.raw.dark_frame.empty()) {
                fc.set_filename( pp.raw.dark_frame );
            }

            if( fc.run() == Gtk::RESPONSE_APPLY ) {
                if (bppcl) {
                    bppcl->beginBatchPParamsChange(mselected.size());
                }

                for (size_t i = 0; i < mselected.size(); i++) {
                    rtengine::procparams::ProcParams lpp = mselected[i]->thumbnail->getProcParams();
                    lpp.raw.dark_frame = fc.get_filename();
                    lpp.raw.df_autoselect = false;
                    mselected[i]->thumbnail->setProcParams(lpp, nullptr, FILEBROWSER, false);
                }

                if (bppcl) {
                    bppcl->endBatchPParamsChange();
                }
            }
        }
    } else if( m == thisIsDF) {
        if( !options.rtSettings.darkFramesPath.empty()) {
            if (Gio::File::create_for_path(options.rtSettings.darkFramesPath)->query_exists() ) {
                for (size_t i = 0; i < mselected.size(); i++) {
                    Glib::RefPtr<Gio::File> file = Gio::File::create_for_path ( mselected[i]->filename );

                    if( !file ) {
                        continue;
                    }

                    Glib::ustring destName = options.rtSettings.darkFramesPath + "/" + file->get_basename();
                    Glib::RefPtr<Gio::File> dest = Gio::File::create_for_path ( destName );
                    file->move(  dest );
                }

                // Reinit cache
                rtengine::DFManager::getInstance().init( options.rtSettings.darkFramesPath );
            } else {
                // Target directory creation failed, we clear the darkFramesPath setting
                App::get().mut_options().rtSettings.darkFramesPath.clear();
                Glib::ustring msg_ = Glib::ustring::compose (M("MAIN_MSG_PATHDOESNTEXIST"), escapeHtmlChars(options.rtSettings.darkFramesPath))
                                     + "\n\n" + M("MAIN_MSG_OPERATIONCANCELLED");
                Gtk::MessageDialog msgd (msg_, true, Gtk::MESSAGE_ERROR, Gtk::BUTTONS_OK, true);
                msgd.set_title(M("TP_DARKFRAME_LABEL"));
                msgd.run ();
            }
        } else {
            Glib::ustring msg_ = M("MAIN_MSG_SETPATHFIRST") + "\n\n" + M("MAIN_MSG_OPERATIONCANCELLED");
            Gtk::MessageDialog msgd (msg_, true, Gtk::MESSAGE_ERROR, Gtk::BUTTONS_OK, true);
            msgd.set_title(M("TP_DARKFRAME_LABEL"));
            msgd.run ();
        }
    } else if (m == autoFF) {
        if (!mselected.empty() && bppcl) {
            bppcl->beginBatchPParamsChange(mselected.size());
        }

        for (size_t i = 0; i < mselected.size(); i++) {
            rtengine::procparams::ProcParams pp = mselected[i]->thumbnail->getProcParams();
            pp.raw.ff_AutoSelect = true;
            pp.raw.ff_file.clear();
            mselected[i]->thumbnail->setProcParams(pp, nullptr, FILEBROWSER, false);
        }

        if (!mselected.empty() && bppcl) {
            bppcl->endBatchPParamsChange();
        }
    } else if (m == selectFF) {
        if( !mselected.empty() ) {
            rtengine::procparams::ProcParams pp = mselected[0]->thumbnail->getProcParams();
            Gtk::FileChooserDialog fc (getToplevelWindow (this), "Flat Field", Gtk::FILE_CHOOSER_ACTION_OPEN );
            bindCurrentFolder (fc, App::get().mut_options().lastFlatfieldDir);
            fc.add_button( M("GENERAL_CANCEL"), Gtk::RESPONSE_CANCEL);
            fc.add_button( M("GENERAL_APPLY"), Gtk::RESPONSE_APPLY);

            if(!pp.raw.ff_file.empty()) {
                fc.set_filename( pp.raw.ff_file );
            }

            if( fc.run() == Gtk::RESPONSE_APPLY ) {
                if (bppcl) {
                    bppcl->beginBatchPParamsChange(mselected.size());
                }

                for (size_t i = 0; i < mselected.size(); i++) {
                    rtengine::procparams::ProcParams lpp = mselected[i]->thumbnail->getProcParams();
                    lpp.raw.ff_file = fc.get_filename();
                    lpp.raw.ff_AutoSelect = false;
                    mselected[i]->thumbnail->setProcParams(lpp, nullptr, FILEBROWSER, false);
                }

                if (bppcl) {
                    bppcl->endBatchPParamsChange();
                }
            }
        }
    } else if( m == thisIsFF) {
        if( !options.rtSettings.flatFieldsPath.empty()) {
            if (Gio::File::create_for_path(options.rtSettings.flatFieldsPath)->query_exists() ) {
                for (size_t i = 0; i < mselected.size(); i++) {
                    Glib::RefPtr<Gio::File> file = Gio::File::create_for_path ( mselected[i]->filename );

                    if( !file ) {
                        continue;
                    }

                    Glib::ustring destName = options.rtSettings.flatFieldsPath + "/" + file->get_basename();
                    Glib::RefPtr<Gio::File> dest = Gio::File::create_for_path ( destName );
                    file->move(  dest );
                }

                // Reinit cache
                rtengine::ffm.init( options.rtSettings.flatFieldsPath );
            } else {
                // Target directory creation failed, we clear the flatFieldsPath setting
                App::get().mut_options().rtSettings.flatFieldsPath.clear();
                Glib::ustring msg_ = Glib::ustring::compose (M("MAIN_MSG_PATHDOESNTEXIST"), escapeHtmlChars(options.rtSettings.flatFieldsPath))
                                     + "\n\n" + M("MAIN_MSG_OPERATIONCANCELLED");
                Gtk::MessageDialog msgd (msg_, true, Gtk::MESSAGE_ERROR, Gtk::BUTTONS_OK, true);
                msgd.set_title(M("TP_FLATFIELD_LABEL"));
                msgd.run ();
            }
        } else {
            Glib::ustring msg_ = M("MAIN_MSG_SETPATHFIRST") + "\n\n" + M("MAIN_MSG_OPERATIONCANCELLED");
            Gtk::MessageDialog msgd (msg_, true, Gtk::MESSAGE_ERROR, Gtk::BUTTONS_OK, true);
            msgd.set_title(M("TP_FLATFIELD_LABEL"));
            msgd.run ();
        }
    } else if (m == copyprof) {
        copyProfile ();
    } else if (m == pasteprof) {
        pasteProfile ();
    } else if (m == partpasteprof) {
        partPasteProfile ();
    } else if (m == clearprof) {
        for (size_t i = 0; i < mselected.size(); i++) {
            mselected[i]->thumbnail->clearProcParams (FILEBROWSER);
        }

        queue_draw ();
    } else if (m == resetdefaultprof) {
        if (!mselected.empty() && bppcl) {
            bppcl->beginBatchPParamsChange(mselected.size());
        }

        for (size_t i = 0; i < mselected.size(); i++)  {
            const auto thumbnail = mselected[i]->thumbnail;
            const auto rank = thumbnail->getRank();
            const auto colorLabel = thumbnail->getColorLabel();
            const auto stage = thumbnail->getTrashed();

            thumbnail->createProcParamsForUpdate (false, true);
            thumbnail->setRank(rank);
            thumbnail->setColorLabel(colorLabel);
            thumbnail->setTrashed(stage);

            // Empty run to update the thumb
            rtengine::procparams::ProcParams params = thumbnail->getProcParams ();
            thumbnail->setProcParams (params, nullptr, FILEBROWSER, true, true);
        }

        if (!mselected.empty() && bppcl) {
            bppcl->endBatchPParamsChange();
        }
    } else if (m == clearFromCache) {
        tbl->clearFromCacheRequested (mselected, false);

        //queue_draw ();
    } else if (m == clearFromCacheFull) {
        tbl->clearFromCacheRequested (mselected, true);

        //queue_draw ();
    } else if (m == aiDenoise) {
        // Enable AI Denoise on all selected photos
        if (!mselected.empty() && bppcl) {
            bppcl->beginBatchPParamsChange(mselected.size());
        }

        for (size_t i = 0; i < mselected.size(); i++) {
            rtengine::procparams::ProcParams pp = mselected[i]->thumbnail->getProcParams();
            pp.aiDenoise.enabled = true;
            mselected[i]->thumbnail->setProcParams(pp, nullptr, FILEBROWSER, false);
        }

        if (!mselected.empty() && bppcl) {
            bppcl->endBatchPParamsChange();
        }
    } else if (m == autoEditMenu || m == autoGrade || m == autoGradeFilm || m == autoGradedFilm) {
        cancelAutoEditHoverPreview(nullptr, false);
        if (quickActionRunning_) {
            return;
        }

        auto state = std::make_shared<AutoEditBatchState>();
        state->mode = m == autoGradedFilm
            ? AutoEditMode::GradedFilm
            : m == autoGradeFilm
             ? AutoEditMode::GradeFilm
             : m == autoGrade
              ? AutoEditMode::Grade
              : AutoEditMode::Neutral;
        // Only the worker's private list is reordered. The batch
        // coordinator rebuilds one history session from the original
        // selection. Equal-priority items stay in selection order.
        steep::browser::visibleFirst(mselected, visibleEntries_);
        state->thumbnails.reserve(mselected.size());
        for (auto* entry : mselected) {
            entry->thumbnail->increaseRef();
            state->thumbnails.push_back(entry->thumbnail);
        }

        if (state->thumbnails.empty()) {
            return;
        }

        fileBrowserPerfLog(
            "[autoEditBatch] start count=%zu mode=%s\n",
            state->thumbnails.size(),
            autoEditModeName(state->mode));

        quickActionRunning_ = true;
        autoEditMenu->set_sensitive(false);
        autoLevel->set_sensitive(false);
        tbl->quickActionProgress(M(autoEditModeLabel(state->mode)), 0.01);
        if (bppcl) {
            bppcl->beginBatchPParamsChange(state->thumbnails.size());
        }

        auto finishBatch = std::make_shared<std::function<void()>>();
        *finishBatch = [this, state]() {
            if (state->finalized
                    || !state->analysisFinished.load(std::memory_order_acquire)
                    || state->applied < state->thumbnails.size()) {
                return;
            }

            state->finalized = true;
            if (bppcl) {
                bppcl->endBatchPParamsChange();
            }
            quickActionRunning_ = false;
            autoEditMenu->set_sensitive(true);
            autoLevel->set_sensitive(true);
            tbl->quickActionProgress(
                Glib::ustring::compose(
                    "%1: %2/%3",
                    M(autoEditModeLabel(state->mode)),
                    state->thumbnails.size(),
                    state->thumbnails.size()),
                0.0);
            queue_draw();
        };

        // RAW analysis can require upgrading an embedded preview. Keep that
        // work off GTK's thread, then apply each completed recipe on GTK's
        // thread so listeners and thumbnail drawing remain correctly owned.
        autoEditBatchCancel_ = state->cancel;
        autoEditBatchPool_->push([this, state, finishBatch, hover = std::move(autoEditHoverRecipe_)]() {
            // Background work: the editor and the thumbnail updater come first.
            ScopedLowThreadPriority lowPriority;

            for (size_t index = 0; index < state->thumbnails.size(); ++index) {
                if (state->cancel->load(std::memory_order_acquire)) {
                    break;
                }

                auto* thm = state->thumbnails[index];
                AutoGradeFeatures features;
                rtengine::procparams::ProcParams pp;
                bool succeeded = true;
                std::string error;

                try {
                    const rtengine::procparams::ProcParams sourceParams = thm->getProcParamsCopy();
                    if (state->cancel->load(std::memory_order_acquire)) break;
                    features = hover && hover->matches(*thm, state->mode, state->look)
                        ? hover->resolve(*thm, sourceParams, pp)
                        : buildSteepAutoEditParamsFeatures(*thm, state->mode, sourceParams, pp, state->look);
                } catch (const std::exception& exception) {
                    succeeded = false;
                    error = exception.what();
                    pp = thm->getProcParamsCopy();
                } catch (...) {
                    succeeded = false;
                    error = "unknown error";
                    pp = thm->getProcParamsCopy();
                }

                if (state->cancel->load(std::memory_order_acquire)) return;
                idle_register.add([this, state, finishBatch, thm, features, pp = std::move(pp), succeeded, error = std::move(error)]() mutable -> bool {
                    if (state->cancel->load(std::memory_order_acquire)) return false;
                    if (!succeeded) {
                        fileBrowserPerfLog(
                            "[autoEditBatch] failed mode=%s error=%s file=%s\n",
                            autoEditModeName(state->mode),
                            error.c_str(),
                            thm->getFileName().c_str());
                    } else {
                        const auto& autoCurve = pp.rgbCurves.mastercurve;
                        const double autoCurveUpperSlope =
                            autoCurve.size() >= 9 && autoCurve[7] > autoCurve[5]
                            ? (autoCurve[8] - autoCurve[6]) / (autoCurve[7] - autoCurve[5])
                            : 1.0;
                        fileBrowserPerfLog(
                            "[autoEditBatch] mode=%s scene=%s median=%.3f p90=%.3f p98=%.3f range=%.3f highlights=%.3f clipped=%.4f curveUpperSlope=%.3f sat=%.3f skin=%.3f skinSat=%.3f sky=%.3f foliage=%.3f edge=%.3f iso=%u exposure=%.3f brightness=%d contrast=%d highlight=%d film=%s strength=%d file=%s\n",
                            autoEditModeName(state->mode),
                            autoGradeSceneName(features.scene),
                            features.medianLuma,
                            features.p90,
                            features.p98,
                            features.dynamicRange,
                            features.highlightFraction,
                            features.clippedFraction,
                            autoCurveUpperSlope,
                            features.saturation,
                            features.skinFraction,
                            features.skinSaturation,
                            features.skyFraction,
                            features.foliageFraction,
                            features.edgeDensity,
                            features.iso,
                            pp.toneCurve.expcomp,
                            pp.toneCurve.brightness,
                            pp.toneCurve.contrast,
                            pp.toneCurve.hlcompr,
                            pp.filmPresets.enabled ? pp.filmPresets.preset.c_str() : "off",
                            pp.filmPresets.strength,
                            thm->getFileName().c_str());
                        thm->setProcParams(pp, nullptr, FILEBROWSER, false);
                        queueThumbnailParamsFlush(thm);
                    }

                    ++state->applied;
                    tbl->quickActionProgress(
                        Glib::ustring::compose(
                            "%1 %2/%3",
                            M(autoEditModeLabel(state->mode)),
                            state->applied,
                            state->thumbnails.size()),
                        std::max(0.01, static_cast<double>(state->applied) / state->thumbnails.size()));
                    (*finishBatch)();
                    return false;
                });
            }

            if (state->cancel->load(std::memory_order_acquire)) return;
            state->analysisFinished.store(true, std::memory_order_release);
            idle_register.add([finishBatch]() -> bool {
                (*finishBatch)();
                return false;
            });
        });
    } else if (m == autoLevel) {
        if (quickActionRunning_) {
            return;
        }

        auto state = std::make_shared<AutoLevelBatchState>();
        state->items.reserve(mselected.size());
        state->cancel = std::make_shared<std::atomic<bool>>(false);
        for (auto* entry : mselected) {
            auto* thumbnail = entry->thumbnail;
            thumbnail->increaseRef();
            state->items.push_back({
                thumbnail,
                thumbnail->getFileName(),
                thumbnail->getType() == FT_Raw,
                {}
            });
        }

        if (state->items.empty()) {
            return;
        }

        fileBrowserPerfLog("[autoLevelBatch] start count=%zu\n", state->items.size());

        quickActionRunning_ = true;
        autoEditMenu->set_sensitive(false);
        autoLevel->set_sensitive(false);
        autoLevelCancel_ = state->cancel;
        if (autoLevelDone_.valid()) {
            autoLevelDone_.get();
        }

        // Copy parameters on GTK's thread in small slices before handing the
        // image-only analysis to a serial background worker.
        idle_register.add([this, state]() -> bool {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
            size_t prepared = 0;
            while (state->prepareIndex < state->items.size()
                    && (prepared == 0 || std::chrono::steady_clock::now() < deadline)
                    && prepared < 8) {
                auto& item = state->items[state->prepareIndex++];
                item.params = item.thumbnail->getProcParams();
                ++prepared;
            }

            if (state->prepareIndex < state->items.size()) {
                return true;
            }

            tbl->quickActionProgress(M("TP_ROTATE_AUTO_LEVEL"), 0.01);
            state->readyResults.reserve(state->items.size());
            // The shared CPU lane: one persistent thread, so a batch does
            // not leave an idle OpenMP team behind each time it is run.
            autoLevelDone_ = steep::runBackgroundJoinable([state]() {
                // The lane's thread is shared: give the priority back.
                const ScopedLowThreadPriority lowPriority;

                for (const auto& item : state->items) {
                    if (state->cancel->load(std::memory_order_acquire)) {
                        break;
                    }

                    try {
                        int errorCode = 0;
                        auto releaseInitialImage = [](rtengine::InitialImage* image) {
                            if (image) {
                                image->decreaseRef();
                            }
                        };
                        std::unique_ptr<rtengine::InitialImage, decltype(releaseInitialImage)> initialImage(
                            FilePanel::loadAuxiliaryInitialImage(
                                item.filename,
                                item.isRaw,
                                &errorCode,
                                state->cancel),
                            releaseInitialImage);
                        if (initialImage && errorCode == 0
                                && !state->cancel->load(std::memory_order_acquire)) {
                            auto* source = initialImage->getImageSource();
                            const auto prepareStart = QuickWarmClock::now();
                            prepareAutoLevelImageSource(source, item.params);
                            const auto detectStart = QuickWarmClock::now();
                            const auto detection = rtengine::PerspectiveCorrection::autoLevel(source, &item.params);
                            const auto detectEnd = QuickWarmClock::now();
                            fileBrowserPerfLog(
                                "[autoLevelBatch] raw=%d prepare=%lldms detect=%lldms success=%d angle=%.4f confidence=%.3f horizontal=%d vertical=%d file=%s\n",
                                source && source->isRAW() ? 1 : 0,
                                quickWarmDurationMs(prepareStart, detectStart),
                                quickWarmDurationMs(detectStart, detectEnd),
                                detection.success ? 1 : 0,
                                detection.angle,
                                detection.confidence,
                                detection.horizontal_lines,
                                detection.vertical_lines,
                                item.filename.c_str());
                            if (detection.success) {
                                if (std::abs(detection.angle) < 0.015) {
                                    state->alreadyLevel.fetch_add(1, std::memory_order_release);
                                } else {
                                    rtengine::procparams::ProcParams leveled = item.params;
                                    const double newRotation = leveled.rotate.degree + detection.angle;
                                    if (std::abs(newRotation) <= 45.0) {
                                        leveled.rotate.degree = newRotation;
                                        state->lastAppliedAngle.store(detection.angle, std::memory_order_release);
                                        std::lock_guard<std::mutex> lock(state->resultsMutex);
                                        state->readyResults.emplace_back(item.thumbnail, std::move(leveled));
                                    }
                                }
                            } else {
                                state->detectionFailures.fetch_add(1, std::memory_order_release);
                            }
                        } else if (!state->cancel->load(std::memory_order_acquire)) {
                            state->loadFailures.fetch_add(1, std::memory_order_release);
                        }
                    } catch (const std::exception& error) {
                        state->loadFailures.fetch_add(1, std::memory_order_release);
                        fileBrowserPerfLog("[autoLevelBatch] analysis failed: %s\n", error.what());
                    } catch (...) {
                        state->loadFailures.fetch_add(1, std::memory_order_release);
                        fileBrowserPerfLog("[autoLevelBatch] analysis failed with an unknown error\n");
                    }

                    state->analyzed.fetch_add(1, std::memory_order_release);
                }

                state->analysisFinished.store(true, std::memory_order_release);
            }, steep::Lane::CPU);

            autoLevelPollConnection_.disconnect();
            autoLevelPollConnection_ = Glib::signal_timeout().connect(
                [this, state]() -> bool {
                    std::vector<std::pair<Thumbnail*, rtengine::procparams::ProcParams>> completed;
                    {
                        std::lock_guard<std::mutex> lock(state->resultsMutex);
                        completed.swap(state->readyResults);
                    }

                    if (!completed.empty()) {
                        if (bppcl) {
                            bppcl->beginBatchPParamsChange(completed.size());
                        }
                        for (auto& result : completed) {
                            result.first->setProcParams(result.second, nullptr, FILEBROWSER, false);
                            queueThumbnailParamsFlush(result.first);
                            fileBrowserPerfLog(
                                "[autoLevelBatch] applied degree=%.4f file=%s\n",
                                result.second.rotate.degree,
                                result.first->getFileName().c_str());
                        }
                        if (bppcl) {
                            bppcl->endBatchPParamsChange();
                        }
                        state->applied.fetch_add(completed.size(), std::memory_order_release);
                        queue_draw();
                    }

                    const size_t analyzed = state->analyzed.load(std::memory_order_acquire);
                    tbl->quickActionProgress(
                        Glib::ustring::compose(
                            "%1 %2/%3",
                            M("TP_ROTATE_AUTO_LEVEL"),
                            analyzed,
                            state->items.size()),
                        std::max(0.01, static_cast<double>(analyzed) / state->items.size()));

                    if (!state->analysisFinished.load(std::memory_order_acquire)) {
                        return true;
                    }

                    if (autoLevelDone_.valid()) {
                        autoLevelDone_.get();
                    }

                    const size_t applied = state->applied.load(std::memory_order_acquire);
                    const size_t alreadyLevel = state->alreadyLevel.load(std::memory_order_acquire);
                    const size_t loadFailures = state->loadFailures.load(std::memory_order_acquire);
                    const Glib::ustring resultText = applied > 0
                        ? state->items.size() == 1
                          ? Glib::ustring::compose(
                              "%1: %2",
                              M("TP_ROTATE_AUTO_LEVEL"),
                              Glib::ustring::compose(
                                  M("TP_ROTATE_AUTO_LEVEL_APPLIED"),
                                  std::round(std::abs(state->lastAppliedAngle.load(std::memory_order_acquire)) * 1000.0) / 1000.0))
                          : Glib::ustring::compose(
                              "%1: %2/%3",
                              M("TP_ROTATE_AUTO_LEVEL"),
                              applied,
                              state->items.size())
                        : Glib::ustring::compose(
                            "%1: %2",
                            M("TP_ROTATE_AUTO_LEVEL"),
                            M(loadFailures == state->items.size()
                                ? "TP_ROTATE_AUTO_LEVEL_LOAD_FAILED"
                                : alreadyLevel > 0
                                 ? "TP_ROTATE_AUTO_LEVEL_ALREADY"
                                 : "TP_ROTATE_AUTO_LEVEL_FAILED"));
                    tbl->quickActionProgress(resultText, 0.0);
                    quickActionRunning_ = false;
                    autoEditMenu->set_sensitive(true);
                    autoLevel->set_sensitive(true);
                    autoLevelCancel_.reset();
                    return false;
                },
                40,
                G_PRIORITY_DEFAULT_IDLE);
            return false;
        });
    } else if (m == duplicate) {
        // Duplicate: copy each selected file with a _copy suffix
        for (size_t i = 0; i < mselected.size(); i++) {
            Glib::ustring srcPath = mselected[i]->filename;
            auto srcFile = Gio::File::create_for_path(srcPath);
            if (!srcFile || !srcFile->query_exists()) continue;

            // Build destination name: insert _copy before extension
            Glib::ustring dir = Glib::path_get_dirname(srcPath);
            Glib::ustring base = Glib::path_get_basename(srcPath);
            auto dotPos = base.rfind('.');
            Glib::ustring destName;
            if (dotPos != Glib::ustring::npos) {
                destName = base.substr(0, dotPos) + "_copy" + base.substr(dotPos);
            } else {
                destName = base + "_copy";
            }
            Glib::ustring destPath = Glib::build_filename(dir, destName);

            // Avoid overwriting: append _2, _3, etc.
            int suffix = 2;
            while (Gio::File::create_for_path(destPath)->query_exists()) {
                if (dotPos != Glib::ustring::npos) {
                    destName = base.substr(0, dotPos) + "_copy" + std::to_string(suffix) + base.substr(dotPos);
                } else {
                    destName = base + "_copy" + std::to_string(suffix);
                }
                destPath = Glib::build_filename(dir, destName);
                suffix++;
            }

            try {
                srcFile->copy(Gio::File::create_for_path(destPath));

                // Carry the applied settings to the duplicate: prefer the
                // in-memory params (covers cache-only edits with no sidecar
                // written yet), fall back to copying the sidecar file.
                bool paramsWritten = false;

                if (mselected[i]->thumbnail && mselected[i]->thumbnail->hasProcParams()) {
                    rtengine::procparams::ProcParams pp = mselected[i]->thumbnail->getProcParams();
                    paramsWritten = pp.save(destPath + ".pp3") == 0;
                }

                if (!paramsWritten) {
                    Glib::ustring pp3Src = srcPath + ".pp3";
                    auto pp3File = Gio::File::create_for_path(pp3Src);
                    if (pp3File->query_exists()) {
                        pp3File->copy(Gio::File::create_for_path(destPath + ".pp3"));
                    }
                }
            } catch (const Glib::Error&) {
                // Silently skip failed copies
            }
        }
        queue_draw ();
    } else if (miOpenDefaultViewer && m == miOpenDefaultViewer) {
        openDefaultViewer(1);
    }
}

void FileBrowser::copyProfile ()
{
    MYREADERLOCK(l, entryRW);

    if (selected.size() == 1) {
        const auto& srcPP = (static_cast<FileBrowserEntry*>(selected[0]))->thumbnail->getProcParams();

        // Check if all visible filters are active (fast path: full copy)
        bool allActive = true;
        for (const auto& kv : copyFilters_) {
            if (!kv.second->get_active()) {
                allActive = false;
                break;
            }
        }

        if (allActive) {
            clipboard.setProcParams(srcPP);
        } else {
            // Build a ParamsEdited filter: start all-true, disable unchecked items
            ParamsEdited filterPE(true);
            filterPE.locallab.spots.resize(srcPP.locallab.spots.size(), LocallabParamsEdited::LocallabSpotEdited(true));
            ParamsEdited falsePE;
            falsePE.locallab.spots.resize(srcPP.locallab.spots.size(), LocallabParamsEdited::LocallabSpotEdited(false));

            // Always exclude general (rank/color labels)
            filterPE.general = falsePE.general;

            // Helper: check if a filter key is unchecked
            auto isOff = [this](const std::string& key) -> bool {
                auto it = copyFilters_.find(key);
                return it != copyFilters_.end() && !it->second->get_active();
            };

            // Basic
            if (isOff("wb"))            filterPE.wb = falsePE.wb;
            if (isOff("toneCurve"))     filterPE.toneCurve = falsePE.toneCurve;
            if (isOff("sh"))            filterPE.sh = falsePE.sh;
            if (isOff("toneEqualizer")) filterPE.toneEqualizer = falsePE.toneEqualizer;

            // Detail
            if (isOff("sharpening"))      filterPE.sharpening = falsePE.sharpening;
            if (isOff("sharpenEdge"))     filterPE.sharpenEdge = falsePE.sharpenEdge;
            if (isOff("sharpenMicro"))    filterPE.sharpenMicro = falsePE.sharpenMicro;
            if (isOff("impulseDenoise"))  filterPE.impulseDenoise = falsePE.impulseDenoise;
            if (isOff("dirpyrDenoise"))   filterPE.dirpyrDenoise = falsePE.dirpyrDenoise;
            if (isOff("defringe"))        filterPE.defringe = falsePE.defringe;
            if (isOff("dehaze"))          filterPE.dehaze = falsePE.dehaze;
            if (isOff("dirpyrequalizer")) filterPE.dirpyrequalizer = falsePE.dirpyrequalizer;

            // Color
            if (isOff("labCurve"))       filterPE.labCurve = falsePE.labCurve;
            if (isOff("rgbCurves"))      filterPE.rgbCurves = falsePE.rgbCurves;
            if (isOff("colorToning"))    filterPE.colorToning = falsePE.colorToning;
            if (isOff("chmixer"))        filterPE.chmixer = falsePE.chmixer;
            if (isOff("blackwhite"))     filterPE.blackwhite = falsePE.blackwhite;
            if (isOff("hsvequalizer"))   filterPE.hsvequalizer = falsePE.hsvequalizer;
            if (isOff("filmSimulation")) filterPE.filmSimulation = falsePE.filmSimulation;
            if (isOff("softlight"))      filterPE.softlight = falsePE.softlight;
            if (isOff("vibrance"))       filterPE.vibrance = falsePE.vibrance;

            // Lens
            if (isOff("distortion"))   filterPE.distortion = falsePE.distortion;
            if (isOff("cacorrection")) filterPE.cacorrection = falsePE.cacorrection;
            if (isOff("vignetting"))   filterPE.vignetting = falsePE.vignetting;
            if (isOff("lensProf"))     filterPE.lensProf = falsePE.lensProf;

            // Composition
            if (isOff("coarse"))       filterPE.coarse = falsePE.coarse;
            if (isOff("rotate"))       filterPE.rotate = falsePE.rotate;
            if (isOff("crop"))         filterPE.crop = falsePE.crop;
            if (isOff("resize"))       filterPE.resize = falsePE.resize;
            if (isOff("prsharpening")) filterPE.prsharpening = falsePE.prsharpening;
            if (isOff("perspective"))  filterPE.perspective = falsePE.perspective;
            if (isOff("commonTrans"))  filterPE.commonTrans = falsePE.commonTrans;
            if (isOff("gradient"))     filterPE.gradient = falsePE.gradient;
            if (isOff("framing"))      filterPE.framing = falsePE.framing;

            // Advanced
            if (isOff("retinex")) filterPE.retinex = falsePE.retinex;
            if (isOff("wavelet")) filterPE.wavelet = falsePE.wavelet;
            if (isOff("spot"))    filterPE.spot = falsePE.spot;
            if (isOff("cg"))      filterPE.cg = falsePE.cg;

            // Selective Editing
            if (isOff("locallab")) filterPE.locallab = falsePE.locallab;

            // Apply filter: combine only selected settings from source
            rtengine::procparams::ProcParams filteredPP;
            filterPE.combine(filteredPP, srcPP, true);

            rtengine::procparams::PartialProfile pp(&filteredPP, &filterPE);
            clipboard.setPartialProfile(pp);
        }
    }
}

void FileBrowser::pasteProfile ()
{

    if (clipboard.hasProcParams()) {
        std::vector<FileBrowserEntry*> mselected;
        {
            MYREADERLOCK(l, entryRW);

            for (unsigned int i = 0; i < selected.size(); i++) {
                mselected.push_back (static_cast<FileBrowserEntry*>(selected[i]));
            }
        }

        if (!tbl || mselected.empty()) {
            return;
        }

        if (!mselected.empty() && bppcl) {
            bppcl->beginBatchPParamsChange(mselected.size());
        }

        for (unsigned int i = 0; i < mselected.size(); i++) {
            // copying read only clipboard PartialProfile to a temporary one
            const rtengine::procparams::PartialProfile& cbPartProf = clipboard.getPartialProfile();
            rtengine::procparams::PartialProfile pastedPartProf(cbPartProf.pparams, cbPartProf.pedited, true);

            // applying the PartialProfile to the thumb's ProcParams
            mselected[i]->thumbnail->setProcParams (*pastedPartProf.pparams, pastedPartProf.pedited, FILEBROWSER, false);
            queueThumbnailParamsFlush (mselected[i]->thumbnail);
            pastedPartProf.deleteInstance();
        }

        if (!mselected.empty() && bppcl) {
            bppcl->endBatchPParamsChange();
        }

        queue_draw ();
    }
}

void FileBrowser::partPasteProfile ()
{

    if (clipboard.hasProcParams()) {

        std::vector<FileBrowserEntry*> mselected;
        {
            MYREADERLOCK(l, entryRW);

            for (unsigned int i = 0; i < selected.size(); i++) {
                mselected.push_back (static_cast<FileBrowserEntry*>(selected[i]));
            }
        }

        if (!tbl || mselected.empty()) {
            return;
        }

        auto toplevel = static_cast<Gtk::Window*> (get_toplevel ());
        PartialPasteDlg partialPasteDlg (M("PARTIALPASTE_DIALOGLABEL"), toplevel);

        partialPasteDlg.updateSpotWidget(clipboard.getPartialProfile().pparams);

        int i = partialPasteDlg.run ();

        if (i == Gtk::RESPONSE_OK) {

            if (!mselected.empty() && bppcl) {
                bppcl->beginBatchPParamsChange(mselected.size());
            }

            for (auto entry : mselected) {
                // copying read only clipboard PartialProfile to a temporary one, initialized to the thumb's ProcParams
                entry->thumbnail->createProcParamsForUpdate(false, false); // this can execute customprofilebuilder to generate param file
                const rtengine::procparams::PartialProfile& cbPartProf = clipboard.getPartialProfile();
                rtengine::procparams::PartialProfile pastedPartProf(&entry->thumbnail->getProcParams (), nullptr);

                // pushing the selected values of the clipboard PartialProfile to the temporary PartialProfile
                partialPasteDlg.applyPaste (pastedPartProf.pparams, pastedPartProf.pedited, cbPartProf.pparams, cbPartProf.pedited);

                // applying the temporary PartialProfile to the thumb's ProcParams
                entry->thumbnail->setProcParams (*pastedPartProf.pparams, pastedPartProf.pedited, FILEBROWSER, false);
                queueThumbnailParamsFlush (entry->thumbnail);
                pastedPartProf.deleteInstance();
            }

            if (!mselected.empty() && bppcl) {
                bppcl->endBatchPParamsChange();
            }

            queue_draw ();
        }

        partialPasteDlg.hide ();
    }
}

void FileBrowser::openDefaultViewer (int destination)
{
    bool success = true;

    {
        MYREADERLOCK(l, entryRW);

        if (selected.size() == 1) {
            success = (static_cast<FileBrowserEntry*>(selected[0]))->thumbnail->openDefaultViewer(destination);
        }
    }

    if (!success) {
        Gtk::MessageDialog msgd(getToplevelWindow(this), M("MAIN_MSG_IMAGEUNPROCESSED"), true, Gtk::MESSAGE_ERROR, Gtk::BUTTONS_OK, true);
        msgd.run ();
    }
}

bool FileBrowser::keyPressed (GdkEventKey* event)
{
    bool ctrl  = event->state & GDK_CONTROL_MASK;
    bool shift = event->state & GDK_SHIFT_MASK;
    bool alt   = event->state & GDK_MOD1_MASK;

    if ((event->keyval == GDK_KEY_C || event->keyval == GDK_KEY_c) && ctrl && shift) {
        menuItemActivated (copyTo);
        return true;
    } else if ((event->keyval == GDK_KEY_M || event->keyval == GDK_KEY_m) && ctrl && shift) {
        menuItemActivated (moveTo);
        return true;
    } else if ((event->keyval == GDK_KEY_C || event->keyval == GDK_KEY_c || event->keyval == GDK_KEY_Insert) && ctrl) {
        copyProfile ();
        return true;
    } else if ((event->keyval == GDK_KEY_V || event->keyval == GDK_KEY_v) && ctrl && !shift) {
        pasteProfile ();
        return true;
    } else if (event->keyval == GDK_KEY_Insert && shift) {
        pasteProfile ();
        return true;
    } else if ((event->keyval == GDK_KEY_V || event->keyval == GDK_KEY_v) && ctrl && shift) {
        partPasteProfile ();
        return true;
    } else if (event->keyval == GDK_KEY_Delete && !shift) {
        menuItemActivated (trash);
        return true;
    } else if (event->keyval == GDK_KEY_Delete && shift) {
        menuItemActivated (untrash);
        return true;
    } else if ((event->keyval == GDK_KEY_B || event->keyval == GDK_KEY_b) && ctrl && !shift) {
        menuItemActivated (develop);
        return true;
    } else if ((event->keyval == GDK_KEY_B || event->keyval == GDK_KEY_b) && ctrl && shift) {
        menuItemActivated (developfast);
        return true;
    } else if ((event->keyval == GDK_KEY_A || event->keyval == GDK_KEY_a) && ctrl) {
        menuItemActivated (selall);
        return true;
    } else if (event->keyval == GDK_KEY_F2 && !ctrl) {
        menuItemActivated (rename);
        return true;
    } else if (event->keyval == GDK_KEY_F3 && !(ctrl || shift || alt)) { // open Previous image from FileBrowser perspective
        FileBrowser::openPrevImage ();
        return true;
    } else if (event->keyval == GDK_KEY_F4 && !(ctrl || shift || alt)) { // open Next image from FileBrowser perspective
        FileBrowser::openNextImage ();
        return true;
    } else if (event->keyval == GDK_KEY_Left) {
        selectPrev (1, shift);
        return true;
    } else if (event->keyval == GDK_KEY_Right) {
        selectNext (1, shift);
        return true;
    } else if (event->keyval == GDK_KEY_Up) {
        selectPrev (rowStepDistance (false), shift);
        return true;
    } else if (event->keyval == GDK_KEY_Down) {
        selectNext (rowStepDistance (true), shift);
        return true;
    } else if (event->keyval == GDK_KEY_Home) {
        selectFirst (shift);
        return true;
    } else if (event->keyval == GDK_KEY_End) {
        selectLast (shift);
        return true;
    } else if(event->keyval == GDK_KEY_Return || event->keyval == GDK_KEY_KP_Enter) {
        std::vector<FileBrowserEntry*> mselected;

        for (size_t i = 0; i < selected.size(); i++) {
            mselected.push_back (static_cast<FileBrowserEntry*>(selected[i]));
        }

        openRequested(mselected);
    } else if (event->keyval == GDK_KEY_F5) {
        int dest = 1;

        if (event->state & GDK_SHIFT_MASK) {
            dest = 2;
        } else if (event->state & GDK_CONTROL_MASK) {
            dest = 3;
        }

        openDefaultViewer (dest);
        return true;
    } else if (event->keyval == GDK_KEY_Page_Up) {
        scrollPage(GDK_SCROLL_UP);
        return true;
    } else if (event->keyval == GDK_KEY_Page_Down) {
        scrollPage(GDK_SCROLL_DOWN);
        return true;
    }

    if (!shift && !ctrl && !alt && !steep::shortcut::altGr(*event)) { // pick/reject flags
        switch(event->keyval) {
        case GDK_KEY_p:
        case GDK_KEY_P:
            requestPick (1);
            return true;
        case GDK_KEY_u:
        case GDK_KEY_U:
            requestPick (0);
            return true;
        case GDK_KEY_x:
        case GDK_KEY_X:
            requestPick (-1);
            return true;
        }
    }

    const int number = steep::shortcut::digit(*event);
    const auto action = steep::shortcut::photoAction(*event, number);
    if (action == steep::shortcut::PhotoAction::Rank) {
        requestRanking(number);
        return true;
    }
    if (action == steep::shortcut::PhotoAction::Color) {
        requestColorLabel(number);
        return true;
    }

    return false;
}

void FileBrowser::saveThumbnailHeight (int height)
{
    auto& options = App::get().mut_options();
    if (!options.sameThumbSize && getLocation() == THLOC_EDITOR) {
        options.thumbSizeTab = height;
    } else {
        options.thumbSize = height;
    }
}

int FileBrowser::getThumbnailHeight ()
{
    const auto& options = App::get().options();
    // The user could have manually forced the option to a too big value
    if (!options.sameThumbSize && getLocation() == THLOC_EDITOR) {
        // Upper bound matches the filmstrip size slider's maximum
        return std::max(std::min(options.thumbSizeTab, 220), 10);
    } else {
        return std::max(std::min(options.thumbSize, 800), 10);
    }
}

void FileBrowser::enableTabMode(bool enable)
{
    ThumbBrowserBase::enableTabMode(enable);
    const auto& options = App::get().options();
    if (options.inspectorWindow) {
        if (enable) {
            inspect->remove_accelerator(pmenu->get_accel_group(), GDK_KEY_f, (Gdk::ModifierType)0);
        }
        else {
            inspect->add_accelerator ("activate", pmenu->get_accel_group(), GDK_KEY_f, (Gdk::ModifierType)0, Gtk::ACCEL_VISIBLE);
        }
    }
}

void FileBrowser::applyMenuItemActivated (ProfileStoreLabel *label)
{
    MYREADERLOCK(l, entryRW);

    const rtengine::procparams::PartialProfile* partProfile = ProfileStore::getInstance()->getProfile (label->entry);

    if (partProfile->pparams && !selected.empty()) {
        if (bppcl) {
            bppcl->beginBatchPParamsChange(selected.size());
        }

        for (size_t i = 0; i < selected.size(); i++) {
            (static_cast<FileBrowserEntry*>(selected[i]))->thumbnail->setProcParams (*partProfile->pparams, partProfile->pedited, FILEBROWSER, false);
            queueThumbnailParamsFlush ((static_cast<FileBrowserEntry*>(selected[i]))->thumbnail);
        }

        if (bppcl) {
            bppcl->endBatchPParamsChange();
        }

        queue_draw ();
    }
}

void FileBrowser::applyPartialMenuItemActivated (ProfileStoreLabel *label)
{

    {
        MYREADERLOCK(l, entryRW);

        if (!tbl || selected.empty()) {
            return;
        }
    }

    const rtengine::procparams::PartialProfile* srcProfiles = ProfileStore::getInstance()->getProfile (label->entry);

    if (srcProfiles->pparams) {

        auto toplevel = static_cast<Gtk::Window*> (get_toplevel ());
        PartialPasteDlg partialPasteDlg (M("PARTIALPASTE_DIALOGLABEL"), toplevel);

        partialPasteDlg.updateSpotWidget(srcProfiles->pparams);

        if (partialPasteDlg.run() == Gtk::RESPONSE_OK) {

            MYREADERLOCK(l, entryRW);

            if (bppcl) {
                bppcl->beginBatchPParamsChange(selected.size());
            }

            for (size_t i = 0; i < selected.size(); i++) {
                selected[i]->thumbnail->createProcParamsForUpdate(false, false);  // this can execute customprofilebuilder to generate param file

                rtengine::procparams::PartialProfile dstProfile(true);
                *dstProfile.pparams = (static_cast<FileBrowserEntry*>(selected[i]))->thumbnail->getProcParams ();
                dstProfile.set(true);
                dstProfile.pedited->locallab.spots.resize(dstProfile.pparams->locallab.spots.size(), LocallabParamsEdited::LocallabSpotEdited(true));
                partialPasteDlg.applyPaste (dstProfile.pparams, dstProfile.pedited, srcProfiles->pparams, srcProfiles->pedited);
                (static_cast<FileBrowserEntry*>(selected[i]))->thumbnail->setProcParams (*dstProfile.pparams, dstProfile.pedited, FILEBROWSER, false);
                queueThumbnailParamsFlush ((static_cast<FileBrowserEntry*>(selected[i]))->thumbnail);
                dstProfile.deleteInstance();
            }

            if (bppcl) {
                bppcl->endBatchPParamsChange();
            }

            queue_draw ();
        }

        partialPasteDlg.hide ();
    }
}

bool FileBrowser::applyPassThroughFilterFast (const BrowserFilter& filter)
{
    if (!filter.isPassThrough() || !filterPassThrough_) {
        return false;
    }

    this->filter = filter;
    filterPassThrough_ = true;
    if (!layoutPaused_()) {
        flushPendingInserts_();
    }

    {
        MYWRITERLOCK(l, entryRW);
        numFiltered = static_cast<int>(fd.size());
    }

    tbl->filterApplied();
    redraw(nullptr, true);
    return true;
}

void FileBrowser::applyFilter (const BrowserFilter& filter)
{

    const bool wasShowingOriginal = this->filter.showOriginal;
    this->filter = filter;
    filterPassThrough_ = this->filter.isPassThrough();
    if (!layoutPaused_()) {
        flushPendingInserts_();
    }

    // remove items not complying the filter from the selection
    bool selchanged = false;
    numFiltered = 0;
    {
        MYWRITERLOCK(l, entryRW);

        if (filter.showOriginal) {
            ensureOriginalFamiliesCurrent_();
            refreshAllOriginalFamilies_();
        } else if (wasShowingOriginal) {
            clearOriginalMarks_();
        }

        for (size_t i = 0; i < fd.size(); i++) {
            const bool passesFilter = filterPassThrough_ || checkFilter(fd[i]);
            fd[i]->filtered = !passesFilter;
            if (passesFilter) {
                ++numFiltered;
            }
        }
        selchanged = steep::browser::pruneSelection(selected, lastClicked, anchor);
    }

    if (selchanged) {
        notifySelectionListener ();
    }

    // Passing a filter does not mean a tile is on screen. The draw following
    // layout requests the entire current viewport, even for partial damage.
    tbl->filterApplied();
    redraw(nullptr, true);
}

bool FileBrowser::pinEntryAfter (const Glib::ustring& path, const Glib::ustring& anchorPath)
{
    bool found = false;

    {
        MYWRITERLOCK(l, entryRW);

        for (auto* entry : fd) {
            if (entry->filename == path) {
                entry->pinAfter = anchorPath;
                found = true;
                break;
            }
        }

        if (found) {
            applyPinnedOrder_();
            entriesOrderChanged_();
        }
    }

    if (found) {
        redraw();
    }

    return found;
}

bool FileBrowser::checkFilter (ThumbBrowserEntryBase* entryb) const   // true -> entry complies filter
{
    // Pinned partners (double-exposure "edit this layer") stay visible next
    // to their anchor no matter what the browser filter says.
    if (!entryb->pinAfter.empty()) {
        return true;
    }

    if (filterPassThrough_) {
        return true;
    }

    FileBrowserEntry* entry = static_cast<FileBrowserEntry*>(entryb);

    if (!PhotoTags::instance().matches(entry->filename, filter.tagFilter,
            filter.tagMatchAll, filter.tagUntagged)) return false;

    // Album whitelist filter: if active, only show files in the album
    if (!filter.albumWhitelist.empty()) {
        const std::string& entryKey = entry->getBrowserPathKey();
        const bool inAlbum = entryKey.empty()
            ? filter.albumWhitelist.find(browserPathKey(entry->filename)) != filter.albumWhitelist.end()
            : filter.albumWhitelist.find(entryKey) != filter.albumWhitelist.end();

        if (!inAlbum) {
            return false;
        }
    }

    if (filter.showOriginal && entry->getOriginal()) {
        return false;
    }

    // return false if pick filter settings are not satisfied
    {
        int pick = entry->thumbnail->getPick();
        if (filter.hideRejects && pick == -1) {
            return false;
        }
        if ((pick == 1 && !filter.showPicked) ||
            (pick == -1 && !filter.showRejected) ||
            (pick == 0 && !filter.showUnflagged)) {
            return false;
        }
    }

    // return false if basic filter settings are not satisfied
    if ((!filter.showRanked[entry->thumbnail->getRank()] ) ||
            (!filter.showCLabeled[entry->thumbnail->getColorLabel()] ) ||

            ((entry->thumbnail->hasProcParams() && filter.showEdited[0]) && !filter.showEdited[1]) ||
            ((!entry->thumbnail->hasProcParams() && filter.showEdited[1]) && !filter.showEdited[0]) ||

            ((entry->thumbnail->isRecentlySaved() && filter.showRecentlySaved[0]) && !filter.showRecentlySaved[1]) ||
            ((!entry->thumbnail->isRecentlySaved() && filter.showRecentlySaved[1]) && !filter.showRecentlySaved[0]) ||

            (entry->thumbnail->getTrashed() && !filter.showTrash) ||
            (!entry->thumbnail->getTrashed() && !filter.showNotTrash)) {
        return false;
    }

    // Filetype filter from filter bar dropdown
    if (!filter.filetypeFilter.empty()) {
        const CacheImageData* cfs = entry->thumbnail->getCacheImageData();
        if (filter.filetypeFilter.find(cfs->getFiletypeUpper()) == filter.filetypeFilter.end()) {
            return false;
        }
    }

    // return false if query is not satisfied
    if (!filter.vFilterStrings.empty()) {
        // check if image's FileName contains queryFileName (case insensitive)
        // TODO should we provide case-sensitive search option via preferences?
        const std::string& FileName = entry->getBrowserFileNameUpper();
        int iFilenameMatch = 0;

        for (const auto& filterString : filter.vFilterStrings) {
            if (FileName.find(filterString) != std::string::npos) {
                ++iFilenameMatch;
                break;
            }
        }

        if (filter.matchEqual) {
            if (iFilenameMatch == 0) { //none of the vFilterStrings found in FileName
                return false;
            }
        } else {
            if (iFilenameMatch > 0) { // match is found for at least one of vFilterStrings in FileName
                return false;
            }
        }
    }

    if (!filter.exifFilterEnabled) {
        return true;
    }

    // check exif filter
    const CacheImageData* cfs = entry->thumbnail->getCacheImageData();
    double tol = 0.01;
    double tol2 = 1e-8;

    if (!cfs->exifValid) {
        return (!filter.exifFilter.filterCamera || filter.exifFilter.cameras.count(cfs->getCameraName()) > 0)
               && (!filter.exifFilter.filterLens || filter.exifFilter.lenses.count(cfs->getLensRaw()) > 0)
               && (!filter.exifFilter.filterFiletype || filter.exifFilter.filetypes.count(cfs->getFiletypeRaw()) > 0)
               && (!filter.exifFilter.filterExpComp || filter.exifFilter.expcomp.count(cfs->getExpCompRaw()) > 0);
    }

    if (filter.exifFilter.filterShutter) {
        const double shutter = rtengine::FramesMetaData::shutterFromString(
            rtengine::FramesMetaData::shutterToString(cfs->shutter));
        if (shutter < filter.exifFilter.shutterFrom - tol2 || shutter > filter.exifFilter.shutterTo + tol2) {
            return false;
        }
    }

    if (filter.exifFilter.filterFNumber) {
        const double fnumber = rtengine::FramesMetaData::apertureFromString(
            rtengine::FramesMetaData::apertureToString(cfs->fnumber));
        if (fnumber < filter.exifFilter.fnumberFrom - tol2 || fnumber > filter.exifFilter.fnumberTo + tol2) {
            return false;
        }
    }

    return
        (!filter.exifFilter.filterFocalLen || (cfs->focalLen >= filter.exifFilter.focalFrom - tol && cfs->focalLen <= filter.exifFilter.focalTo + tol))
        && (!filter.exifFilter.filterISO     || (cfs->iso >= filter.exifFilter.isoFrom && cfs->iso <= filter.exifFilter.isoTo))
        && (!filter.exifFilter.filterExpComp || filter.exifFilter.expcomp.count(cfs->getExpCompRaw()) > 0)
        && (!filter.exifFilter.filterCamera  || filter.exifFilter.cameras.count(cfs->getCameraName()) > 0)
        && (!filter.exifFilter.filterLens    || filter.exifFilter.lenses.count(cfs->getLensRaw()) > 0)
        && (!filter.exifFilter.filterFiletype  || filter.exifFilter.filetypes.count(cfs->getFiletypeRaw()) > 0);
}

namespace
{
// Existing profiles take the metadata-only path in createProcParamsForUpdate.
// A first flag can install defaults or invoke the custom profile builder.
class FlagBatch
{
public:
    FlagBatch(BatchPParamsChangeListener* listener, const std::vector<FileBrowserEntry*>& entries)
    {
        if (listener && std::any_of(entries.begin(), entries.end(), [](const FileBrowserEntry* entry) {
                return !entry->thumbnail->hasProcParams();
            })) {
            listener_ = listener;
            deferred_.reserve(entries.size());
            listener_->beginBatchPParamsChange(entries.size());
        }
    }

    void persist(Thumbnail* thm)
    {
        if (!listener_) {
            queueThumbnailParamsFlush(thm);
            return;
        }
        // A filter may change the selection before the batch panel reads
        // the new defaults. Keep the thumbnail alive across those callbacks.
        thm->increaseRef();
        deferred_.emplace_back(thm, [](Thumbnail* held) { held->decreaseRef(); });
    }

    void finish()
    {
        if (listener_) {
            // Initialisation reads the selected params. Posting writes first
            // would make GTK wait for the disk under the same thumbnail lock.
            listener_->endBatchPParamsChange();
            for (const auto& thm : deferred_) {
                queueThumbnailParamsFlush(thm.get());
            }
        }
    }

private:
    BatchPParamsChangeListener* listener_ = nullptr;
    std::vector<std::unique_ptr<Thumbnail, void(*)(Thumbnail*)>> deferred_;
};

// Tell the folder tree which folders' rating / flag / label summaries changed.
void notifyFolderFlags(const std::vector<FileBrowserEntry*>& tbe)
{
    std::set<std::string> dirs;
    for (const auto* e : tbe) {
        if (e) {
            dirs.insert(Glib::path_get_dirname(e->filename));
        }
    }
    for (const auto& d : dirs) {
        DirBrowser::folderFlagsChanged().emit(d);
    }
}
}

void FileBrowser::refreshAfterFlagChange_(const std::vector<FileBrowserEntry*>& entries)
{
    const auto sort = App::get().options().sortMethod;
    bool relayout = filter.showOriginal || folderGrouping() || layoutPaused_() || redrawPending_
        || relayoutConn_.connected() || sort == Options::SORT_BY_RANK || sort == Options::SORT_BY_LABEL;
    if (!relayout) {
        MyMutex::MyLock lock(pendingMutex_);
        relayout = !pendingInserts_.empty();
    }
    if (!relayout) {
        MYREADERLOCK(l, entryRW);
        for (auto* entry : entries) {
            const bool passes = filterPassThrough_ || checkFilter(entry);
            if (passes != !entry->filtered) {
                relayout = true;
                break;
            }
        }
    }

    if (relayout) {
        applyFilter(filter);
        return;
    }

    // No visibility or order change. Keep the grid, scroll position, counts
    // and selection intact and repaint the overlays without walking the folder.
    tbl->filterApplied();
    queue_draw();
}

void FileBrowser::toTrashRequested (std::vector<FileBrowserEntry*> tbe)
{

    for (size_t i = 0; i < tbe.size(); i++) {
        if (tbe[i]->thumbnail->getTrashed()) {
            continue;
        }

        tbe[i]->thumbnail->createProcParamsForUpdate(false, false, true, false);
        tbe[i]->thumbnail->setTrashed (true);

        if (tbe[i]->getThumbButtonSet()) {
            tbe[i]->getThumbButtonSet()->setRank (tbe[i]->thumbnail->getRank());
            tbe[i]->getThumbButtonSet()->setColorLabel (tbe[i]->thumbnail->getColorLabel());
        }
        queueThumbnailPersist(tbe[i]->thumbnail);
    }

    trash_changed().emit();
    applyFilter (filter);
    notifyFolderFlags(tbe);
}

void FileBrowser::fromTrashRequested (std::vector<FileBrowserEntry*> tbe)
{

    for (size_t i = 0; i < tbe.size(); i++) {
        // if thumbnail was marked inTrash=true then param file must be there, no need to run customprofilebuilder

        if (!tbe[i]->thumbnail->getTrashed()) {
            continue;
        }

        tbe[i]->thumbnail->setTrashed (false);

        if (tbe[i]->getThumbButtonSet()) {
            tbe[i]->getThumbButtonSet()->setRank (tbe[i]->thumbnail->getRank());
            tbe[i]->getThumbButtonSet()->setColorLabel (tbe[i]->thumbnail->getColorLabel());
        }
        queueThumbnailPersist(tbe[i]->thumbnail);
    }

    trash_changed().emit();
    applyFilter (filter);
    notifyFolderFlags(tbe);
}

void FileBrowser::sortMethodRequested (int method)
{
    auto& options = App::get().mut_options();
    options.sortMethod = Options::SortMethod(method);
    resort ();
}

void FileBrowser::setSortMethod (int method)
{
    if (method < 0 || method >= Options::SORT_METHOD_COUNT) {
        return;
    }
    if (sortMethod[method] && !sortMethod[method]->get_active()) {
        sortMethod[method]->set_active(true);   // activates: sortMethodRequested
    } else {
        sortMethodRequested(method);
    }
}

void FileBrowser::setSortDescending (bool descending)
{
    const int i = descending ? 1 : 0;
    if (sortOrder[i] && !sortOrder[i]->get_active()) {
        sortOrder[i]->set_active(true);         // activates: sortOrderRequested
    } else {
        sortOrderRequested(i);
    }
}

void FileBrowser::sortOrderRequested (int order)
{
    auto& options = App::get().mut_options();
    options.sortDescending = !!order;
    resort ();
}

void FileBrowser::requestRotateSelected (int degrees)
{
    std::vector<FileBrowserEntry*> mselected;
    {
        MYREADERLOCK(l, entryRW);
        mselected.reserve(selected.size());
        for (auto* sel : selected) {
            mselected.push_back(static_cast<FileBrowserEntry*>(sel));
        }
    }

    if (mselected.empty()) {
        return;
    }

    if (bppcl) {
        bppcl->beginBatchPParamsChange(mselected.size());
    }

    for (auto* entry : mselected) {
        entry->thumbnail->createProcParamsForUpdate(false, false, true, false);
        rtengine::procparams::ProcParams pp = entry->thumbnail->getProcParamsCopy();
        pp.coarse.rotate = ((pp.coarse.rotate + degrees) % 360 + 360) % 360;
        entry->thumbnail->setProcParams(pp, nullptr, FILEBROWSER, false);
        queueThumbnailPersist(entry->thumbnail);
    }

    if (bppcl) {
        bppcl->endBatchPParamsChange();
    }

    queue_draw();
}

void FileBrowser::queueThumbnailPersist (Thumbnail* thm)
{
    // The rank/label/pick is already applied in memory. The write used to
    // drain in idle chunks on the GUI thread, four files per tick, and the
    // first star click after the photo disk had spun down froze the window
    // while it woke. The editor's background writer does it instead (same
    // updateCache, under the thumbnail's mutex, drained at exit).
    queueThumbnailParamsFlush(thm);
}

void FileBrowser::rankingRequested (std::vector<FileBrowserEntry*> tbe, int rank)
{

    FlagBatch batch(bppcl, tbe);

    for (size_t i = 0; i < tbe.size(); i++) {

        // try to load the last saved parameters from the cache or from the paramfile file
        bool paramsMayHaveChanged = false;
        tbe[i]->thumbnail->createProcParamsForUpdate(false, false, true, false, &paramsMayHaveChanged);  // this can execute customprofilebuilder to generate param file in "flagging" mode

        // Only when a custom profile builder actually rewrote the params.
        // Notifying unconditionally dropped the rendered preview and forced
        // a re-render, so the thumbnail blinked out and back on every rank
        // change even though a rank alters no pixels.
        if (paramsMayHaveChanged) {
            tbe[i]->thumbnail->notifylisterners_procParamsChanged(FILEBROWSER);
        }

        tbe[i]->thumbnail->setRank (rank);
        // The serial writer saves the profile and rank together.
        batch.persist(tbe[i]->thumbnail);

        auto* thumbButtonSet = rank > 0 ? tbe[i]->ensureThumbButtonSet(this) : tbe[i]->getThumbButtonSet();
        if (thumbButtonSet) {
            thumbButtonSet->setRank (tbe[i]->thumbnail->getRank());
        }

        // Trigger overlay animation (all entries animate in parallel)
        tbe[i]->startRatingAnimation();
    }

    refreshAfterFlagChange_(tbe);
    notifyFolderFlags(tbe);

    batch.finish();
}

void FileBrowser::colorlabelRequested (std::vector<FileBrowserEntry*> tbe, int colorlabel)
{

    FlagBatch batch(bppcl, tbe);

    for (size_t i = 0; i < tbe.size(); i++) {
        // try to load the last saved parameters from the cache or from the paramfile file
        bool paramsMayHaveChanged = false;
        tbe[i]->thumbnail->createProcParamsForUpdate(false, false, true, false, &paramsMayHaveChanged);  // this can execute customprofilebuilder to generate param file in "flagging" mode

        // See rankRequested: a colour label changes no pixels, so only a
        // profile builder that really rewrote the params justifies the
        // re-render this notification triggers.
        if (paramsMayHaveChanged) {
            tbe[i]->thumbnail->notifylisterners_procParamsChanged(FILEBROWSER);
        }

        tbe[i]->thumbnail->setColorLabel (colorlabel);
        batch.persist(tbe[i]->thumbnail);
        auto* thumbButtonSet = colorlabel > 0 ? tbe[i]->ensureThumbButtonSet(this) : tbe[i]->getThumbButtonSet();
        if (thumbButtonSet) {
            thumbButtonSet->setColorLabel (tbe[i]->thumbnail->getColorLabel());
        }

        // Trigger overlay animation (all entries animate in parallel)
        tbe[i]->startColorLabelAnimation();
    }

    refreshAfterFlagChange_(tbe);
    notifyFolderFlags(tbe);

    batch.finish();
}

void FileBrowser::requestRanking(int rank)
{
    std::vector<FileBrowserEntry*> mselected;
    {
        MYREADERLOCK(l, entryRW);

        for (size_t i = 0; i < selected.size(); i++) {
            mselected.push_back (static_cast<FileBrowserEntry*>(selected[i]));
        }
    }

    rankingRequested (mselected, rank);
}

void FileBrowser::requestColorLabel(int colorlabel)
{
    std::vector<FileBrowserEntry*> mselected;
    {
        MYREADERLOCK(l, entryRW);

        for (size_t i = 0; i < selected.size(); i++) {
            mselected.push_back (static_cast<FileBrowserEntry*>(selected[i]));
        }
    }

    colorlabelRequested (mselected, colorlabel);
}

std::vector<FileBrowserEntry*> FileBrowser::getRejectedEntries ()
{
    std::vector<FileBrowserEntry*> rejects;
    MYREADERLOCK(l, entryRW);

    for (auto* entry : fd) {
        auto* fileEntry = static_cast<FileBrowserEntry*>(entry);
        if (fileEntry->thumbnail && fileEntry->thumbnail->getPick() == -1) {
            rejects.push_back(fileEntry);
        }
    }

    return rejects;
}

namespace {

// Auto-cull verdict from the same scene statistics the auto-edit uses.
// Tolerances are 0-100; higher culls more aggressively. The verdicts are
// deliberately conservative: only blatant garbage should ever be flagged.
const char* autoCullReason (const AutoGradeFeatures& f, int focusTolerance, int exposureTolerance)
{
    if (!f.valid) {
        return nullptr;
    }

    const double focusT = focusTolerance / 100.0;
    const double exposureT = exposureTolerance / 100.0;

    // Blatant failures regardless of tolerance: essentially uniform black or
    // white frames (lens cap, misfire, blown test shot).
    if (f.dynamicRange < 0.045 && (f.medianLuma < 0.04 || f.medianLuma > 0.96)) {
        return f.medianLuma < 0.04 ? "FILEBROWSER_CULL_BLACK" : "FILEBROWSER_CULL_WHITE";
    }

    // Out of focus. Mean gradient conflates smooth composition with blur —
    // a tack-sharp portrait against bokeh has a LOW mean gradient — so the
    // primary signal is the strong-edge fraction: any in-focus image (even
    // a soft portrait) produces some hard local edges, while a defocused
    // frame has essentially none. Mean gradient stays only as a co-signal.
    const double strongEdgeThreshold = 0.00002 + 0.00034 * focusT;
    if (f.strongEdgeFraction < strongEdgeThreshold
            && f.edgeDensity < 0.008 + 0.010 * focusT) {
        return "FILEBROWSER_CULL_SOFT";
    }

    // Overexposed: TRUE clipped whites dominating the frame. Bright high-key
    // and snow scenes have lots of bright pixels but few actual clips. At
    // default strictness well over half the frame must be genuinely blown.
    const double clipThreshold = 0.80 - 0.40 * exposureT;
    if (f.clippedFraction > clipThreshold) {
        return "FILEBROWSER_CULL_HIGHLIGHTS";
    }

    // Severely underexposed with nothing bright anywhere and almost no
    // tonal range. Real night scenes keep specular lights (highlights) and
    // far more range than this.
    const double underThreshold = 0.005 + 0.018 * exposureT;
    if (f.medianLuma < underThreshold
            && f.highlightFraction < 0.002
            && f.dynamicRange < 0.10) {
        return "FILEBROWSER_CULL_DARK";
    }

    return nullptr;
}

}

void FileBrowser::startAutoCull (int focusTolerance, int exposureTolerance)
{
    if (quickActionRunning_ || !tbl) {
        return;
    }

    struct AutoCullState {
        std::vector<CullDecision> thumbnails;
        size_t failed = 0;
        size_t skipped = 0;
        std::shared_ptr<std::atomic<bool>> cancel;
        std::mutex resultsMutex;
        std::vector<CullDecision> readyRejects;
        std::atomic<size_t> analyzed{0};
        std::atomic<bool> analysisFinished{false};
    };

    auto state = std::make_shared<AutoCullState>();
    state->cancel = std::make_shared<std::atomic<bool>>(false);
    autoCullCancel_ = state->cancel;

    {
        MYREADERLOCK(l, entryRW);
        state->thumbnails.reserve(fd.size());
        for (auto* entry : fd) {
            auto* fileEntry = static_cast<FileBrowserEntry*>(entry);
            auto* photo = fileEntry->thumbnail;
            if (!photo || photo->getPick() == -1) {
                ++state->skipped;
                continue;
            }
            photo->increaseRef();
            state->thumbnails.push_back({
                std::shared_ptr<Thumbnail>(photo, [](Thumbnail* p) { p->decreaseRef(); }),
                photo->getPick(), nullptr});
        }
    }

    if (state->thumbnails.empty()) {
        tbl->quickActionProgress(M("FILEBROWSER_AUTOCULL"), 0.0);
        Gtk::MessageDialog empty(M("FILEBROWSER_CULL_NO_ELIGIBLE"), false, Gtk::MESSAGE_INFO);
        if (auto* parent = dynamic_cast<Gtk::Window*>(get_toplevel())) empty.set_transient_for(*parent);
        empty.run();
        return;
    }

    // An empty run must not discard the last set of restorable decisions.
    autoCullHasReport_ = false;
    autoCullUndo_.clear();

    quickActionRunning_ = true;
    tbl->quickActionProgress(M("FILEBROWSER_AUTOCULL"), 0.01);

    if (autoCullDone_.valid()) {
        autoCullDone_.get();
    }

    autoCullDone_ = steep::runBackgroundJoinable([state, focusTolerance, exposureTolerance]() {
        for (auto& item : state->thumbnails) {
            if (state->cancel->load(std::memory_order_acquire)) {
                break;
            }

            try {
                const AutoGradeFeatures features = analyzeSteepAutoGrade(*item.photo);
                if (!features.valid) ++state->failed;
                item.reason = autoCullReason(features, focusTolerance, exposureTolerance);
                if (item.reason) {
                    std::lock_guard<std::mutex> lock(state->resultsMutex);
                    state->readyRejects.push_back(item);
                }
            } catch (...) {
                ++state->failed;
                fileBrowserPerfLog("[autoCull] analysis failed for %s\n", item.photo->getFileName().c_str());
            }

            state->analyzed.fetch_add(1, std::memory_order_release);
        }

        state->analysisFinished.store(true, std::memory_order_release);
    }, steep::Lane::CPU);

    autoCullPollConnection_.disconnect();
    autoCullPollConnection_ = Glib::signal_timeout().connect(
        [this, state]() -> bool {
            // Read completion before draining. Otherwise the worker could
            // publish the final rejection between the swap and the check.
            const bool finished = state->analysisFinished.load(std::memory_order_acquire);
            std::vector<CullDecision> culled;
            {
                std::lock_guard<std::mutex> lock(state->resultsMutex);
                culled.swap(state->readyRejects);
            }

            if (!culled.empty()) {
                if (bppcl) {
                    bppcl->beginBatchPParamsChange(culled.size());
                }
                for (auto& item : culled) {
                    auto* thm = item.photo.get();
                    // A manual change during analysis wins.
                    if (thm->getPick() != item.previousPick) continue;
                    thm->setPick(-1);
                    queueThumbnailPersist(thm);
                    autoCullUndo_.push_back(std::move(item));
                }
                if (bppcl) {
                    bppcl->endBatchPParamsChange();
                }
                queue_draw();
            }

            const size_t analyzed = state->analyzed.load(std::memory_order_acquire);
            tbl->quickActionProgress(
                Glib::ustring::compose(
                    "%1 %2/%3",
                    M("FILEBROWSER_AUTOCULL"),
                    analyzed,
                    state->thumbnails.size()),
                std::max(0.01, static_cast<double>(analyzed) / state->thumbnails.size()));

            if (!finished) {
                return true;
            }

            if (autoCullDone_.valid()) {
                autoCullDone_.get();
            }

            autoCullReviewed_ = analyzed - state->failed;
            autoCullFailed_ = state->failed;
            autoCullSkipped_ = state->skipped;
            autoCullRejected_ = autoCullUndo_.size();
            autoCullHasReport_ = true;
            state->thumbnails.clear();
            std::set<std::string> folders;
            for (const auto& item : autoCullUndo_) {
                folders.insert(Glib::path_get_dirname(item.photo->getFileName()));
            }
            for (const auto& dir : folders) DirBrowser::folderFlagsChanged().emit(dir);

            tbl->quickActionProgress(
                Glib::ustring::compose(
                    "%1: %2",
                    M("FILEBROWSER_AUTOCULL"),
                    Glib::ustring::compose(M("FILEBROWSER_AUTOCULL_RESULT"), autoCullUndo_.size())),
                0.0);
            quickActionRunning_ = false;

            applyFilter(filter);
            queue_draw();
            Glib::signal_idle().connect_once(sigc::mem_fun(*this, &FileBrowser::showAutoCullResults));
            return false;
        },
        60,
        G_PRIORITY_DEFAULT_IDLE);
}

void FileBrowser::discardChangedCullDecisions()
{
    // A photographer can unflag or pick a reject directly in the browser.
    // Do not offer to overwrite that later decision when reopening results.
    autoCullUndo_.erase(std::remove_if(autoCullUndo_.begin(), autoCullUndo_.end(),
        [](const CullDecision& item) { return item.photo->getPick() != -1; }), autoCullUndo_.end());
}

void FileBrowser::restoreCullDecisions(const std::unordered_set<Thumbnail*>* selected)
{
    if (quickActionRunning_) return;
    discardChangedCullDecisions();
    const auto restore = [selected](const CullDecision& item) {
        return !selected || selected->count(item.photo.get()) != 0;
    };
    const size_t restored = std::count_if(autoCullUndo_.begin(), autoCullUndo_.end(), restore);
    if (!restored) return;

    if (bppcl) bppcl->beginBatchPParamsChange(restored);
    std::set<std::string> folders;
    for (const auto& item : autoCullUndo_) {
        if (!restore(item)) continue;
        item.photo->setPick(item.previousPick);
        queueThumbnailPersist(item.photo.get());
        folders.insert(Glib::path_get_dirname(item.photo->getFileName()));
    }
    autoCullUndo_.erase(std::remove_if(autoCullUndo_.begin(), autoCullUndo_.end(), restore),
                        autoCullUndo_.end());
    if (bppcl) bppcl->endBatchPParamsChange();
    for (const auto& dir : folders) DirBrowser::folderFlagsChanged().emit(dir);
    if (tbl) {
        tbl->quickActionProgress(
            Glib::ustring::compose(M("FILEBROWSER_AUTOCULL_UNDONE"), restored), 0.0);
    }
    applyFilter(filter);
    queue_draw();
}

void FileBrowser::undoAutoCull ()
{
    restoreCullDecisions(nullptr);
}

void FileBrowser::showAutoCullResults()
{
    if (!autoCullHasReport_ || quickActionRunning_) return;
    discardChangedCullDecisions();

    Gtk::Dialog dialog(M("FILEBROWSER_CULL_TITLE"), true);
    if (auto* parent = dynamic_cast<Gtk::Window*>(get_toplevel())) dialog.set_transient_for(*parent);
    auto* content = dialog.get_content_area();
    content->set_border_width(16);
    content->set_spacing(10);
    Gtk::Label summary, details, hint;
    for (auto* label : {&summary, &details, &hint}) {
        label->set_halign(Gtk::ALIGN_START);
        label->set_line_wrap(true);
        label->set_max_width_chars(80);
    }
    summary.set_text(Glib::ustring::compose(M("FILEBROWSER_CULL_SUMMARY"),
        autoCullReviewed_, autoCullRejected_, autoCullReviewed_ - autoCullRejected_));
    content->pack_start(summary, Gtk::PACK_SHRINK);
    if (autoCullSkipped_ || autoCullFailed_) {
        details.set_text(Glib::ustring::compose(M("FILEBROWSER_CULL_SKIPPED"),
            autoCullSkipped_, autoCullFailed_));
        content->pack_start(details, Gtk::PACK_SHRINK);
    }
    content->pack_start(hint, Gtk::PACK_SHRINK);

    struct Columns : Gtk::TreeModel::ColumnRecord {
        Gtk::TreeModelColumn<unsigned int> index;
        Gtk::TreeModelColumn<Glib::ustring> name, reason, previous, path;
        Columns() { add(index); add(name); add(reason); add(previous); add(path); }
    } cols;
    auto rows = Gtk::ListStore::create(cols);
    Gtk::TreeView list(rows);
    list.append_column(M("GENERAL_FILE"), cols.name);
    list.append_column(M("FILEBROWSER_CULL_REASON"), cols.reason);
    list.append_column(M("FILEBROWSER_CULL_PRIOR"), cols.previous);
    list.set_tooltip_column(cols.path.index());
    list.set_search_column(cols.name.index());
    list.set_rules_hint(true);
    auto selection = list.get_selection();
    selection->set_mode(Gtk::SELECTION_MULTIPLE);
    Gtk::ScrolledWindow scroll;
    scroll.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
    scroll.set_size_request(420, 280);
    scroll.add(list);
    Gtk::Box body(Gtk::ORIENTATION_HORIZONTAL, 12);
    Gtk::Image preview;
    preview.set_size_request(224, 224);
    body.pack_start(scroll, Gtk::PACK_EXPAND_WIDGET);
    body.pack_start(preview, Gtk::PACK_SHRINK);
    content->pack_start(body, Gtk::PACK_EXPAND_WIDGET);

    auto* restore = dialog.add_button(M("FILEBROWSER_CULL_RESTORE"), Gtk::RESPONSE_APPLY);
    dialog.add_button(M("GENERAL_CLOSE"), Gtk::RESPONSE_CLOSE);
    dialog.set_default_response(Gtk::RESPONSE_CLOSE);
    auto populate = [&]() {
        rows->clear();
        for (unsigned i = 0; i < autoCullUndo_.size(); ++i) {
            const auto& item = autoCullUndo_[i];
            const auto& path = item.photo->getFileName();
            auto row = *rows->append();
            row[cols.index] = i;
            row[cols.name] = Glib::path_get_basename(path);
            row[cols.path] = path;
            row[cols.reason] = M(item.reason);
            row[cols.previous] = M(item.previousPick > 0 ? "FILEBROWSER_CULL_PICKED" : "FILEBROWSER_CULL_UNFLAGGED");
        }
        const bool any = !autoCullUndo_.empty();
        body.set_visible(any);
        restore->set_visible(any);
        restore->set_sensitive(false);
        if (any) {
            hint.set_text(Glib::ustring::compose(M("FILEBROWSER_CULL_HINT"), autoCullUndo_.size()));
        } else {
            hint.set_text(M(autoCullRejected_ ? "FILEBROWSER_CULL_RESTORED" : "FILEBROWSER_CULL_NONE"));
        }
    };
    // Disk misses are loaded on the IO lane. A new selection or closing
    // the dialog invalidates the previous request before it can touch GTK.
    std::shared_ptr<int> previewRequest;
    const auto showPreview = [&preview](const Glib::RefPtr<Gdk::Pixbuf>& pix) {
        const double factor = 224.0 / std::max(pix->get_width(), pix->get_height());
        preview.set(pix->scale_simple(std::max(1, int(pix->get_width()*factor)),
                                      std::max(1, int(pix->get_height()*factor)), Gdk::INTERP_BILINEAR));
    };
    sigc::connection changed = selection->signal_changed().connect([&]() {
        previewRequest.reset();
        const auto paths = selection->get_selected_rows();
        restore->set_sensitive(!paths.empty());
        preview.clear();
        if (paths.size() != 1) return;
        const auto row = rows->get_iter(paths.front());
        if (!row) return;
        const unsigned index = (*row)[cols.index];
        if (index >= autoCullUndo_.size()) return;
        auto photo = autoCullUndo_[index].photo;
        double scale = 1.0;
        if (auto pix = photo->tryGetCachedPixbuf(scale)) {
            showPreview(pix);
            return;
        }
        previewRequest = std::make_shared<int>(0);
        std::weak_ptr<int> pending = previewRequest;
        steep::runBackground([photo, pending, showPreview]() {
            if (pending.expired()) return;
            double scale = 1.0;
            auto pix = photo->tryLoadCachedPreviewPixbuf(224, scale);
            if (!pix || pending.expired()) return;
            Glib::signal_idle().connect_once([pending, showPreview, pix]() {
                if (!pending.expired()) showPreview(pix);
            });
        });
    });
    dialog.show_all();
    populate();
    while (dialog.run() == Gtk::RESPONSE_APPLY) {
        std::unordered_set<Thumbnail*> chosen;
        for (const auto& path : selection->get_selected_rows()) {
            const auto row = rows->get_iter(path);
            if (!row) continue;
            const unsigned index = (*row)[cols.index];
            if (index < autoCullUndo_.size()) chosen.insert(autoCullUndo_[index].photo.get());
        }
        restoreCullDecisions(&chosen);
        populate();
    }
    previewRequest.reset();
    changed.disconnect();
}

void FileBrowser::pickRequested (std::vector<FileBrowserEntry*> tbe, int pick)
{
    FlagBatch batch(bppcl, tbe);

    for (size_t i = 0; i < tbe.size(); i++) {
        // A pick flag changes no pixels: notifying unconditionally dropped
        // the rendered preview and forced a re-render, which is why the
        // thumbnail vanished for a moment on every flag/unflag.
        bool paramsMayHaveChanged = false;
        tbe[i]->thumbnail->createProcParamsForUpdate(false, false, true, false, &paramsMayHaveChanged);

        if (paramsMayHaveChanged) {
            tbe[i]->thumbnail->notifylisterners_procParamsChanged(FILEBROWSER);
        }

        tbe[i]->thumbnail->setPick (pick);
        batch.persist(tbe[i]->thumbnail);
        tbe[i]->startPickAnimation();
    }

    if (pick != -1 && !autoCullUndo_.empty()) discardChangedCullDecisions();
    refreshAfterFlagChange_(tbe);
    notifyFolderFlags(tbe);

    batch.finish();
}

void FileBrowser::requestPick(int pick)
{
    std::vector<FileBrowserEntry*> mselected;
    {
        MYREADERLOCK(l, entryRW);

        for (size_t i = 0; i < selected.size(); i++) {
            mselected.push_back (static_cast<FileBrowserEntry*>(selected[i]));
        }
    }

    pickRequested (mselected, pick);
}

void FileBrowser::requestDevelop()
{
    std::vector<FileBrowserEntry*> mselected;
    {
        MYREADERLOCK(l, entryRW);

        for (size_t i = 0; i < selected.size(); i++) {
            mselected.push_back (static_cast<FileBrowserEntry*>(selected[i]));
        }
    }

    if (tbl) {
        tbl->developRequested (mselected, false);
    }
}

void FileBrowser::buttonPressed (LWButton* button, int actionCode, void* actionData)
{

    if (actionCode >= 0 && actionCode <= 5) { // rank
        std::vector<FileBrowserEntry*> tbe;
        tbe.push_back (static_cast<FileBrowserEntry*>(actionData));
        rankingRequested (tbe, actionCode);
    } else if (actionCode == 6 && tbl) { // to processing queue
        std::vector<FileBrowserEntry*> tbe;
        tbe.push_back (static_cast<FileBrowserEntry*>(actionData));
        tbl->developRequested (tbe, false); // not a fast, but a FULL mode
    } else if (actionCode == 7) { // to trash / undelete
        std::vector<FileBrowserEntry*> tbe;
        FileBrowserEntry* entry = static_cast<FileBrowserEntry*>(actionData);
        tbe.push_back (entry);

        if (!entry->thumbnail->getTrashed()) {
            toTrashRequested (tbe);
        } else {
            fromTrashRequested (tbe);
        }
    } else if (actionCode == 8 && tbl) { // color label
        // show popup menu
        colorLabel_actionData = actionData;// this will be reused when pmenuColorLabels is clicked
        pmenuColorLabels->popup (3, this->eventTime);
    }
}

void FileBrowser::openNextImage()
{
    MYWRITERLOCK(l, entryRW);

    if (!fd.empty() && !selected.empty() && !App::get().options().tabbedUI && tbl) {
        const std::ptrdiff_t current = findEntryIndexLocked_(selected.front());

        if (current < 0) {
            return;
        }

        for (size_t k = static_cast<size_t>(current) + 1; k < fd.size(); k++) {
            if (!fd[k]->filtered/*checkFilter (fd[k])*/) {

                // clear current selection
                for (size_t j = 0; j < selected.size(); j++) {
                    selected[j]->selected = false;
                }

                selected.clear();

                // set new selection
                fd[k]->selected = true;
                selected.push_back(fd[k]);
                //queue_draw();

                // scroll to the selected position, centered horizontally in the container
                double x1, y1;
                getScrollPosition(x1, y1);

                double x2 = fd[k]->getStartX();
                double y2 = fd[k]->getStartY();

                auto* openEntry = static_cast<FileBrowserEntry*>(fd[k]);
                Thumbnail* thumb = openEntry->thumbnail;
                const Glib::ustring openFname = fd[k]->filename;
                int tw = fd[k]->getMinimalWidth(); // thumb width

                int ww = get_width(); // window width

                MYWRITERLOCK_RELEASE(l);

                // open the selected image
                openEntry->retryThumbnailNow();
                openEntry->cacheCurrentPreviewForQuickOpen();
                lastOpenRequestedFname_ = openFname;
                tbl->openRequested({thumb}, NAV_NEXT);

                // this will require a read access
                scheduleSelectionNotify();

                // scroll only when selected[0] is outside of the displayed bounds
                // or less than a thumbnail's width from either edge.
                if ((x2 > x1 + ww - 1.5 * tw) || (x2 - tw / 2 < x1)) {
                    setScrollPosition(x2 - (ww - tw) / 2, y2);
                }

                return;
            }
        }
    }
}

void FileBrowser::openPrevImage()
{
    MYWRITERLOCK(l, entryRW);

    if (!fd.empty() && !selected.empty() && !App::get().options().tabbedUI && tbl) {
        const std::ptrdiff_t current = findEntryIndexLocked_(selected.front());

        if (current <= 0) {
            return;
        }

        // find the first not-filtered-out (previous) image
        for (std::ptrdiff_t k = current - 1; k >= 0; k--) {
            if (!fd[k]->filtered/*checkFilter (fd[k])*/) {

                // clear current selection
                for (size_t j = 0; j < selected.size(); j++) {
                    selected[j]->selected = false;
                }

                selected.clear();

                // set new selection
                fd[k]->selected = true;
                selected.push_back(fd[k]);
                //queue_draw();

                // scroll to the selected position, centered horizontally in the container
                double x1, y1;
                getScrollPosition(x1, y1);

                double x2 = fd[k]->getStartX();
                double y2 = fd[k]->getStartY();

                auto* openEntry = static_cast<FileBrowserEntry*>(fd[k]);
                Thumbnail* thumb = openEntry->thumbnail;
                const Glib::ustring openFname = fd[k]->filename;
                int tw = fd[k]->getMinimalWidth(); // thumb width

                int ww = get_width(); // window width

                MYWRITERLOCK_RELEASE(l);

                // open the selected image
                openEntry->retryThumbnailNow();
                openEntry->cacheCurrentPreviewForQuickOpen();
                lastOpenRequestedFname_ = openFname;
                tbl->openRequested({thumb}, NAV_PREVIOUS);

                // this will require a read access
                scheduleSelectionNotify();

                // scroll only when selected[0] is outside of the displayed bounds
                // or less than a thumbnail's width from either edge.
                if ((x2 > x1 + ww - 1.5 * tw) || (x2 - tw / 2 < x1)) {
                    setScrollPosition(x2 - (ww - tw) / 2, y2);
                }

                return;
            }
        }
    }
}

void FileBrowser::selectImage(const Glib::ustring& fname, bool doScroll)
{
    flushPendingInsertsForSelection_();

    MYWRITERLOCK(l, entryRW);

    if (!fd.empty() && !App::get().options().tabbedUI) {
        ThumbBrowserEntryBase* entry = findEntryLocked_(fname);
        if (entry) {
            if (!entry->filtered) {
                const bool alreadyOnlySelected = selected.size() == 1 && selected.front() == entry && entry->selected;
                if (alreadyOnlySelected) {
                    const double x = entry->getStartX();
                    const double y = entry->getStartY();
                    const int tw = entry->getMinimalWidth();
                    const int th = entry->getMinimalHeight();
                    const int ww = get_width();
                    const int wh = get_height();

                    MYWRITERLOCK_RELEASE(l);

                    if (doScroll) {
                        // Center both axes: horizontal matters in the
                        // filmstrip, vertical in the browser grid.
                        setScrollPosition(x - (ww - tw) / 2, y - (wh - th) / 2);
                    }

                    return;
                }

                // matching file found for sync

                // clear current selection
                for (size_t j = 0; j < selected.size(); j++) {
                    selected[j]->selected = false;
                }

                selected.clear();

                // set new selection
                entry->selected = true;
                selected.push_back(entry);
                queue_draw();

                // scroll to the selected position, centered in the container
                double x = entry->getStartX();
                double y = entry->getStartY();

                int tw = entry->getMinimalWidth();  // thumb width
                int th = entry->getMinimalHeight(); // thumb height

                int ww = get_width();  // window width
                int wh = get_height(); // window height

                MYWRITERLOCK_RELEASE(l);

                // Programmatic sync does not need to block the open path on
                // secondary tool-panel selection updates.
                scheduleSelectionNotify();

                if (doScroll) {
                    // Center thumb on both axes (filmstrip scrolls
                    // horizontally, browser grid vertically)
                    setScrollPosition(x - (ww - tw) / 2, y - (wh - th) / 2);
                }

                return;
            }
        }
    }
}

Thumbnail* FileBrowser::getSelectedThumbnail()
{
    MYREADERLOCK(l, entryRW);
    if (lastClicked) {
        return lastClicked->thumbnail;
    }
    if (!selected.empty()) {
        return selected.front()->thumbnail;
    }
    return nullptr;
}

void FileBrowser::openNextPreviousEditorImage (const Glib::ustring& fname, eRTNav nextPrevious)
{
    flushPendingInsertsForSelection_();

    MYWRITERLOCK(l, entryRW);

    if (fd.empty() || App::get().options().tabbedUI || !tbl) {
        return;
    }

    const std::ptrdiff_t current = findEntryIndexLocked_(fname);
    if (current < 0) {
        return;
    }

    const std::ptrdiff_t step = nextPrevious == NAV_PREVIOUS ? -1 : 1;
    if (nextPrevious != NAV_NEXT && nextPrevious != NAV_PREVIOUS) {
        return;
    }

    for (std::ptrdiff_t k = current + step; k >= 0 && k < static_cast<std::ptrdiff_t>(fd.size()); k += step) {
        if (fd[k]->filtered) {
            continue;
        }

        for (size_t j = 0; j < selected.size(); j++) {
            selected[j]->selected = false;
        }

        selected.clear();

        fd[k]->selected = true;
        selected.push_back(fd[k]);

        double x1, y1;
        getScrollPosition(x1, y1);

        const double x2 = fd[k]->getStartX();
        const double y2 = fd[k]->getStartY();
        auto* openEntry = static_cast<FileBrowserEntry*>(fd[k]);
        Thumbnail* thumb = openEntry->thumbnail;
        const Glib::ustring openFname = fd[k]->filename;
        const int tw = fd[k]->getMinimalWidth();
        const int ww = get_width();

        MYWRITERLOCK_RELEASE(l);

        openEntry->retryThumbnailNow();
        openEntry->cacheCurrentPreviewForQuickOpen();
        lastOpenRequestedFname_ = openFname;
        tbl->openRequested({thumb}, nextPrevious);

        scheduleSelectionNotify();

        if ((x2 > x1 + ww - 1.5 * tw) || (x2 - tw / 2 < x1)) {
            setScrollPosition(x2 - (ww - tw) / 2, y2);
        }

        return;
    }
}

void FileBrowser::openEditorImage(const Glib::ustring& fname, eRTNav preloadDirectionHint)
{
    flushPendingInsertsForSelection_();

    MYWRITERLOCK(l, entryRW);

    if (fd.empty() || App::get().options().tabbedUI || !tbl) {
        return;
    }

    const std::ptrdiff_t target = findEntryIndexLocked_(fname);
    if (target < 0 || fd[target]->filtered) {
        return;
    }

    for (size_t j = 0; j < selected.size(); j++) {
        selected[j]->selected = false;
    }

    selected.clear();

    fd[target]->selected = true;
    selected.push_back(fd[target]);

    double x1, y1;
    getScrollPosition(x1, y1);

    const double x2 = fd[target]->getStartX();
    const double y2 = fd[target]->getStartY();
    auto* openEntry = static_cast<FileBrowserEntry*>(fd[target]);
    Thumbnail* thumb = openEntry->thumbnail;
    const Glib::ustring openFname = fd[target]->filename;
    const int tw = fd[target]->getMinimalWidth();
    const int ww = get_width();

    MYWRITERLOCK_RELEASE(l);

    openEntry->retryThumbnailNow();
    openEntry->cacheCurrentPreviewForQuickOpen();
    lastOpenRequestedFname_ = openFname;
    tbl->openRequested({thumb}, preloadDirectionHint);

    scheduleSelectionNotify();

    if ((x2 > x1 + ww - 1.5 * tw) || (x2 - tw / 2 < x1)) {
        setScrollPosition(x2 - (ww - tw) / 2, y2);
    }
}

std::vector<FileBrowser::AdjacentEntry> FileBrowser::getAdjacentEntries(const Glib::ustring& fname, int count)
{
    return getAdjacentEntriesAndRefresh(fname, count, 0, 0);
}

FileBrowserEntry* FileBrowser::findEntry(const Glib::ustring& fname)
{
    MYWRITERLOCK(l, entryRW);
    return static_cast<FileBrowserEntry*>(findEntryLocked_(fname));
}

void FileBrowser::cancelCachedQuickPreviewWarm()
{
    cancelCachedQuickPreviewWarmJobs();
}

std::vector<FileBrowser::AdjacentEntry> FileBrowser::getAdjacentEntriesAndRefresh(const Glib::ustring& fname, int preloadCount, int refreshCount, int quickPreviewWarmCount, eRTNav preferredDirection)
{
    std::vector<AdjacentEntry> result;
    result.reserve(static_cast<size_t>(std::max(preloadCount, 0)) * 2);
    std::vector<FileBrowserEntry*> refreshEntries;
    refreshEntries.reserve(static_cast<size_t>(std::max(refreshCount, 0)) * 2);
    std::vector<FileBrowserEntry*> quickPreviewWarmEntries;
    quickPreviewWarmEntries.reserve(static_cast<size_t>(std::max(quickPreviewWarmCount, 0)) * 2);

    {
        // Use the writer-side lookup so a cache miss can populate entryIndex_.
        // The adjacent walk itself is tiny (N +/- kRadius), and avoiding repeated
        // fallback scans matters more for large folders during rapid navigation.
        MYWRITERLOCK(l, entryRW);

        const std::ptrdiff_t idx = findEntryIndexLocked_(fname);

        if (idx < 0) return result;

        const int maxCount = std::max({preloadCount, refreshCount, quickPreviewWarmCount});
        auto collectSide = [&](std::ptrdiff_t start, std::ptrdiff_t step) {
            std::vector<FileBrowserEntry*> sideEntries;
            sideEntries.reserve(static_cast<size_t>(std::max(maxCount, 0)));

            for (std::ptrdiff_t k = start; k >= 0 && k < static_cast<std::ptrdiff_t>(fd.size()) && static_cast<int>(sideEntries.size()) < maxCount; k += step) {
                if (fd[k]->filtered) {
                    continue;
                }

                sideEntries.push_back(static_cast<FileBrowserEntry*>(fd[k]));
            }

            return sideEntries;
        };

        const bool directionalQuickPreviewWarm =
            preferredDirection == NAV_NEXT || preferredDirection == NAV_PREVIOUS;

        auto appendEntry = [&](FileBrowserEntry* entry, size_t sideIndex, bool preferredSide) {
            if (!entry) {
                return;
            }

            if (static_cast<int>(sideIndex) < refreshCount) {
                refreshEntries.push_back(entry);
            }
            if (static_cast<int>(sideIndex) < quickPreviewWarmCount
                && (!directionalQuickPreviewWarm || preferredSide)) {
                quickPreviewWarmEntries.push_back(entry);
            }
            if (static_cast<int>(sideIndex) < preloadCount) {
                const bool isRaw = entry->thumbnail->getType() == FT_Raw;
                const CacheImageData* const cfs = entry->thumbnail->getCacheImageData();
                const int fullW = cfs ? cfs->width : 0;
                const int fullH = cfs ? cfs->height : 0;
                const auto sensorType = cfs ? static_cast<rtengine::eSensorType>(cfs->sensortype) : rtengine::ST_NONE;
                auto sampleFormat = cfs ? cfs->sampleFormat : rtengine::IIOSF_UNKNOWN;
                if (!isRaw
                    && sampleFormat == rtengine::IIOSF_UNKNOWN
                    && isLikely8BitJpegExtension(getLowercaseExtension(entry->filename))) {
                    sampleFormat = rtengine::IIOSF_UNSIGNED_CHAR;
                }
                const unsigned int frameCount = cfs ? std::max(1u, static_cast<unsigned int>(cfs->frameCount)) : 1u;
                const size_t estimatedBytes = estimateInitialImageBytes(fullW, fullH, isRaw, sensorType, sampleFormat, frameCount);

                result.push_back({
                    entry->filename,
                    std::string(entry->filename),
                    estimatedBytes,
                    sensorType,
                    sampleFormat,
                    frameCount,
                    isRaw,
                    preferredSide
                });
            }
        };

        const auto forwardEntries = collectSide(idx + 1, 1);
        const auto backwardEntries = collectSide(idx - 1, -1);
        const auto* preferredEntries = &forwardEntries;
        const auto* oppositeEntries = &backwardEntries;
        if (preferredDirection == NAV_PREVIOUS) {
            preferredEntries = &backwardEntries;
            oppositeEntries = &forwardEntries;
        }

        size_t preferredStart = 0;
        size_t oppositeStart = 0;

        if (preferredDirection == NAV_NEXT || preferredDirection == NAV_PREVIOUS) {
            const size_t preferredLeadCountForDirectionalNav = static_cast<size_t>(std::max(preloadCount, 0));
            const size_t preferredLeadCount = std::min(preferredLeadCountForDirectionalNav, preferredEntries->size());
            for (; preferredStart < preferredLeadCount; ++preferredStart) {
                appendEntry((*preferredEntries)[preferredStart], preferredStart, true);
            }
        }

        const size_t interleaveCount = std::max(
            preferredEntries->size() > preferredStart ? preferredEntries->size() - preferredStart : 0,
            oppositeEntries->size() > oppositeStart ? oppositeEntries->size() - oppositeStart : 0);
        for (size_t i = 0; i < interleaveCount; ++i) {
            const size_t preferredIndex = preferredStart + i;
            if (preferredIndex < preferredEntries->size()) {
                appendEntry((*preferredEntries)[preferredIndex], preferredIndex, true);
            }

            const size_t oppositeIndex = oppositeStart + i;
            if (oppositeIndex < oppositeEntries->size()) {
                appendEntry((*oppositeEntries)[oppositeIndex], oppositeIndex, false);
            }
        }
    }

    std::vector<QuickPreviewCacheWarmItem> cacheWarmItems;
    cacheWarmItems.reserve(quickPreviewWarmEntries.size());
    size_t quickWarmAlreadyCached = 0;
    size_t quickWarmFromMemory = 0;
    size_t quickWarmBusy = 0;

    for (auto* entry : quickPreviewWarmEntries) {
        if (!entry || !entry->thumbnail) {
            continue;
        }

        double cachedScale = 1.0;
        bool cachedBusy = false;
        if (entry->thumbnail->tryGetCachedPixbuf(cachedScale, &cachedBusy)) {
            ++quickWarmAlreadyCached;
            continue;
        }
        if (cachedBusy) {
            ++quickWarmBusy;
            continue;
        }

        if (entry->cacheCurrentPreviewForQuickOpen()) {
            ++quickWarmFromMemory;
            continue;
        }

        entry->thumbnail->increaseRef();
        cacheWarmItems.push_back({entry->thumbnail});
    }

    if (quickPreviewWarmCount > 0) {
        fileBrowserPerfLog(
            "[quickWarm] scheduled ready=%zu memory=%zu disk=%zu busy=%zu radius=%d anchor=%s\n",
            quickWarmAlreadyCached,
            quickWarmFromMemory,
            cacheWarmItems.size(),
            quickWarmBusy,
            quickPreviewWarmCount,
            fname.c_str());
    }
    scheduleCachedQuickPreviewWarm(
        std::move(cacheWarmItems),
        App::get().options().maxThumbnailHeight);

    std::vector<ThumbImageUpdater::Request> refreshRequests;
    refreshRequests.reserve(refreshEntries.size());
    const bool cacheAdjacentPixbufs = preloadCount > 0;
    for (auto* entry : refreshEntries) {
        entry->appendQuickThumbnailJob(refreshRequests, cacheAdjacentPixbufs);
    }
    thumbImageUpdater->addBatch(refreshRequests);

    return result;
}

void FileBrowser::refreshAdjacentThumbnails(const Glib::ustring& fname, int count)
{
    getAdjacentEntriesAndRefresh(fname, 0, count, 0);
}

void FileBrowser::visibleRangeChanged ()
{
    // Only worth doing while entries are still being produced. The loader
    // otherwise works through the folder alphabetically around a hint that was
    // set once when the directory was opened, so scrolling during a cold load
    // used to leave the viewport waiting behind unrelated files.
    if (!previewLoader->hasPendingWork()) {
        if (!lastViewportHint_.empty()) {
            lastViewportHint_.clear();
        }
        return;
    }

    Glib::ustring firstVisible;
    std::string firstVisibleKey;
    {
        MYREADERLOCK(l, entryRW);

        if (!visibleEntries_.empty()) {
            firstVisible = visibleEntries_.front()->filename;
            firstVisibleKey = browserPathKeyForEntry(visibleEntries_.front());
        }
    }

    if (firstVisible.empty() || firstVisible == lastViewportHint_) {
        return;
    }

    lastViewportHint_ = firstVisible;
    // The loader orders its jobs by the folded catalog key; a raw path sorts
    // before all of them on Windows ("C:\" < "c:/"), which pinned the hint to
    // the start of the folder and left the loader working alphabetically.
    previewLoader->setPriorityHint(firstVisible, std::move(firstVisibleKey));
}

void FileBrowser::thumbRearrangementNeeded ()
{
    // The entry already adopted the delivered pixel geometry. Reflow without
    // regenerating every thumbnail or restoring stale metadata.
    //
    // This fires for practically every RAW thumbnail during a cold folder load
    // (the cache records sensor dimensions while the rendered thumb comes from
    // the embedded JPEG, so the delivered aspect almost always differs from the
    // predicted one). Registering an idle per delivery made that O(N) reflow
    // run N times; coalesce the burst into a single pass instead.
    scheduleRelayout();
}

void FileBrowser::selectionChanged ()
{

    notifySelectionListener ();
}

void FileBrowser::notifySelectionListener ()
{
    if (!tbl) {
        return;
    }

    std::vector<Thumbnail*> thm;
    FileBrowserEntry* recoveryEntry = nullptr;

    {
        MYREADERLOCK(l, entryRW);

        thm.reserve(selected.size());

        for (size_t i = 0; i < selected.size(); i++) {
            thm.push_back ((static_cast<FileBrowserEntry*>(selected[i]))->thumbnail);
        }

        if (lastClicked) {
            recoveryEntry = static_cast<FileBrowserEntry*>(lastClicked);
        } else if (selected.size() == 1) {
            recoveryEntry = static_cast<FileBrowserEntry*>(selected.front());
        }
    }

    if (recoveryEntry) {
        recoveryEntry->retryThumbnailNow();
    }

    tbl->selectionChanged (thm);
}

void FileBrowser::scheduleSelectionNotify()
{
    if (selectionNotifyIdlePending_) {
        return;
    }

    selectionNotifyIdlePending_ = true;
    idle_register.add(
        [this]() -> bool {
            selectionNotifyIdlePending_ = false;
            notifySelectionListener();
            return false;
        },
        G_PRIORITY_DEFAULT_IDLE);
}

void FileBrowser::redrawNeeded (LWButton* button)
{
    GThreadLock lock;
    queue_draw ();
}
FileBrowser::type_trash_changed FileBrowser::trash_changed ()
{
    return m_trash_changed;
}

FileBrowser::type_save_image_requested& FileBrowser::save_image_requested ()
{
    return m_save_image_requested;
}

FileBrowser::type_external_editor_requested& FileBrowser::external_editor_requested ()
{
    return m_external_editor_requested;
}


// ExportPanel interface
void FileBrowser::exportRequested ()
{
    FileBrowser::menuItemActivated(developfast);
}

void FileBrowser::setExportPanel (ExportPanel* expanel)
{

    exportPanel = expanel;
    exportPanel->set_sensitive (false);
    exportPanel->setExportPanelListener (this);
}

void FileBrowser::storeCurrentValue()
{
}

void FileBrowser::updateProfileList()
{
    // submenu applmenu
    int p = 0;

    const std::vector<const ProfileStoreEntry*> *profEntries = ProfileStore::getInstance()->getFileList();  // lock and get a pointer to the profiles' list

    std::map<unsigned short /* folderId */, Gtk::Menu*> subMenuList;  // store the Gtk::Menu that Gtk::MenuItem will have to be attached to

    subMenuList[0] = Gtk::manage (new Gtk::Menu ()); // adding the root submenu

    const auto& options = App::get().options();

    // iterate the profile store's profile list
    for (size_t i = 0; i < profEntries->size(); i++) {
        // create a new label for the current entry (be it a folder or file)
        ProfileStoreLabel *currLabel = Gtk::manage(new ProfileStoreLabel( profEntries->at(i) ));

        // create the MenuItem object
        Gtk::MenuItem* mi = Gtk::manage (new Gtk::MenuItem (*currLabel));

        // create a new Menu object if the entry is a folder and not the root one
        if (currLabel->entry->type == PSET_FOLDER) {
            // creating the new sub-menu
            Gtk::Menu* subMenu = Gtk::manage (new Gtk::Menu ());

            // add it to the menu list
            subMenuList[currLabel->entry->folderId] = subMenu;

            // add it to the parent MenuItem
            mi->set_submenu(*subMenu);
        }

        // Hombre: ... does parentMenuId sounds like a hack?         ... Yes.
        int parentMenuId = !options.useBundledProfiles && currLabel->entry->parentFolderId == 1 ? 0 : currLabel->entry->parentFolderId;
        subMenuList[parentMenuId]->attach (*mi, 0, 1, p, p + 1);
        p++;

        if (currLabel->entry->type == PSET_FILE) {
            mi->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::applyMenuItemActivated), currLabel));
        }

        mi->show ();
    }

    if (subMenuList.size() && applyprof)
        // TODO: Check that the previous one has been deleted, including all childrens
    {
        applyprof->set_submenu (*(subMenuList.at(0)));
    }

    subMenuList.clear();
    subMenuList[0] = Gtk::manage (new Gtk::Menu ()); // adding the root submenu
    // keep profEntries list

    // submenu applpartmenu
    p = 0;

    for (size_t i = 0; i < profEntries->size(); i++) {
        ProfileStoreLabel *currLabel = Gtk::manage(new ProfileStoreLabel( profEntries->at(i) ));

        Gtk::MenuItem* mi = Gtk::manage (new Gtk::MenuItem (*currLabel));

        if (currLabel->entry->type == PSET_FOLDER) {
            // creating the new sub-menu
            Gtk::Menu* subMenu = Gtk::manage (new Gtk::Menu ());

            // add it to the menu list
            subMenuList[currLabel->entry->folderId] = subMenu;

            // add it to the parent MenuItem
            mi->set_submenu(*subMenu);
        }

        // Hombre: ... does parentMenuId sounds like a hack?         ... yes.
        int parentMenuId = !options.useBundledProfiles && currLabel->entry->parentFolderId == 1 ? 0 : currLabel->entry->parentFolderId;
        subMenuList[parentMenuId]->attach (*mi, 0, 1, p, p + 1);
        p++;

        if (currLabel->entry->type == PSET_FILE) {
            mi->signal_activate().connect (sigc::bind(sigc::mem_fun(*this, &FileBrowser::applyPartialMenuItemActivated), currLabel));
        }

        mi->show ();
    }

    if (subMenuList.size() && applypartprof)
        // TODO: Check that the previous one has been deleted, including all childrens
    {
        applypartprof->set_submenu (*(subMenuList.at(0)));
    }

    ProfileStore::getInstance()->releaseFileList();
    subMenuList.clear();
}

void FileBrowser::restoreValue()
{
}

void FileBrowser::openRequested( std::vector<FileBrowserEntry*> mselected)
{
    std::vector<Thumbnail*> entries;
    // in Single Editor Mode open only last selected image
    const bool tabbedUI = App::get().options().tabbedUI;
    size_t openStart = tabbedUI ? 0 : ( mselected.size() > 0 ? mselected.size() - 1 : 0);
    const bool warmQuickPreview = !tabbedUI || mselected.size() == 1;
    Glib::ustring openFname;

    for (size_t i = openStart; i < mselected.size(); i++) {
        mselected[i]->retryThumbnailNow();
        if (warmQuickPreview) {
            mselected[i]->cacheCurrentPreviewForQuickOpen();
        }
        entries.push_back (mselected[i]->thumbnail);
        openFname = mselected[i]->filename;
    }

    eRTNav preloadDirectionHint = NAV_NONE;

    if (entries.size() == 1 && !openFname.empty()) {
        // Direction is only a preload hint. Never block the GTK thread behind
        // thumbnail/list refresh work just to compute it; opening the selected
        // image is more important than a directional cache preference.
        MyTryReaderLock lock(entryRW);
        if (lock.owns_lock()) {
            const std::ptrdiff_t current = findEntryIndexLocked_(openFname);
            const std::ptrdiff_t previous = lastOpenRequestedFname_.empty()
                ? -1
                : findEntryIndexLocked_(lastOpenRequestedFname_);

            if (current >= 0 && previous >= 0) {
                if (current > previous) {
                    preloadDirectionHint = NAV_NEXT;
                } else if (current < previous) {
                    preloadDirectionHint = NAV_PREVIOUS;
                }
            }
        }

        lastOpenRequestedFname_ = openFname;
    } else if (!openFname.empty()) {
        lastOpenRequestedFname_ = openFname;
    }

    tbl->openRequested (entries, preloadDirectionHint);
}

void FileBrowser::openSourceFolder()
{
    Glib::ustring sourcePath;

    {
        MYREADERLOCK(l, entryRW);

        if (!selected.empty()) {
            sourcePath = static_cast<FileBrowserEntry*>(selected.front())->filename;
        }
    }

    if (sourcePath.empty()) {
        return;
    }

    bool launchScheduled = false;

#ifdef _WIN32
    // Windows has no GIO handler registered for a file:// folder URI, so
    // launch_default_for_uri quietly does nothing. Ask the shell directly,
    // and use /select so the folder opens with this photo highlighted.
    {
        std::string windowsPath = sourcePath.raw();

        for (auto& character : windowsPath) {
            if (character == '/') {
                character = '\\';
            }
        }

        const std::string argument = "/select,\"" + windowsPath + "\"";

        if (wchar_t* wideArgument = reinterpret_cast<wchar_t*>(
                g_utf8_to_utf16(argument.c_str(), -1, nullptr, nullptr, nullptr))) {
            const HINSTANCE result = ShellExecuteW(
                nullptr, L"open", L"explorer.exe", wideArgument, nullptr, SW_SHOWNORMAL);
            launchScheduled = reinterpret_cast<INT_PTR>(result) > 32;
            g_free(wideArgument);
        }
    }

    if (launchScheduled) {
        return;
    }
#endif

    try {
        const auto sourceFile = Gio::File::create_for_path(sourcePath);
        const auto sourceFolder = sourceFile ? sourceFile->get_parent() : Glib::RefPtr<Gio::File>();

        if (sourceFolder) {
            // Shell activation may wait on Explorer, D-Bus, or MIME handler
            // discovery. Never hold GTK's main loop while the OS responds.
            Gio::AppInfo::launch_default_for_uri_async(sourceFolder->get_uri());
            launchScheduled = true;
        }
    } catch (const Glib::Error& error) {
        if (App::get().options().rtSettings.verbose) {
            std::fprintf(stderr, "Could not open source folder for %s: %s\n",
                         sourcePath.c_str(), error.what().c_str());
        }
    }

    if (!launchScheduled) {
        Gtk::MessageDialog dialog(
            getToplevelWindow(this),
            M("FILEBROWSER_OPENSOURCEFOLDERERROR"),
            false,
            Gtk::MESSAGE_ERROR,
            Gtk::BUTTONS_OK,
            true);
        dialog.run();
    }
}

void FileBrowser::inspectRequested(std::vector<FileBrowserEntry*> mselected)
{
    getInspector()->showWindow(true);
}
