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
#include "bqentryupdater.h"

#include <chrono>
#include <deque>
#include <future>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "backgroundtasks.h"
#include "batchqueueentry.h"
#include "queuepreview.h"
#include "thumbnail.h"
#include "rtengine/iimage.h"
#include "rtengine/utils.h"

struct BatchQueueEntryUpdater::Impl
{
    struct Inputs {
        std::weak_ptr<Thumbnail> thumbnail;
        std::weak_ptr<const rtengine::procparams::ProcParams> params;
        int sourceHeight;
    };
    using Jobs = steep::QueuePreviewJobs<Inputs>;
    using Clock = std::chrono::steady_clock;

    // An entry's export profile and source height are fixed after staging.
    // Reuse the exact engine output for a short burst of zoom/DPI changes.
    // Only the worker touches this FIFO. Retained pixels are bounded even
    // when a queue holds thousands of images, and never pin a Thumbnail.
    struct Source {
        std::shared_ptr<rtengine::IImage8> image;
        Clock::time_point born;
        std::size_t bytes;
    };
    std::unordered_map<Jobs::Id, Source> sources;
    std::deque<Jobs::Id> order;
    std::size_t sourceBytes = 0;

    std::mutex mutex;
    Jobs jobs;
    std::future<void> work;
    std::function<void()> ready;
    bool scheduled = false;
    bool stopping = false;
    bool redrawPosted = false;

    explicit Impl(std::function<void()> notify) : ready(std::move(notify)) {}

    ~Impl()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        if (work.valid()) {
            work.wait();
        }
    }

    void discardOldest()
    {
        sourceBytes -= sources.at(order.front()).bytes;
        sources.erase(order.front());
        order.pop_front();
    }

    std::shared_ptr<rtengine::IImage8> sourceFor(const Jobs::Job& job)
    {
        auto thumbnail = job.inputs.thumbnail.lock();
        auto params = job.inputs.params.lock();
        if (!thumbnail || !params) {
            return {};
        }
        const auto now = Clock::now();
        while (!order.empty() && now - sources.at(order.front()).born > std::chrono::seconds(2)) {
            discardOldest();
        }
        auto it = sources.find(job.id);
        if (it != sources.end()) {
            return it->second.image;
        }

        double scale = 1.0;
        std::shared_ptr<rtengine::IImage8> image(
            thumbnail->processThumbImage(*params, job.inputs.sourceHeight, scale));
        if (!image || !image->getData() || image->getWidth() <= 0 || image->getHeight() <= 0) {
            return {};
        }
        const std::size_t bytes = std::size_t(image->getWidth()) * image->getHeight() * 3;
        constexpr std::size_t budget = 8 * 1024 * 1024;
        if (bytes <= budget) {
            while (sourceBytes + bytes > budget || order.size() >= 64) {
                discardOldest();
            }
            sources.emplace(job.id, Source{image, Clock::now(), bytes});
            order.push_back(job.id);
            sourceBytes += bytes;
        }
        return image;
    }

    steep::QueuePreviewResult render(const Jobs::Job& job)
    {
        const auto image = sourceFor(job);
        if (!image) {
            return {};
        }

        const int sw = image->getWidth();
        const int sh = image->getHeight();
        steep::QueuePreviewResult result;
        // Keep the existing round-to-logical-pixels, then scale ordering.
        result.width = job.target.height * sw / sh;
        const int width = result.width * job.target.scale;
        const int height = job.target.height * job.target.scale;
        if (width <= 0 || height <= 0) {
            return {};
        }
        result.pixels.resize(std::size_t(width) * height * 3);
        if (job.target.interpolation == 0) {
            rtengine::nearestInterp(image->getData(), sw, sh, result.pixels.data(), width, height);
        } else {
            rtengine::bilinearInterp(image->getData(), sw, sh, result.pixels.data(), width, height);
        }
        return result;
    }

    // Called under mutex. Pop only when a lane thread is available so a
    // scroll can reprioritize even the next job. Yield the IO lane after
    // each thumbnail. The idle transition and enqueue share this lock.
    void schedule()
    {
        if (!scheduled && !stopping && jobs.pending()) {
            scheduled = true;
            work = steep::runBackgroundJoinable([this]() { runOne(); });
        }
    }

    void runOne()
    {
        std::unique_lock<std::mutex> lock(mutex);
        if (stopping || !jobs.pending()) {
            scheduled = false;
            return;
        }
        const auto job = jobs.take();
        lock.unlock();
        steep::QueuePreviewResult result;
        try {
            result = render(job);
        } catch (...) {
            // One unreadable image must not strand the rest of the viewport.
        }
        lock.lock();
        scheduled = false;
        if (!stopping && jobs.finish(job, std::move(result)) && !redrawPosted) {
            redrawPosted = true;
            ready();
        }
        schedule();
    }
};

BatchQueueEntryUpdater::BatchQueueEntryUpdater(std::function<void()> ready)
    : impl_(std::make_unique<Impl>(std::move(ready)))
{
}

BatchQueueEntryUpdater::~BatchQueueEntryUpdater() = default;

void BatchQueueEntryUpdater::cancel(const BatchQueueEntry& entry)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->jobs.cancel(entry.previewId_);
}

void BatchQueueEntryUpdater::updateViewport(const std::vector<ThumbBrowserEntryBase*>& visible,
                                             const std::vector<ThumbBrowserEntryBase*>& drawable,
                                             std::size_t first, std::size_t last, int deviceScale)
{
    const int interpolation = App::get().options().thumbInterp;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->redrawPosted = false;
    impl_->jobs.beginViewport();

    const auto visit = [&](ThumbBrowserEntryBase* base, bool isVisible) {
        auto& entry = *static_cast<BatchQueueEntry*>(base);
        if (!entry.previewSource_ || entry.filtered || entry.previewSize.height <= 0) {
            return;
        }

        // The base painter hides pixels when the scales differ. Keep the
        // previous preview drawable until the live scale's render arrives,
        // including a 1 -> 2 -> 1 switch while the 2x job is in flight.
        entry.pendingDeviceScale = entry.preview.empty() ? deviceScale : entry.activeDeviceScale;
        const int height = entry.previewSize.height;
        if (!entry.preview.empty() && entry.activeDeviceScale == deviceScale
                && entry.previewDataLayout.height == height * deviceScale
                && entry.previewInterpolation_ == interpolation) {
            return;
        }

        auto result = impl_->jobs.request(entry.previewId_, {height, deviceScale, interpolation},
                                          {entry.previewSource_, entry.params, entry.origph}, isVisible);
        if (!result.pixels.empty()) {
            MYWRITERLOCK(l, entry.lockRW);
            entry.previewSize.width = result.width;
            entry.pendingDeviceScale = deviceScale;
            entry.activeDeviceScale = deviceScale;
            entry.previewDataLayout = {result.width * deviceScale, height * deviceScale};
            entry.previewInterpolation_ = interpolation;
            entry.preview = std::move(result.pixels);
            entry.bbPreview = nullptr;
        }
    };

    for (auto* entry : visible) {
        visit(entry, true);
    }
    steep::queuePreviewNeighbors(drawable.size(), first, last, visible.size(),
        [&](std::size_t index) { visit(drawable[index], false); });
    impl_->jobs.endViewport();
    impl_->schedule();
}
