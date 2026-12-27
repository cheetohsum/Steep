/*
 *  This file is part of RawTherapee.
 *
 *  Copyright (c) 2004-2010 Gabor Horvath <hgabor@rawtherapee.com>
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
#include <glibmm/ustring.h>
#include <glib/gstdio.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include "rtengine/imagedata.h"
#include "rtengine/rt_math.h"
#include "rtengine/procparams.h"
#include "rtengine/processingjob.h"

#include <iomanip>
#include <sstream>
#include <string>

#include "cachemanager.h"
#include "thumbnail.h"
#include "batchqueue.h"
#include "batchselection.h"
#include "batchqueueentry.h"
#include "bqentryupdater.h"
#include "multilangmgr.h"
#include "filecatalog.h"
#include "batchqueuebuttonset.h"
#include "guiutils.h"
#include "pathutils.h"
#include "rtimage.h"
#include "watermarkrenderer.h"
#include "backgroundtasks.h"
#include "exportfile.h"

using namespace std;
using namespace rtengine;

#ifdef _WIN32
#define PATH_SEPARATOR '\\';
#else
#define PATH_SEPARATOR '/';
#endif

namespace   // local helper functions
{
    // Look for N or -N in templateText at position ix, meaning "index from end" and "index from start".
    // For N, return Nth index from the end, and for -N return the Nth index from the start.
    // N is a digit 1 through 9. The returned value is not range-checked, so it may be >=numPathElements.
    // or negative. The caller performs any required range-checking.
    int decodePathIndex(unsigned int& ix, const Glib::ustring& templateText, size_t numPathElements)
    {
        int pathIndex = static_cast<int>(numPathElements);    // a value that means input was invalid
        bool fromStart = false;
        if (ix < templateText.size()) {
            if (templateText[ix] == '-') {
                fromStart = true;   // minus sign means N is from the start rather than the end of the path
                ix++;
            }
        }
        if (ix < templateText.size()) {
            pathIndex = templateText[ix] - '1';
            if (!fromStart) {
                pathIndex = numPathElements - pathIndex - 1;
            }
        }
        return pathIndex;
    }

    // Extract the initial characters from a canonical absolute path, and append
    // those to a path string. Initial characters are '/' for Unix/Linux paths and
    // '\\' or '//' for UNC paths. A single backslash is also accepted, for driveless
    // Windows paths.
    void appendAbsolutePathPrefix(Glib::ustring& path, const Glib::ustring& absolutePath)
    {
        if (absolutePath[0] == '/') {
            if (absolutePath.size() > 1 && absolutePath[1] == '/') {
                path += "//"; // Start of a Samba UNC path
            } else {
                path += '/';    // Start of a Unix/Linux path
            }
        } else if (absolutePath[0] == '\\') {
            if (absolutePath.size() > 1 && absolutePath[1] == '\\') {
                path += "\\\\"; // Start of a UNC path
            } else {
                path += '\\';   // Start of a Windows path that does not include a drive letter
            }
        }
    }

    // Look in templateText at index ix for quoted string containing a time format string, and
    // use that string to format dateTime. Append the formatted time to path.
    void appendFormattedTime(Glib::ustring& path, unsigned int& ix, const Glib::ustring& templateText, const Glib::DateTime& dateTime)
    {
        constexpr gunichar quoteMark('"');
        if ((ix + 1) < templateText.size() && templateText[ix] == quoteMark) {
            const auto endPos = templateText.find_first_of(quoteMark, ++ix);
            if (endPos != Glib::ustring::npos) {
                Glib::ustring formatString(templateText, ix, endPos-ix);
                path += dateTime.format(formatString);
                ix = endPos;
            }
        }
    }
}

BatchQueue::BatchQueue (FileCatalog* aFileCatalog) : processing(nullptr), fileCatalog(aFileCatalog), sequence(0), listener(nullptr)
{

    location = THLOC_BATCHQUEUE;
    previewUpdater_ = std::make_unique<BatchQueueEntryUpdater>([this]() {
        // One idle wakes the next paint for a burst of completed previews.
        // The worker never captures entry pointers or accesses widgets.
        idle_register.add([this]() {
            internal.queue_draw();
            return false;
        });
    });

    int p = 0;

    pmenu.attach (*Gtk::manage(open = new Gtk::MenuItem (M("FILEBROWSER_POPUPOPENINEDITOR"))), 0, 1, p, p + 1);
    p++;
    pmenu.attach (*Gtk::manage(selall = new Gtk::MenuItem (M("FILEBROWSER_POPUPSELECTALL"))), 0, 1, p, p + 1);
    p++;
    pmenu.attach (*Gtk::manage(new Gtk::SeparatorMenuItem ()), 0, 1, p, p + 1);
    p++;

    pmenu.attach (*Gtk::manage(head = new MyImageMenuItem (M("FILEBROWSER_POPUPMOVEHEAD"), "goto-start-small")), 0, 1, p, p + 1);
    p++;

    pmenu.attach (*Gtk::manage(tail = new MyImageMenuItem (M("FILEBROWSER_POPUPMOVEEND"), "goto-end-small")), 0, 1, p, p + 1);
    p++;

    pmenu.attach (*Gtk::manage(new Gtk::SeparatorMenuItem ()), 0, 1, p, p + 1);
    p++;

    pmenu.attach (*Gtk::manage(cancel = new MyImageMenuItem (M("FILEBROWSER_POPUPCANCELJOB"), "cancel-small")), 0, 1, p, p + 1);

    pmenu.show_all ();

    // Accelerators
    pmaccelgroup = Gtk::AccelGroup::create ();
    pmenu.set_accel_group (pmaccelgroup);
    open->add_accelerator ("activate", pmaccelgroup, GDK_KEY_e, Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
    selall->add_accelerator ("activate", pmaccelgroup, GDK_KEY_a, Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
    head->add_accelerator ("activate", pmaccelgroup, GDK_KEY_Home, (Gdk::ModifierType)0, Gtk::ACCEL_VISIBLE);
    tail->add_accelerator ("activate", pmaccelgroup, GDK_KEY_End, (Gdk::ModifierType)0, Gtk::ACCEL_VISIBLE);
    cancel->add_accelerator ("activate", pmaccelgroup, GDK_KEY_Delete, (Gdk::ModifierType)0, Gtk::ACCEL_VISIBLE);

    open->signal_activate().connect(sigc::mem_fun(*this, &BatchQueue::openLastSelectedItemInEditor));
    cancel->signal_activate().connect (std::bind (&BatchQueue::cancelItems, this, std::ref (selected)));
    head->signal_activate().connect (std::bind (&BatchQueue::headItems, this, std::ref (selected)));
    tail->signal_activate().connect (std::bind (&BatchQueue::tailItems, this, std::ref (selected)));
    selall->signal_activate().connect (sigc::mem_fun(*this, &BatchQueue::selectAll));

    setArrangement (ThumbBrowserBase::TB_Vertical);

    // Hide horizontal scrollbar permanently; vertical auto-shows when needed
    hscroll.set_no_show_all(true);
    hscroll.hide();
    vscroll.set_no_show_all(true);
    vscroll.hide();
}

void BatchQueue::updateViewportPreviews_(std::size_t first, std::size_t last)
{
    previewUpdater_->updateViewport(visibleEntries_, drawableEntries_, first, last, lastDeviceScale);
}

BatchQueue::~BatchQueue ()
{
    previewUpdater_.reset(); // no more worker posts before destroying idle_register
    // Drain unpublished entries to disk without touching the panel or
    // scheduling previews while GTK is being torn down.
    finishPreparation_(true);
    if (pendingWrite_.valid()) {
        pendingWrite_.wait();   // an export still being written
    }

    std::vector<BatchQueueEntry*> removable_bqes;

    mutex_removable_batch_queue_entries.lock();
    removable_batch_queue_entries.swap(removable_bqes);
    mutex_removable_batch_queue_entries.unlock();

    for (const auto entry : removable_bqes) {
        ::g_remove(entry->savedParamsFile.c_str());
        delete entry;
    }

    idle_register.destroy();
    clearVisibleEntries_();

    MYWRITERLOCK(l, entryRW);

    // The listener merges parameters with old values, so delete afterwards
    for (size_t i = 0; i < fd.size(); i++) {
        delete fd.at(i);
    }

    fd.clear ();
}

void BatchQueue::resizeLoadedQueue()
{
    MYWRITERLOCK(l, entryRW);

    const auto height = getThumbnailHeight ();

    for (const auto entry : fd)
        entry->resize(height);
}

// Reduce the max size of a thumb, since thumb is processed synchronously on adding to queue
// leading to very long waiting when adding more images
int BatchQueue::calcMaxThumbnailHeight()
{
    return std::min(App::get().options().maxThumbnailHeight, 200);
}

// Function for virtual override in thumbbrowser base
int BatchQueue::getMaxThumbnailHeight() const
{
    return calcMaxThumbnailHeight();
}

void BatchQueue::saveThumbnailHeight (int height)
{
    App::get().mut_options().thumbSizeQueue = height;
}

int BatchQueue::getThumbnailHeight ()
{
    // The user could have manually forced the option to a too big value
    return std::max(std::min(App::get().options().thumbSizeQueue, 200), 10);
}

void BatchQueue::rightClicked ()
{
    pmenu.popup (3, this->eventTime);
}

void BatchQueue::doubleClicked(ThumbBrowserEntryBase* entry)
{
    openItemInEditor(entry);
}

bool BatchQueue::keyPressed (GdkEventKey* event)
{
    bool ctrl  = event->state & GDK_CONTROL_MASK;

    if ((event->keyval == GDK_KEY_A || event->keyval == GDK_KEY_a) && ctrl) {
        selectAll ();
        return true;
    } else if ((event->keyval == GDK_KEY_E || event->keyval == GDK_KEY_e) && ctrl) {
        openLastSelectedItemInEditor();
        return true;
    } else if (event->keyval == GDK_KEY_Home) {
        headItems (selected);
        return true;
    } else if (event->keyval == GDK_KEY_End) {
        tailItems (selected);
        return true;
    } else if (event->keyval == GDK_KEY_Delete) {
        cancelItems (selected);
        return true;
    }

    return false;
}

void BatchQueue::prepareProfiles_(const std::vector<BatchQueueEntry*>& entries)
{
    Glib::ustring dir;
    for (auto* entry : entries) {
        if (!entry->savedParamsFile.empty()) {
            continue;
        }
        if (dir.empty()) {
            dir = Glib::build_filename(App::get().options().rtdir, "batch");
            g_mkdir_with_parents(dir.c_str(), 0755);
        }
        // Entries with identical basenames can be queued in one millisecond.
        auto uuid = g_uuid_string_random();
        const auto path = Glib::build_filename(dir, Glib::ustring(uuid) + App::PARAM_FILE_EXTENSION);
        g_free(uuid);
        if (!entry->params->save(path)) {
            entry->savedParamsFile = path;
        }
    }
}

void BatchQueue::addEntries(const std::vector<BatchQueueEntry*>& entries, bool head, std::function<void()> ready)
{
    // A second submission must not overtake an earlier one.
    finishPreparation_(false);
    if (entries.size() > 1 && !hasJobs()) {
        // An empty queue cannot start or be reordered during preparation.
        // Keep an active queue's existing hand-off semantics, including the
        // decision to continue after the current job finishes.
        staged_ = entries;
        stagedHead_ = head;
        stagedReady_ = std::move(ready);
        preparing_ = steep::runBackgroundJoinable([entries]() {
            prepareProfiles_(entries);
        }, steep::Lane::IO);
        preparationTimer_ = Glib::signal_timeout().connect([this]() {
            if (preparing_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                return true;
            }
            finishPreparation_(false);
            return false;
        }, 16);
        return;
    }

    publishEntries_(entries, head, false);
    ready();
}

void BatchQueue::finishPreparation_(bool closing)
{
    if (!preparing_.valid()) {
        return;
    }
    preparationTimer_.disconnect();
    // Publication retries every missing file. A failed worker must not throw
    // through a GTK timeout or the queue destructor.
    auto preparation = std::move(preparing_);
    preparation.wait();
    auto ready = std::move(stagedReady_);
    std::vector<BatchQueueEntry*> entries;
    entries.swap(staged_);
    publishEntries_(entries, stagedHead_, closing);
    if (!closing) {
        ready();
    }
}

void BatchQueue::publishEntries_(const std::vector<BatchQueueEntry*>& entries, bool head, bool closing)
{
    {
        MYWRITERLOCK(l, entryRW);
        // Already staged profiles are skipped. When extending an active
        // queue, retain the lock through preparation and insertion so the
        // last running job cannot decide to stop between those steps.
        prepareProfiles_(entries);
        if (!closing) {
            const int height = getThumbnailHeight();
            for (auto* entry : entries) {
                entry->setParent(this);
                auto* buttons = new BatchQueueButtonSet(entry);
                buttons->setButtonListener(this);
                entry->addButtonSet(buttons);
                entry->resize(height);
                entry->selected = false;
                if (entry->thumbnail) {
                    entry->thumbnail->imageEnqueued();
                }
            }
        }
        if (head) {
            auto pos = std::find_if(fd.begin(), fd.end(),
                [](const ThumbBrowserEntryBase* entry) { return !entry->processing; });
            // Match the order of repeated inserts at the first free slot.
            fd.insert(pos, entries.rbegin(), entries.rend());
        } else {
            fd.insert(fd.end(), entries.begin(), entries.end());
        }
    }
    saveBatchQueue();
    if (!closing) {
        redraw();
        notifyListener();
    }
}

bool BatchQueue::saveBatchQueue ()
{
    const auto fileName = Glib::build_filename (App::get().options().rtdir, "batch", "queue.csv");

    // Serialize queue updates, including the hand-off from the IO lane.
    MYWRITERLOCK(l, entryRW);
    std::ostringstream file;
    if (!fd.empty()) {
        // The column's header is mandatory (the first line will be skipped when loaded)
        file << "input image full path|param file full path|output image full path|file format|jpeg quality|jpeg subsampling|"
             << "png bit depth|tiff bit depth|tiff is float|uncompressed tiff|save output params|force format options|fast export|big tiff|overwrite|<end of line>"
             << std::endl;

        // method is already running with entryLock, so no need to lock again
        for (const auto fdEntry : fd) {

            const auto entry = static_cast<BatchQueueEntry*> (fdEntry);
            const auto& saveFormat = entry->saveFormat;

            // Warning: for code's simplicity in loadBatchQueue, each field must end by the '|' character, safer than ';' or ',' since it can't be used in paths
#ifdef _WIN32
            // on windows it crashes if we don't use c_str() and filename etc. contain special (e.g. chinese) characters, see issue 3387
            file << entry->filename.c_str() << '|' << entry->savedParamsFile.c_str() << '|' << entry->outFileName.c_str() << '|' << saveFormat.format << '|'
#else
            file << entry->filename << '|' << entry->savedParamsFile << '|' << entry->outFileName << '|' << saveFormat.format << '|'
#endif
                 << saveFormat.jpegQuality << '|' << saveFormat.jpegSubSamp << '|'
                 << saveFormat.pngBits << '|'
                 << saveFormat.tiffBits << '|'  << (saveFormat.tiffFloat ? 1 : 0) << '|'  << saveFormat.tiffUncompressed << '|'
                 << saveFormat.saveParams << '|' << entry->forceFormatOpts << '|'
                 << entry->fast_pipeline << '|'
                 << saveFormat.bigTiff << '|'
                 << entry->overwriteFile << '|'
                 << std::endl;
        }
    }

    const auto contents = file.str();
    return recovery_.checkpoint(g_file_set_contents(fileName.c_str(), contents.data(), contents.size(), nullptr));
}

bool BatchQueue::loadBatchQueue ()
{
    const auto& options = App::get().options();
    const auto fileName = Glib::build_filename (options.rtdir, "batch", "queue.csv");

    gchar* contents = nullptr;
    if (g_file_get_contents(fileName.c_str(), &contents, nullptr, nullptr)) {
        std::istringstream file(contents);
        g_free(contents);
        // Yes, it's better to get the lock for the whole file reading,
        // to update the list in one shot without any other concurrent access!
        MYWRITERLOCK(l, entryRW);

        std::string row, column;
        std::vector<std::string> values;

        // skipping the first row
        std::getline (file, row);

        while (std::getline (file, row)) {

            std::istringstream line (row);

            values.clear ();

            while (std::getline(line, column, '|')) {
                values.push_back (column);
            }

            auto value = values.begin ();

            const auto nextStringOr = [&] (const Glib::ustring& defaultValue) -> Glib::ustring
            {
                return value != values.end () ? Glib::ustring(*value++) : defaultValue;
            };
            const auto nextIntOr = [&] (int defaultValue) -> int
            {
                try {
                    return value != values.end () ? std::stoi(*value++) : defaultValue;
                }
                catch (std::exception&) {
                    return defaultValue;
                }
            };

            const auto source = nextStringOr (Glib::ustring ());
            const auto paramsFile = nextStringOr (Glib::ustring ());

            // Retired rows may remain until compaction. Skip before even
            // constructing the profile or consulting the source photo.
            if (source.empty() || paramsFile.empty() || !g_file_test(paramsFile.c_str(), G_FILE_TEST_EXISTS))
                continue;

            const auto outputFile = nextStringOr (Glib::ustring ());
            const auto saveFmt = nextStringOr (options.saveFormat.format);
            const auto jpegQuality = nextIntOr (options.saveFormat.jpegQuality);
            const auto jpegSubSamp = nextIntOr (options.saveFormat.jpegSubSamp);
            const auto pngBits = nextIntOr (options.saveFormat.pngBits);
            const auto tiffBits = nextIntOr (options.saveFormat.tiffBits);
            const auto tiffFloat = nextIntOr (options.saveFormat.tiffFloat);
            const auto tiffUncompressed = nextIntOr (options.saveFormat.tiffUncompressed);
            const auto saveParams = nextIntOr (options.saveFormat.saveParams);
            const auto forceFormatOpts = nextIntOr (options.forceFormatOpts);
            const auto fast = nextIntOr(false);
            const auto bigTiff = nextIntOr (options.saveFormat.bigTiff);
            const bool overwrite = nextIntOr(options.overwriteOutputFile) != 0;

            rtengine::procparams::ProcParams pparams;

            if (pparams.load(paramsFile, nullptr, /*fileExistsKnown=*/true))
                continue;

            auto thumb = CacheManager::getInstance ()->getEntry (source);

            if (!thumb)
                continue;

            auto job = rtengine::ProcessingJob::create (source, thumb->getType () == FT_Raw, pparams, fast);

            auto prevh = getMaxThumbnailHeight();
            auto prevw = prevh;
            thumb->getThumbnailSize(prevw, prevh, &pparams);

            auto entry = new BatchQueueEntry (job, pparams, source, prevw, prevh, thumb, overwrite);
            thumb->decreaseRef ();  // Removing the refCount acquired by cacheMgr->getEntry
            entry->setParent (this);

            // BatchQueueButtonSet have to be added before resizing to take them into account
            auto bqbs = new BatchQueueButtonSet (entry);
            bqbs->setButtonListener (this);
            entry->addButtonSet (bqbs);

            entry->savedParamsFile = paramsFile;
            recovery_.restored(paramsFile.raw());
            entry->selected = false;
            entry->outFileName = outputFile;

            if (!outputFile.empty ()) {
                auto& saveFormat = entry->saveFormat;
                saveFormat.format = saveFmt;
                saveFormat.jpegQuality = jpegQuality;
                saveFormat.jpegSubSamp = jpegSubSamp;
                saveFormat.pngBits = pngBits;
                saveFormat.tiffBits = tiffBits;
                saveFormat.tiffFloat = tiffFloat == 1;
                saveFormat.tiffUncompressed = tiffUncompressed != 0;
                saveFormat.bigTiff = bigTiff != 0;
                saveFormat.saveParams = saveParams != 0;
                entry->forceFormatOpts = forceFormatOpts != 0;
            } else {
                entry->forceFormatOpts = false;
            }

            fd.push_back (entry);
        }
    }

    redraw ();
    notifyListener ();

    return !fd.empty ();
}

void BatchQueue::cancelItems (const std::vector<ThumbBrowserEntryBase*>& items)
{
    std::vector<BatchQueueEntry*> removable_bqes;

    {
        MYWRITERLOCK(l, entryRW);
        clearVisibleEntries_();

        const auto cancelled = steep::changeBatchSelection(fd, items, steep::BatchAction::Cancel);
        removable_bqes.reserve(cancelled.size());
        for (const auto item : cancelled) {
            auto* entry = static_cast<BatchQueueEntry*>(item);
            previewUpdater_->cancel(*entry);
            if (anchor == item) {
                anchor = nullptr;
            }
            rtengine::ProcessingJob::destroy (entry->job);

            if (entry->thumbnail)
                entry->thumbnail->imageRemovedFromQueue ();

            if (!recovery_.release(entry->savedParamsFile.raw())) {
                entry->savedParamsFile.clear();
            }
            removable_bqes.push_back(entry);
        }

        for (const auto entry : fd)
            entry->selected = false;

        lastClicked = nullptr;
        selected.clear ();
    }

    if (!removable_bqes.empty()) {
        {
            MyMutex::MyLock lock(mutex_removable_batch_queue_entries);
            removable_batch_queue_entries.insert(removable_batch_queue_entries.end(),
                                                 removable_bqes.begin(), removable_bqes.end());
        }

        idle_register.add(
            [this]() -> bool
            {
                std::vector<BatchQueueEntry*> removable_bqes;

                mutex_removable_batch_queue_entries.lock();
                removable_batch_queue_entries.swap(removable_bqes);
                mutex_removable_batch_queue_entries.unlock();

                for (const auto entry : removable_bqes) {
                    ::g_remove(entry->savedParamsFile.c_str());
                    delete entry;
                }

                return false;
            }
        );
    }

    saveBatchQueue ();

    redraw ();
    notifyListener ();
}

void BatchQueue::headItems (const std::vector<ThumbBrowserEntryBase*>& items)
{
    {
        MYWRITERLOCK(l, entryRW);

        steep::changeBatchSelection(fd, items, steep::BatchAction::Head);
    }

    saveBatchQueue ();

    redraw ();
}

void BatchQueue::tailItems (const std::vector<ThumbBrowserEntryBase*>& items)
{
    {
        MYWRITERLOCK(l, entryRW);

        steep::changeBatchSelection(fd, items, steep::BatchAction::Tail);
    }

    saveBatchQueue ();

    redraw ();
}

void BatchQueue::selectAll ()
{
    {
        MYWRITERLOCK(l, entryRW);

        lastClicked = nullptr;
        selected.clear ();

        for (size_t i = 0; i < fd.size(); i++) {
            if (fd[i]->processing) {
                continue;
            }

            fd[i]->selected = true;
            selected.push_back (fd[i]);
        }
    }
    queue_draw ();
}

void BatchQueue::openLastSelectedItemInEditor()
{
    {
        MYREADERLOCK(l, entryRW);

        if (!selected.empty()) {
            openItemInEditor(selected.back());
        }
    }
}

void BatchQueue::updateDestinationPathPreview()
{
    MYWRITERLOCK(l, entryRW);

    if (!selected.empty()) {
        auto& entry = *selected.at(0);
        int sequence = 0;   // Sequence during subsequent queue processing can't be determined here
        const auto& options = App::get().options();
        Glib::ustring baseDestination = calcAutoFileNameBase(entry.filename, sequence, options.saveFormatBatch.format);
        Glib::ustring destination = Glib::ustring::compose ("%1.%2", baseDestination, options.saveFormatBatch.format);

        if (listener) {
            listener->setDestinationPreviewText(destination);
        }
    }
}

void BatchQueue::openItemInEditor(ThumbBrowserEntryBase* item)
{
    if (item) {
        std::vector< ::Thumbnail*> requestedItem;
        requestedItem.push_back(item->thumbnail);
        fileCatalog->openRequested(requestedItem);
    }
}


// Caller holds entryRW. Use the same size policy for the first job,
// subsequent jobs, and a retry after a failed encode.
void BatchQueue::beginEntry_(BatchQueueEntry* next)
{
    next->processing = true;
    next->sequence = ++sequence;
    processing = next;
    if (next->selected) {
        selected.erase(std::remove(selected.begin(), selected.end(), next), selected.end());
        next->selected = false;
    }

    // Apply the global export size cap (Queue → "Limit export size")
    // to the job's params just before processing so it also covers
    // entries reloaded from a saved queue.
    {
        const auto& opts = App::get().options();
        if (opts.exportMaxSizeEnabled && opts.exportMaxLongEdge > 0) {
            if (auto* jobImpl = dynamic_cast<rtengine::ProcessingJobImpl*>(next->job)) {
                const int cap = opts.exportMaxLongEdge;
                auto& rp = jobImpl->pparams.resize;

                if (!rp.enabled) {
                    rp.enabled = true;
                    rp.dataspec = 4; // long edge
                    rp.longedge = cap;
                    rp.allowUpscaling = false;
                    rp.method = "Lanczos";
                } else {
                    // An explicit resize is kept, but its pixel
                    // targets may not exceed the cap. Percentage
                    // scale can't be clamped without source dims.
                    rp.width = std::min(rp.width, cap);
                    rp.height = std::min(rp.height, cap);
                    rp.longedge = std::min(rp.longedge, cap);
                    rp.shortedge = std::min(rp.shortedge, cap);
                }
            }
        }
    }
}

void BatchQueue::startProcessing ()
{
    BatchQueueEntry* next;
    {
        MYWRITERLOCK(l, entryRW);
        if (processing || fd.empty()) {
            return;
        }
        next = static_cast<BatchQueueEntry*>(fd.front());
        sequence = 0;
        beginEntry_(next);
    }

    next->removeButtonSet();
    rtengine::startBatchProcessing(next->job, this);
    queue_draw();
    notifyListener();
}

void BatchQueue::setProgress(double p)
{
    {
        MYREADERLOCK(l, entryRW);
        if (!processing) {
            return;
        }
        processing->progress.store(p);
        if (!progressDamage_.request(processing->previewId_)) {
            return;
        }
    }

    // No geometry changed. Keep the last progress value even when the
    // panel is hidden, and repaint just the active cell on the GTK thread.
    idle_register.add([this]() {
        const auto id = progressDamage_.take();
        MYREADERLOCK(l, entryRW);
        if (internal.get_mapped() && processing && processing->previewId_ == id
                && processing->drawable && processing->updatepriority) {
            internal.queue_draw_area(processing->getX(), processing->getY(),
                                     processing->getEffectiveWidth() + 1,
                                     processing->getEffectiveHeight() + 1);
        }
        return false;
    });
}

void BatchQueue::setProgressStr(const Glib::ustring& str)
{
}

void BatchQueue::setProgressState(bool inProcessing)
{
}

void BatchQueue::restoreEntry_(BatchQueueEntry* entry)
{
    auto buttons = new BatchQueueButtonSet(entry);
    buttons->setButtonListener(this);
    entry->addButtonSet(buttons);
    entry->progress = 0;
    entry->job = rtengine::ProcessingJob::create(entry->filename, entry->thumbnail && entry->thumbnail->getType() == FT_Raw,
                                                 *entry->params, entry->fast_pipeline);
    entry->processing = false;
}

void BatchQueue::error(const Glib::ustring& message)
{
    // A process failure may race the previous job's encode.
    auto descr = finishPendingWrite_();
    if (!descr.empty()) {
        descr += "\n";
    }
    descr += message;
    {
        MYWRITERLOCK(l, entryRW);
        watermarkOverlay_.reset();
        if (processing) {
            restoreEntry_(processing);
            processing = nullptr;
        }
    }
    redraw();

    if (listener) {
        BatchQueueListener* const bql = listener;

        // The failed entry was put back in the queue above, so report the real
        // size: reporting 0 here disabled the Export Queue button while photos
        // were still waiting in the queue.
        int qsize = 0;
        {
            MYREADERLOCK(l, entryRW);
            qsize = fd.size();
        }

        idle_register.add(
            [bql, descr, qsize]() -> bool
            {
                bql->queueSizeChanged(qsize, false, true, descr);
                return false;
            }
        );
    }
}

Glib::ustring BatchQueue::finishPendingWrite_()
{
    if (!pendingWrite_.valid()) {
        return {};
    }
    pendingWrite_.get();
    const auto result = writeError_;
    auto entry = writing_;
    const auto paramsFile = entry->savedParamsFile;
    const bool committed = !writtenPath_.empty();
    bool checkpoint = false;
    if (committed && entry->thumbnail) {
        entry->thumbnail->imageDeveloped();
        entry->thumbnail->imageRemovedFromQueue();
    }
    {
        // GTK paints its visible list after releasing entryRW. Serialize
        // removal with that paint and invalidate the old layout before the
        // next one can observe a deleted entry.
        GThreadLock gui;
        MYWRITERLOCK(l, entryRW);
        if (entry == processing) {
            watermarkOverlay_.reset(); // last pending write in this export run
            processing = nullptr;
        }
        writing_ = nullptr;
        if (committed) {
            previewUpdater_->cancel(*entry);
            clearVisibleEntries_();
            clearDrawableEntries_();
            // Processing entries are pinned at the front, even on reorder.
            fd.erase(fd.begin());
            checkpoint = recovery_.commit(paramsFile.raw(), fd.size());
            delete entry;
        } else {
            restoreEntry_(entry);
        }
    }
    if (committed) {
        if (checkpoint) {
            saveBatchQueue();
        }
        if (listener) {
            idle_register.add([bql = listener, path = writtenPath_]() {
                bql->setDestinationPreviewText(path);
                return false;
            });
        }
    }
    return result;
}

rtengine::ProcessingJob* BatchQueue::imageReady(rtengine::IImagefloat* img)
{
    std::shared_ptr<rtengine::IImagefloat> image(img);
    const auto failure = finishPendingWrite_();
    if (!failure.empty()) {
        // The engine has consumed the current job as well. Requeue it.
        error(failure);
        return nullptr;
    }

    // save image img
    Glib::ustring fname;
    SaveFormat saveFormat;

    const auto& options = App::get().options();
    if (processing->outFileName.empty()) { // auto file name
        saveFormat = options.saveFormatBatch;
        Glib::ustring s = calcAutoFileNameBase (processing->filename, processing->sequence, saveFormat.format);
        fname = s + "." + saveFormat.format;
    } else { // use the save-as filename with automatic completion for uniqueness
        if (processing->forceFormatOpts) {
            saveFormat = processing->saveFormat;
        } else {
            saveFormat = options.saveFormatBatch;
        }

        // The output filename's extension is forced to the current or selected output format,
        // despite what the user have set in the filename's field of the "Save as" dialog box
        fname = removeExtension(processing->outFileName) + "." + saveFormat.format;
    }

    if (!image) {
        error(M("MAIN_MSG_CANNOTSAVE") + "\n" + fname);
        return nullptr;
    }

    {
        // Watermark, encode and write on the IO lane, so the next job starts
        // now instead of after a 0.5-2 s encode (16-bit TIFF at 26 MP).
        const WatermarkOptions wmOpts = options.watermark;
        const SaveFormat format = saveFormat;
        std::shared_ptr<rtengine::procparams::ProcParams> savedParams;
        if (saveFormat.saveParams) {
            savedParams = std::make_shared<rtengine::procparams::ProcParams>(*processing->params);
        }
        const auto policy = processing->overwriteFile ? steep::ExportPolicy::ReplaceOrNumber
                                                       : steep::ExportPolicy::Unique;
        writing_ = processing;
        writtenPath_.clear();
        // The IO executor catches exceptions. Fail closed until every step
        // succeeds and distinguish a sidecar error from an image failure.
        writeError_ = M("MAIN_MSG_CANNOTSAVE") + "\n" + fname;
        pendingWrite_ = steep::runBackgroundJoinable([this, image, fname, wmOpts, format, savedParams, policy]() {
            if (g_mkdir_with_parents(Glib::path_get_dirname(fname).c_str(), 0755)) {
                return;
            }
            if (wmOpts.enabled && watermarkHasContent(wmOpts)) {
                applyWatermark(image.get(), wmOpts, &watermarkOverlay_);
            }
            writtenPath_ = steep::writeExport(fname.raw(), policy, [&](const std::string& tmp) {
                if (format.format == "tif") {
                    return image->saveAsTIFF(tmp, format.tiffBits, format.tiffFloat,
                                             format.tiffUncompressed, format.bigTiff) == 0;
                }
                if (format.format == "png") {
                    return image->saveAsPNG(tmp, format.pngBits) == 0;
                }
                if (format.format == "jpg") {
                    return image->saveAsJPEG(tmp, format.jpegQuality, format.jpegSubSamp) == 0;
                }
                return false;
            });
            if (writtenPath_.empty()) {
                return;
            }
            if (savedParams) {
                const Glib::ustring sidecar = writtenPath_ + ".out" + App::PARAM_FILE_EXTENSION;
                writeError_ = M("BATCHQUEUE_SIDECAR_FAILED") + "\n" + sidecar;
                if (steep::writeExport(sidecar.raw(), steep::ExportPolicy::Replace, [&](const std::string& tmp) {
                    return savedParams->save(tmp) == 0;
                }).empty()) {
                    return;
                }
            }
            writeError_.clear();
        }, steep::Lane::IO);
    }
    image.reset();

    BatchQueueEntry* next = nullptr;
    {
        MYWRITERLOCK(l, entryRW);
        // Keep the first row and its on-disk recovery profile until the
        // writer finishes. Only the second row may start in parallel.
        if (fd.size() > 1 && listener && listener->canStartNext()) {
            next = static_cast<BatchQueueEntry*>(fd[1]);
            beginEntry_(next);
        }
    }
    if (next) {
        // Cairo surfaces in this button set may still be rendering.
        GThreadLock lock;
        next->removeButtonSet();
    } else {
        const auto finalFailure = finishPendingWrite_();
        if (!finalFailure.empty()) {
            error(finalFailure);
            return nullptr;
        }
    }

    redraw ();
    notifyListener ();

    return next ? next->job : nullptr;
}

// Calculates automatic filename of processed batch entry, but just the base name
// example output: "c:\out\converted\dsc0121"
// format is the output file format, e.g. "jpg", "tif", "png", etc.  It is used to put format in file path using "%e"
Glib::ustring BatchQueue::calcAutoFileNameBase (const Glib::ustring& origFileName, int sequence, const Glib::ustring& format)
{

    std::vector<Glib::ustring> da;

    for (size_t i = 0; i < origFileName.size(); i++) {
        while ((i < origFileName.size()) && (origFileName[i] == '\\' || origFileName[i] == '/')) {
            i++;
        }

        if (i >= origFileName.size()) {
            break;
        }

        Glib::ustring tok;

        while ((i < origFileName.size()) && !(origFileName[i] == '\\' || origFileName[i] == '/')) {
            tok = tok + origFileName[i++];
        }

        if (i < origFileName.size()) {  // omit the last token, which is the file name
            da.push_back (tok);
        }
    }

//    for (unsigned i=0; i<da.size(); i++)
//        printf ("da[%u]: \"%s\"\n", i, da[i].c_str());

    // extracting filebase
    Glib::ustring filename;

    int extpos = origFileName.size() - 1;

    for (; extpos >= 0 && origFileName[extpos] != '.'; extpos--);

    for (int k = extpos - 1; k >= 0 && origFileName[k] != '/' && origFileName[k] != '\\'; k--) {
        filename = origFileName[k] + filename;
    }

    const auto& options = App::get().options();

//    printf ("%d, |%s|\n", extpos, filename.c_str());

    // constructing full output path
//    printf ("path=|%s|\n", options.savePath.c_str());

    Glib::ustring path;

    if (options.saveUsePathTemplate) {
        unsigned int ix = 0;

        while (ix < options.savePathTemplate.size()) {
            if (options.savePathTemplate[ix] == '%') {
                ix++;

                if (options.savePathTemplate[ix] == 'P') {
                    // insert path elements from given index to the end
                    ix++;
                    int n = decodePathIndex(ix, options.savePathTemplate, da.size());
                    if (n < 0) {
                        n = 0;  // if too many elements specified, return all available elements
                    }
                    if (n < static_cast<int>(da.size())) {
                        if (n == 0) {
                            appendAbsolutePathPrefix(path, origFileName);
                        }
                        for (unsigned int i = static_cast<unsigned int>(n); i < da.size(); i++) {
                            path += da[i] + PATH_SEPARATOR;
                        }
                    }
                    // If the next template character is a separator, skip it, because path already has one
                    ix++;
                    if (ix < options.savePathTemplate.size() && options.savePathTemplate[ix] != '/' && options.savePathTemplate[ix] != '\\') {
                        ix--;
                    }
                } else if (options.savePathTemplate[ix] == 'p') {
                    // insert path elements from the start of the path up to the given index
                    ix++;
                    int n = decodePathIndex(ix, options.savePathTemplate, da.size());
                    if (n >= 0) {
                        appendAbsolutePathPrefix(path, origFileName);
                    }
                    for (unsigned int i=0; static_cast<int>(i) <= n && i < da.size(); i++) {
                        path += da[i] + PATH_SEPARATOR;
                    }
                    // If the next template character is a separator, skip it, because path already has one
                    ix++;
                    if (ix < options.savePathTemplate.size() && options.savePathTemplate[ix] != '/' && options.savePathTemplate[ix] != '\\') {
                        ix--;
                    }
                } else if (options.savePathTemplate[ix] == 'd') {
                    // insert a single directory name from the file's path
                    ix++;
                    int n = decodePathIndex(ix, options.savePathTemplate, da.size());
                    if (n >= 0 && n < static_cast<int>(da.size())) {
                        path += da[n];
                    }
                } else if (options.savePathTemplate[ix] == 'f') {
                    path += filename;
                } else if (options.savePathTemplate[ix] == 'e') { // file format from input args
                    path += format;
                } else if (options.savePathTemplate[ix] == 'r') { // rank from pparams
                    char rank;
                    rtengine::procparams::ProcParams pparams;

                    if( pparams.load(origFileName + App::PARAM_FILE_EXTENSION) == 0 ) {
                        if (!pparams.inTrash) {
                            rank = pparams.rank + '0';
                        } else {
                            rank = 'x';
                        }
                    } else {
                        rank = '0';    // if param file not loaded (e.g. does not exist), default to rank=0
                    }

                    path += rank;
                } else if (options.savePathTemplate[ix] == 's') { // sequence
                    std::ostringstream seqstr;

                    int w = options.savePathTemplate[ix + 1] - '0';

                    if (w >= 1 && w <= 9) {
                        ix++;
                        seqstr << std::setw (w) << std::setfill ('0');
                    }

                    seqstr << sequence;
                    path += seqstr.str ();
                } else if (options.savePathTemplate[ix] == 't') {
                    // Insert formatted date/time value. Character after 't' defines time source
                    if (++ix < options.savePathTemplate.size()) {
                        Glib::DateTime dateTime;
                        switch(options.savePathTemplate[ix++])
                        {
                            case 'E':   // (approximate) time when export started
                            {
                                dateTime = Glib::DateTime::create_now_local();
                                break;
                            }
                            case 'F': // time when file was last saved
                            {
                                Glib::RefPtr<Gio::File> file = Gio::File::create_for_path(origFileName);
                                if (file) {
                                    Glib::RefPtr<Gio::FileInfo> info = file->query_info(G_FILE_ATTRIBUTE_TIME_MODIFIED);
                                    if (info) {
                                        dateTime = info->get_modification_date_time();
                                    }
                                }
                                break;
                            }
                            case 'P':   // time when picture was taken
                            {
                                const auto timestamp = FramesData(origFileName).getDateTimeAsTS();
                                dateTime = Glib::DateTime::create_now_local(timestamp);
                                break;
                            }
                            default:
                            {
                                break;
                            }
                        }
                        if (dateTime) {
                            appendFormattedTime(path, ix, options.savePathTemplate, dateTime);
                        }
                    }
                }
            }

            else {
                path += options.savePathTemplate[ix];
            }

            ix++;
        }
    } else {
        path = Glib::build_filename (options.savePathFolder, filename);
    }

    return path;
}

void BatchQueue::buttonPressed (LWButton* button, int actionCode, void* actionData)
{
    const std::vector<ThumbBrowserEntryBase*> bqe = {static_cast<BatchQueueEntry*>(actionData)};

    if (actionCode == 10) { // cancel
        cancelItems (bqe);
    } else if (actionCode == 8) { // to head
        headItems (bqe);
    } else if (actionCode == 9) { // to tail
        tailItems (bqe);
    }
}

void BatchQueue::notifyListener ()
{
    if (listener) {
        bool queueRunning;
        BatchQueueListener* const bql = listener;

        int qsize = 0;
        {
            MYREADERLOCK(l, entryRW);
            qsize = fd.size();
            queueRunning = processing != nullptr;
        }

        idle_register.add(
            [bql, qsize, queueRunning]() -> bool
            {
                bql->queueSizeChanged(qsize, queueRunning, false, {});
                return false;
            }
        );
    }
}

void BatchQueue::redrawNeeded (LWButton* button)
{
    GThreadLock lock;
    queue_draw ();
}

void BatchQueue::selectionChanged()
{
    updateDestinationPathPreview();
}
