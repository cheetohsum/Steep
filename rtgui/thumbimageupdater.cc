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

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <gtkmm.h>

#include "thumbimageupdater.h"
#include "thumbbrowserentrybase.h"

#include "guiutils.h"
#include "rawloadactivity.h"
#include "editactivity.h"
#include "threadutils.h"
#include "thumbnail.h"

#include "workerpriority.h"

#include "rtengine/myfile.h"
#include "rtengine/procparams.h"

#ifdef _OPENMP
#include <omp.h>
#endif

#define DEBUG(format,args...)
//#define DEBUG(format,args...) printf("ThumbImageUpdate::%s: " format "\n", __FUNCTION__, ## args)

static bool isJpegThumbnailJob(const ThumbBrowserEntryBase* entry)
{
    if (!entry) {
        return false;
    }

    const auto dot = entry->filename.find_last_of('.');
    if (dot == Glib::ustring::npos || dot + 1 >= entry->filename.length()) {
        return false;
    }

    const auto extension = entry->filename.substr(dot + 1).lowercase();
    return extension == "jpg" || extension == "jpeg";
}

class ThumbImageUpdater::Impl :
    public rtengine::NonCopyable
{
public:

    struct Job {
        Job(ThumbBrowserEntryBase* tbe, bool* priority, bool upgrade,
            bool forceUpgrade, bool cachePixbuf, ThumbImageUpdateListener* listener):
            tbe_(tbe),
            /*pparams_(pparams),
            height_(height), */
            priority_(priority),
            upgrade_(upgrade),
            force_upgrade_(forceUpgrade),
            cache_pixbuf_(cachePixbuf),
            jpeg_(isJpegThumbnailJob(tbe)),
            seek_(upgrade && tbe && rtengine::fileIncursSeekPenalty(tbe->filename.c_str())),
            foreground_(false),
            listener_(listener)
        {}

        Job():
            tbe_(nullptr),
            priority_(nullptr),
            upgrade_(false),
            force_upgrade_(false),
            cache_pixbuf_(false),
            jpeg_(false),
            seek_(false),
            foreground_(false),
            listener_(nullptr)
        {}

        ThumbBrowserEntryBase* tbe_;
        /*rtengine::procparams::ProcParams pparams_;
        int height_;*/
        bool* priority_;
        bool upgrade_;
        bool force_upgrade_;
        bool cache_pixbuf_;
        bool jpeg_;
        // Upgrade of a file on a spinning (or unknown) disk.
        bool seek_;
        bool foreground_;
        ThumbImageUpdateListener* listener_;
        // Order in which the job was queued; see cancelled_.
        std::uint64_t seq_ = 0;
    };

    typedef std::list<Job> JobList;

    struct JobKey {
        ThumbBrowserEntryBase* tbe;
        ThumbImageUpdateListener* listener;
        bool upgrade;
        bool force_upgrade;

        bool operator==(const JobKey& other) const
        {
            return tbe == other.tbe
                && listener == other.listener
                && upgrade == other.upgrade
                && force_upgrade == other.force_upgrade;
        }
    };

    struct JobKeyHash {
        std::size_t operator()(const JobKey& key) const
        {
            auto hash = static_cast<std::size_t>(reinterpret_cast<std::uintptr_t>(key.tbe));
            const auto listenerHash = static_cast<std::size_t>(reinterpret_cast<std::uintptr_t>(key.listener));
            hash ^= listenerHash + 0x9e3779b9 + (hash << 6) + (hash >> 2);
            hash ^= static_cast<std::size_t>(key.upgrade) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
            hash ^= static_cast<std::size_t>(key.force_upgrade) + 0x9e3779b9 + (hash << 6) + (hash >> 2);

            return hash;
        }
    };

    Impl():
        active_(0),
        inactive_waiting_(false),
        maxThreadCount_(1),
        queuedWorkers_(0),
        nonUpgradeJobs_(0),
        foregroundJobCount_(0),
        activeJpegJobs_(0),
        activeUpgradeJobs_(0),
        activeSeekUpgradeJobs_(0),
        maxUpgradeJobs_(2),
        upgradeRetryArmed_(false),
        pauseDepth_(0),
        priorityScanNeeded_(true)
    {
#ifdef _OPENMP
        int threadCount = omp_get_num_procs();
#else
        int threadCount = std::max(2u, std::thread::hardware_concurrency());
#endif
        // Cold folder loads need enough workers to extract first-pass
        // embedded previews promptly, while still leaving headroom for the
        // editor and foreground RAW decode (workers run below normal
        // priority, so a wider pool on big machines is safe).
        threadCount = std::max(2, std::min(threadCount, 12));
        maxThreadCount_ = threadCount;
        // A RAW upgrade decodes the whole file (hundreds of ms, hundreds of
        // MB). Now that every untouched RAW is eligible, keep most of the pool
        // free for cheap first-pass previews and bound the peak memory.
        maxUpgradeJobs_ = std::max(2, threadCount / 3);

        threadPool_.reset(new Glib::ThreadPool(threadCount, true));
        priorityScanHint_ = jobs_.end();
        firstCachePixbuf_ = jobs_.end();
        firstCachedNonUpgrade_ = jobs_.end();
        firstNonUpgrade_ = jobs_.end();
    }

    std::unique_ptr<Glib::ThreadPool> threadPool_;

    // Need to be a std::mutex because used in a std::condition_variable object...
    // This is the only exceptions along with GThreadMutex (guiutils.cc), MyMutex is used everywhere else
    std::mutex mutex_;

    JobList jobs_;

    std::unordered_map<JobKey, JobList::iterator, JobKeyHash> jobIndex_;

    JobList::iterator priorityScanHint_;

    JobList::iterator firstCachePixbuf_;
    JobList::iterator firstCachedNonUpgrade_;

    JobList::iterator firstNonUpgrade_;

    std::atomic<unsigned int> active_;

    bool inactive_waiting_;

    std::condition_variable inactive_;

    // Listeners that have been removed, with the last job number issued when
    // they were: jobs queued up to then are skipped. Keyed by address alone,
    // this used to swallow every job of a NEW entry that reused a freed
    // address until the updater went fully idle, leaving its tile grey until
    // clicked (old entries are freed while the next folder is loading).
    std::unordered_map<ThumbImageUpdateListener*, std::uint64_t> cancelled_;
    std::uint64_t jobSeq_ = 0;

    std::unordered_map<ThumbImageUpdateListener*, unsigned int> callbacksInFlight_;

    int maxThreadCount_;

    int queuedWorkers_;

    std::size_t nonUpgradeJobs_;

    std::size_t foregroundJobCount_;

    int activeJpegJobs_;

    int activeUpgradeJobs_;

    int activeSeekUpgradeJobs_;

    int maxUpgradeJobs_;

    bool upgradeRetryArmed_;

    std::atomic<unsigned> pauseDepth_;

    bool priorityScanNeeded_;

    // Match ImageIO's scaled-JPEG gate here so workers stay available for
    // RAW and non-JPEG thumbnails instead of blocking inside the decoder.
    static constexpr int kMaxConcurrentBackgroundJpegJobs = 3;

    // Keep capacity available for thumbnails that become visible after a
    // background folder scan has already filled the queue.
    static constexpr int kForegroundWorkerReserve = 2;

    // Workers allowed to keep filling visible cells while the foreground holds
    // the pause. Small enough that the editor still gets the machine.
    static constexpr int kPausedVisibleWorkers = 2;

    // A RAW upgrade reads the whole file. On a spinning disk several of them,
    // or one beside a foreground RAW decode, turn sequential reads into seeks
    // and slow everything else down. So they only start once foreground RAW
    // loading has been quiet for a while, and at most two run there: one
    // streams its file (Thumbnail serialises that read) while the other
    // decodes.
    static constexpr int kMaxSeekPenaltyUpgradeJobs = 2;
    static constexpr int kUpgradeForegroundQuietMs = 1000;
    static constexpr int kUpgradeRetryMinMs = 100;

    enum class UpgradeGate {
        Open,
        Paused,     // foreground holds the pause; upgrades never run then
        NotQuiet    // foreground RAW load active or recent; retry later
    };

    UpgradeGate
    upgradeGateLocked_() const
    {
        if (visibleOnlyLocked_()) {
            return UpgradeGate::Paused;
        }

        // Defer speculative full-file upgrades, preserving quick visible
        // jobs. The existing NotQuiet timer also wakes after an edit ends.
        return !steep::editActivity().active() && isRawLoadForegroundQuietForMs(kUpgradeForegroundQuietMs)
            ? UpgradeGate::Open
            : UpgradeGate::NotQuiet;
    }

    bool
    canRunLocked_(const Job& job, UpgradeGate gate) const
    {
        if (job.jpeg_ && activeJpegJobs_ >= kMaxConcurrentBackgroundJpegJobs) {
            return false;
        }

        if (!job.upgrade_) {
            return true;
        }

        return gate == UpgradeGate::Open
            && activeUpgradeJobs_ < maxUpgradeJobs_
            && (!job.seek_ || activeSeekUpgradeJobs_ < kMaxSeekPenaltyUpgradeJobs);
    }

    // Upgrades held back only by foreground RAW activity have nobody to wake
    // them once it goes quiet, so check back from the main loop.
    void
    armUpgradeRetryLocked_()
    {
        if (upgradeRetryArmed_) {
            return;
        }

        upgradeRetryArmed_ = true;
        const int delayMs = std::max(
            kUpgradeRetryMinMs,
            rawLoadForegroundQuietRetryMs(kUpgradeForegroundQuietMs, kUpgradeRetryMinMs));
        Glib::signal_timeout().connect_once(
            [this]() {
                int workersToPush = 0;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    upgradeRetryArmed_ = false;
                    workersToPush = scheduleWorkersLocked_();
                }
                pushWorkers_(workersToPush);
            },
            delayMs);
    }

    struct CallbackLease {
        CallbackLease(Impl& impl, ThumbImageUpdateListener* listener):
            impl_(impl),
            listener_(listener),
            active_(false)
        {}

        ~CallbackLease()
        {
            if (active_) {
                impl_.finishCallback_(listener_);
            }
        }

        Impl& impl_;
        ThumbImageUpdateListener* listener_;
        bool active_;
    };

    static JobKey
    keyForJob_(const Job& job)
    {
        return JobKey{job.tbe_, job.listener_, job.upgrade_, job.force_upgrade_};
    }

    void
    recountForegroundJobsLocked_()
    {
        foregroundJobCount_ = static_cast<std::size_t>(std::count_if(
            jobs_.begin(),
            jobs_.end(),
            [](const Job& job) {
                return job.priority_ && *job.priority_;
            }));
    }

    int
    workerLimitLocked_() const
    {
        return foregroundJobCount_ > 0
            ? maxThreadCount_
            : std::max(2, maxThreadCount_ - kForegroundWorkerReserve);
    }

    JobList::iterator
    findNextNonUpgradeLocked_(JobList::iterator start)
    {
        for (auto i = start; i != jobs_.end(); ++i) {
            if (!i->upgrade_) {
                return i;
            }
        }

        return jobs_.end();
    }

    JobList::iterator
    findNextCachePixbufLocked_(JobList::iterator start, bool nonUpgradeOnly = false)
    {
        for (auto i = start; i != jobs_.end(); ++i) {
            if (i->cache_pixbuf_ && (!nonUpgradeOnly || !i->upgrade_)) {
                return i;
            }
        }

        return jobs_.end();
    }

    // Jobs are appended in sequence order. A duplicate can turn an older
    // browser request into an editor request without moving its queue slot.
    void rememberCachedJobLocked_(JobList::iterator job)
    {
        if (firstCachePixbuf_ == jobs_.end() || job->seq_ < firstCachePixbuf_->seq_) {
            firstCachePixbuf_ = job;
        }
        if (!job->upgrade_ && (firstCachedNonUpgrade_ == jobs_.end()
                              || job->seq_ < firstCachedNonUpgrade_->seq_)) {
            firstCachedNonUpgrade_ = job;
        }
    }

    JobList::iterator
    eraseJobLocked_(JobList::iterator job)
    {
        const auto next = std::next(job);
        if (firstCachePixbuf_ == job) {
            firstCachePixbuf_ = findNextCachePixbufLocked_(next);
        }
        if (firstCachedNonUpgrade_ == job) {
            firstCachedNonUpgrade_ = findNextCachePixbufLocked_(next, true);
        }

        if (job->priority_ && *job->priority_ && foregroundJobCount_ > 0) {
            --foregroundJobCount_;
        }

        if (priorityScanHint_ == job) {
            priorityScanHint_ = next;
        }

        if (!job->upgrade_ && nonUpgradeJobs_ > 0) {
            --nonUpgradeJobs_;
            if (firstNonUpgrade_ == job) {
                firstNonUpgrade_ = findNextNonUpgradeLocked_(next);
            }
        }

        jobIndex_.erase(keyForJob_(*job));
        const auto erasedNext = jobs_.erase(job);

        if (jobs_.empty()) {
            priorityScanHint_ = jobs_.end();
            firstCachePixbuf_ = jobs_.end();
            firstNonUpgrade_ = jobs_.end();
        } else if (priorityScanHint_ == jobs_.end()) {
            priorityScanHint_ = jobs_.begin();
        }

        return erasedNext;
    }

    bool
    addJobLocked_(const Job& job)
    {
        const JobKey key = keyForJob_(job);
        const auto existing = jobIndex_.find(key);
        if (existing != jobIndex_.end()) {
            DEBUG("updating job %s", job.tbe_->shortname.c_str());
            // we have one, update queue entry, will be picked up by thread when processed
            const bool wasForeground = existing->second->priority_ && *existing->second->priority_;
            const bool isForeground = job.priority_ && *job.priority_;
            existing->second->priority_ = job.priority_;
            if (isForeground && !wasForeground) {
                ++foregroundJobCount_;
            } else if (!isForeground && wasForeground && foregroundJobCount_ > 0) {
                --foregroundJobCount_;
            }
            const bool gainedCachePixbuf = job.cache_pixbuf_ && !existing->second->cache_pixbuf_;
            existing->second->cache_pixbuf_ = existing->second->cache_pixbuf_ || job.cache_pixbuf_;
            if (gainedCachePixbuf) {
                rememberCachedJobLocked_(existing->second);
            }
            if (job.priority_ && *job.priority_) {
                priorityScanNeeded_ = true;
            }
            return false;
        }

        // create a new job and append to queue
        DEBUG("queueing job %s", job.tbe_->shortname.c_str());
        jobs_.push_back(job);
        auto inserted = jobs_.end();
        --inserted;
        inserted->seq_ = ++jobSeq_;
        if (job.priority_ && *job.priority_) {
            ++foregroundJobCount_;
        }
        jobIndex_.emplace(key, inserted);
        if (job.cache_pixbuf_) {
            rememberCachedJobLocked_(inserted);
        }
        if (!job.upgrade_) {
            ++nonUpgradeJobs_;
            if (firstNonUpgrade_ == jobs_.end()) {
                firstNonUpgrade_ = inserted;
            }
        }

        if (priorityScanHint_ == jobs_.end()) {
            priorityScanHint_ = inserted;
        }

        if (job.priority_ && *job.priority_) {
            priorityScanNeeded_ = true;
        }

        return true;
    }

    JobList::iterator
    findPriorityJobLocked_(bool nonUpgradeOnly = false)
    {
        if (jobs_.empty() || !priorityScanNeeded_) {
            return jobs_.end();
        }

        auto start = priorityScanHint_;
        if (start == jobs_.end()) {
            start = jobs_.begin();
        }

        auto i = start;
        bool sawPriority = false;
        do {
            if ( *(i->priority_) ) {
                sawPriority = true;
                if (nonUpgradeOnly && i->upgrade_) {
                    ++i;
                    if (i == jobs_.end()) {
                        i = jobs_.begin();
                    }
                    continue;
                }
                DEBUG("processing(priority) %s", i->tbe_->thumbnail->getFileName().c_str());
                priorityScanHint_ = std::next(i);
                if (priorityScanHint_ == jobs_.end()) {
                    priorityScanHint_ = jobs_.begin();
                }
                return i;
            }

            ++i;
            if (i == jobs_.end()) {
                i = jobs_.begin();
            }
        } while (i != start);

        priorityScanHint_ = jobs_.begin();
        if (!nonUpgradeOnly || !sawPriority) {
            priorityScanNeeded_ = false;
        }
        return jobs_.end();
    }

    // While the foreground (editor open / render) holds the pause, only work
    // the user can actually see is allowed through, on a small slice of the
    // pool. Freezing outright leaves the filmstrip full of empty cells for the
    // whole editor open, which is exactly when the user is looking at it.
    bool
    visibleOnlyLocked_() const
    {
        return pauseDepth_.load(std::memory_order_relaxed) > 0;
    }

    JobList::iterator
    pickBestVisibleJobLocked_()
    {
        // Upgrades are excluded: a whole-RAW read is exactly the disk traffic
        // the pause exists to keep away from the editor.
        const auto runnableVisible = [this](const Job& job) {
            return job.priority_
                && *job.priority_
                && !job.upgrade_
                && (!job.jpeg_ || activeJpegJobs_ < kMaxConcurrentBackgroundJpegJobs);
        };

        JobList::iterator i = findPriorityJobLocked_(true);

        if (i == jobs_.end()) {
            i = findPriorityJobLocked_();
        }

        if (i == jobs_.end() || !runnableVisible(*i)) {
            // priorityScanNeeded_ / foregroundJobCount_ are hints kept in sync
            // by the viewport scan and can lag; confirm directly before giving
            // up, and self-heal the counter so workers stop being woken for
            // work that no longer exists.
            i = std::find_if(jobs_.begin(), jobs_.end(), runnableVisible);

            if (i != jobs_.end()) {
                priorityScanNeeded_ = true;
            } else if (std::none_of(
                           jobs_.begin(),
                           jobs_.end(),
                           [](const Job& job) { return job.priority_ && *job.priority_; })) {
                foregroundJobCount_ = 0;
            }
        }

        return i;
    }

    JobList::iterator
    pickBestJobLocked_()
    {
        if (visibleOnlyLocked_()) {
            return pickBestVisibleJobLocked_();
        }

        JobList::iterator i = findPriorityJobLocked_(true);

        if (i == jobs_.end()) {
            // Browser-only batches have no cached jobs. Avoid rescanning
            // every remaining entry on every pick under the worker lock.
            i = firstCachedNonUpgrade_;
            if (i != jobs_.end()) {
                DEBUG("processing(cache-pixbuf/not-upgrade) %s", i->tbe_->thumbnail->getFileName().c_str());
            }
        }

        // see if any non-upgrade jobs exist; these put first-pass thumbnails
        // on screen and should beat expensive RAW thumbnail upgrades.
        if (i == jobs_.end() && firstNonUpgrade_ != jobs_.end()) {
            i = firstNonUpgrade_;
            DEBUG("processing(not-upgrade) %s", i->tbe_->thumbnail->getFileName().c_str());
        }

        if (i == jobs_.end()) {
            i = findPriorityJobLocked_();
        }

        if (i == jobs_.end() && firstCachePixbuf_ != jobs_.end()) {
            i = firstCachePixbuf_;
            DEBUG("processing(cache-pixbuf) %s", i->tbe_->thumbnail->getFileName().c_str());
        }

        // if none, then use first
        if ( i == jobs_.end() ) {
            i = jobs_.begin();
            DEBUG("processing(first) %s", i->tbe_->thumbnail->getFileName().c_str());
        }

        const UpgradeGate gate = upgradeGateLocked_();
        const auto canRun = [this, gate](const Job& job) {
            return canRunLocked_(job, gate);
        };
        if (i != jobs_.end() && !canRun(*i)) {
            i = std::find_if(jobs_.begin(), jobs_.end(), canRun);
        }

        return i;
    }

    bool
    takeNextJobLocked_(Job& j, Thumbnail*& thm, std::pair<hidpi::LogicalSize, int>& size_and_scale)
    {
        while (!jobs_.empty()) {
            JobList::iterator i = pickBestJobLocked_();

            if (i == jobs_.end()) {
                return false;
            }

            // copy found job
            j = *i;
            j.foreground_ = j.priority_ && *j.priority_;

            // remove so not run again
            eraseJobLocked_(i);
            DEBUG("%d job(s) remaining", int(jobs_.size()) );

            // If listener already cancelled, skip entirely
            if (cancelledLocked_(j.listener_, j.seq_)) {
                continue;
            }

            // Copy data from entry while it's guaranteed alive (under lock).
            // Hold a reference to the thumbnail so it survives entry deletion.
            thm = j.tbe_->thumbnail;
            thm->increaseRef();
            size_and_scale = j.tbe_->getDesiredPreviewSize();
            if (j.jpeg_) {
                ++activeJpegJobs_;
            }
            if (j.upgrade_) {
                ++activeUpgradeJobs_;
                if (j.seek_) {
                    ++activeSeekUpgradeJobs_;
                }
            }

            return true;
        }

        return false;
    }

    int
    scheduleWorkersLocked_()
    {
        if (jobs_.empty()) {
            return 0;
        }

        const bool visibleOnly = visibleOnlyLocked_();

        if (visibleOnly && foregroundJobCount_ == 0) {
            return 0;
        }

        const int workerLimit =
            visibleOnly
                ? std::min(kPausedVisibleWorkers, maxThreadCount_)
                : workerLimitLocked_();
        const int running = static_cast<int>(active_.load(std::memory_order_relaxed));
        const int capacity = workerLimit - running - queuedWorkers_;
        int availableJpegSlots = std::max(
            0,
            kMaxConcurrentBackgroundJpegJobs - activeJpegJobs_);
        const UpgradeGate gate = upgradeGateLocked_();
        int availableUpgradeSlots = gate == UpgradeGate::Open
            ? std::max(0, maxUpgradeJobs_ - activeUpgradeJobs_)
            : 0;
        int availableSeekUpgradeSlots = std::max(0, kMaxSeekPenaltyUpgradeJobs - activeSeekUpgradeJobs_);
        bool upgradeWaitsForQuiet = false;
        int runnableJobs = 0;
        for (const auto& job : jobs_) {
            if (visibleOnly && !(job.priority_ && *job.priority_)) {
                continue;
            }
            if (job.upgrade_) {
                if (gate == UpgradeGate::NotQuiet) {
                    upgradeWaitsForQuiet = true;
                } else if (availableUpgradeSlots > 0 && (!job.seek_ || availableSeekUpgradeSlots > 0)) {
                    --availableUpgradeSlots;
                    if (job.seek_) {
                        --availableSeekUpgradeSlots;
                    }
                    ++runnableJobs;
                }
            } else if (!job.jpeg_) {
                ++runnableJobs;
            } else if (availableJpegSlots > 0) {
                --availableJpegSlots;
                ++runnableJobs;
            }
            if (runnableJobs >= capacity + queuedWorkers_) {
                break;
            }
        }
        if (upgradeWaitsForQuiet) {
            armUpgradeRetryLocked_();
        }
        const int usefulWorkers = runnableJobs - queuedWorkers_;
        const int toSchedule = std::max(0, std::min(capacity, usefulWorkers));
        queuedWorkers_ += toSchedule;

        return toSchedule;
    }

    void
    pushWorkers_(int count)
    {
        for (int i = 0; i < count; ++i) {
            threadPool_->push(sigc::mem_fun(*this, &ThumbImageUpdater::Impl::processQueuedJobs_));
        }
    }

    void
    notifyInactiveLocked_()
    {
        if (active_.load(std::memory_order_relaxed) == 0 && queuedWorkers_ == 0) {
            // All jobs finished; safe to clear cancelled set.
            cancelled_.clear();
            if (inactive_waiting_) {
                inactive_waiting_ = false;
                inactive_.notify_all();
            }
        }
    }

    bool
    cancelledLocked_(ThumbImageUpdateListener* listener, std::uint64_t seq) const
    {
        const auto it = cancelled_.find(listener);
        return it != cancelled_.end() && seq <= it->second;
    }

    bool
    beginCallbackLocked_(ThumbImageUpdateListener* listener, std::uint64_t seq)
    {
        if (cancelledLocked_(listener, seq)) {
            return false;
        }

        ++callbacksInFlight_[listener];
        return true;
    }

    void
    finishCallback_(ThumbImageUpdateListener* listener)
    {
        std::lock_guard<std::mutex> lock(mutex_);

        auto callback = callbacksInFlight_.find(listener);
        if (callback != callbacksInFlight_.end()) {
            if (callback->second <= 1) {
                callbacksInFlight_.erase(callback);
                inactive_.notify_all();
            } else {
                --callback->second;
            }
        }
    }

    void
    processQueuedJobs_()
    {
        steep::setWorkerPriority(steep::WorkerPriority::Background);
#ifdef _OPENMP
        // Thumbnail concurrency comes from this pool; nested OpenMP teams
        // oversubscribe the CPU and remain allocated for the whole session.
        omp_set_num_threads(1);
#endif

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (queuedWorkers_ > 0) {
                --queuedWorkers_;
            }

            // nothing to do; could be jobs have been removed. While paused,
            // visible cells are still worth filling — anything else waits.
            if ( jobs_.empty() || (visibleOnlyLocked_() && foregroundJobCount_ == 0) ) {
                DEBUG("processing: nothing to do (%d)", jobs_.empty());
                notifyInactiveLocked_();
                return;
            }

            ++active_;
        }

        bool activeSlotReleased = false;
        while (true) {
            Job j;
            Thumbnail* thm = nullptr;
            std::pair<hidpi::LogicalSize, int> size_and_scale;

            {
                std::lock_guard<std::mutex> lock(mutex_);

                const bool visibleOnly = visibleOnlyLocked_();

                if (visibleOnly && foregroundJobCount_ == 0) {
                    break;
                }

                const int limit =
                    visibleOnly
                        ? std::min(kPausedVisibleWorkers, maxThreadCount_)
                        : workerLimitLocked_();

                // Once visible work drains, release excess workers so later
                // visible requests still have pool capacity available.
                if (static_cast<int>(active_.load(std::memory_order_relaxed)) > limit) {
                    --active_;
                    activeSlotReleased = true;
                    break;
                }

                if (!takeNextJobLocked_(j, thm, size_and_scale)) {
                    break;
                }
            }

            steep::setWorkerPriority(j.foreground_ ? steep::WorkerPriority::Normal
                                                    : steep::WorkerPriority::Background);

            // Process using copied data; no more access to j.tbe_.
            double scale = 1.0;
            rtengine::IImage8* img = nullptr;
            hidpi::LogicalSize logical = size_and_scale.first;
            int device_scale = size_and_scale.second;
            int preview_height = logical.scaleToDevice(device_scale).height;
            rtengine::procparams::CropParams crop;

            if ( j.upgrade_ ) {
                if ( thm->isQuick() || j.force_upgrade_ ) {
                    img = thm->upgradeThumbImage(preview_height, scale, j.force_upgrade_, &crop, j.cache_pixbuf_);
                }
            } else {
                img = thm->processThumbImage(preview_height, scale, &crop, j.cache_pixbuf_);
            }

            CallbackLease callback(*this, j.listener_);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                callback.active_ = beginCallbackLocked_(j.listener_, j.seq_);
            }

            if (callback.active_) {
                if (img) {
                    DEBUG("pushing image %s", thm->getFileName().c_str());
                    ThumbImageUpdateListener::ImageUpdate update(img, logical, device_scale, scale, crop);
                    j.listener_->updateImage(update);
                } else {
                    j.listener_->updateImageFailed(logical, device_scale, j.upgrade_);
                }
            } else {
                // Listener was removed; discard result, don't callback.
                delete img;
            }

            // Release our reference to the thumbnail.
            thm->decreaseRef();
            if (j.jpeg_ || j.upgrade_) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (j.jpeg_) {
                    --activeJpegJobs_;
                }
                if (j.upgrade_) {
                    --activeUpgradeJobs_;
                    if (j.seek_) {
                        --activeSeekUpgradeJobs_;
                    }
                }
            }
        }

        if (!activeSlotReleased) {
            --active_;
        }

        int workersToPush = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!jobs_.empty()) {
                workersToPush = scheduleWorkersLocked_();
            }
            notifyInactiveLocked_();
        }

        pushWorkers_(workersToPush);
    }

};

// The project builds as C++14, where a static constexpr member still needs a
// definition once it is odr-used -- and binding it to a reference counts, which
// is exactly what std::min and std::max do with these. Release links anyway
// because the optimiser folds the constant in and never emits a load; Debug
// does not, so the Debug half of the CI matrix failed to link without these.
constexpr int ThumbImageUpdater::Impl::kMaxConcurrentBackgroundJpegJobs;
constexpr int ThumbImageUpdater::Impl::kForegroundWorkerReserve;
constexpr int ThumbImageUpdater::Impl::kPausedVisibleWorkers;
constexpr int ThumbImageUpdater::Impl::kMaxSeekPenaltyUpgradeJobs;
constexpr int ThumbImageUpdater::Impl::kUpgradeForegroundQuietMs;
constexpr int ThumbImageUpdater::Impl::kUpgradeRetryMinMs;

ThumbImageUpdater*
ThumbImageUpdater::getInstance()
{
    static ThumbImageUpdater instance_;
    return &instance_;
}

ThumbImageUpdater::ThumbImageUpdater():
    impl_(new Impl())
{
}

ThumbImageUpdater::~ThumbImageUpdater() {
    delete impl_;
}

void ThumbImageUpdater::add(ThumbBrowserEntryBase* tbe, bool* priority, bool upgrade, bool forceUpgrade, ThumbImageUpdateListener* l)
{
    // nobody listening?
    if ( l == nullptr ) {
        return;
    }

    int workersToPush = 0;

    {
        std::lock_guard<std::mutex> lock(impl_->mutex_);

        if (!impl_->addJobLocked_(Impl::Job(tbe, priority, upgrade, forceUpgrade, tbe->shouldCacheRenderedThumbnailPixbuf(), l))) {
            return;
        }

        workersToPush = impl_->scheduleWorkersLocked_();
    }

    if (workersToPush > 0) {
        DEBUG("adding %d run request(s) for %s", workersToPush, tbe->shortname.c_str());
        impl_->pushWorkers_(workersToPush);
    }
}

void ThumbImageUpdater::addBatch(const std::vector<Request>& requests)
{
    if (requests.empty()) {
        return;
    }

    int workersToPush = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex_);

        impl_->jobIndex_.reserve(impl_->jobIndex_.size() + requests.size());

        bool inserted = false;
        for (const auto& request : requests) {
            if (request.listener == nullptr || request.tbe == nullptr) {
                continue;
            }
            inserted = impl_->addJobLocked_(Impl::Job(
                request.tbe,
                request.priority,
                request.upgrade,
                request.forceUpgrade,
                request.cachePixbuf,
                request.listener)) || inserted;
        }

        if (inserted) {
            workersToPush = impl_->scheduleWorkersLocked_();
        }
    }

    if (workersToPush > 0) {
        impl_->pushWorkers_(workersToPush);
    }
}

void ThumbImageUpdater::prioritiesChanged()
{
    int workersToPush = 0;

    {
        std::lock_guard<std::mutex> lock(impl_->mutex_);
        impl_->priorityScanNeeded_ = true;
        impl_->recountForegroundJobsLocked_();
        workersToPush = impl_->scheduleWorkersLocked_();
    }

    if (workersToPush > 0) {
        impl_->pushWorkers_(workersToPush);
    }
}

void ThumbImageUpdater::pause()
{
    impl_->pauseDepth_.fetch_add(1, std::memory_order_acq_rel);
}

void ThumbImageUpdater::resume()
{
    unsigned depth = impl_->pauseDepth_.load(std::memory_order_acquire);
    while (depth > 0) {
        if (impl_->pauseDepth_.compare_exchange_weak(
                depth,
                depth - 1,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            if (depth > 1) {
                return;
            }
            break;
        }
    }

    int workersToPush = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex_);
        workersToPush = impl_->scheduleWorkersLocked_();
    }

    if (workersToPush > 0) {
        impl_->pushWorkers_(workersToPush);
    }
}

void ThumbImageUpdater::removeJobs(ThumbImageUpdateListener* listener)
{
    DEBUG("removeJobs(%p)", listener);

    std::unique_lock<std::mutex> lock(impl_->mutex_);

    for( Impl::JobList::iterator i(impl_->jobs_.begin()); i != impl_->jobs_.end(); ) {
        if (i->listener_ == listener) {
            DEBUG("erasing specific job");
            i = impl_->eraseJobLocked_(i);
        } else {
            ++i;
        }
    }

    // Mark listener as cancelled so any in-flight jobs skip the callback
    // instead of delivering to a deleted object.
    impl_->cancelled_[listener] = impl_->jobSeq_;
    impl_->notifyInactiveLocked_();
    impl_->inactive_.wait(lock, [this, listener]() {
        return impl_->callbacksInFlight_.find(listener) == impl_->callbacksInFlight_.end();
    });
}

void ThumbImageUpdater::removeAllJobs()
{
    DEBUG("stop");

    std::lock_guard<std::mutex> lock(impl_->mutex_);
    impl_->jobs_.clear();
    impl_->jobIndex_.clear();
    impl_->priorityScanHint_ = impl_->jobs_.end();
    impl_->firstCachePixbuf_ = impl_->jobs_.end();
    impl_->firstCachedNonUpgrade_ = impl_->jobs_.end();
    impl_->firstNonUpgrade_ = impl_->jobs_.end();
    impl_->nonUpgradeJobs_ = 0;
    impl_->foregroundJobCount_ = 0;
    impl_->priorityScanNeeded_ = false;
    // Don't wait for active jobs — they will finish naturally and their
    // results will be harmlessly delivered to entries pending deletion.
}

