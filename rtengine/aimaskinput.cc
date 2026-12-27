/*
 *  This file is part of RawTherapee.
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
#include "aimaskinput.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <map>
#include <utility>
#include <vector>

#ifdef _OPENMP
#include <omp.h>
#endif

#include "aiidlereaper.h"
#include "aimaskcache.h"
#include "aisegmentation.h"
#include "partnerdepthstore.h"
#include "colortemp.h"
#include "edittrace.h"
#include "iccstore.h"
#include "iimage.h"
#include "imagedimensions.h"
#include "imagefloat.h"
#include "imagesource.h"
#include "improcfun.h"
#include "procparams.h"

namespace rtengine
{

namespace
{

class Fnv
{
public:
    void add(const void* data, std::size_t size)
    {
        const unsigned char* bytes = static_cast<const unsigned char*>(data);
        for (std::size_t i = 0; i < size; ++i) {
            hash_ = (hash_ ^ bytes[i]) * 1099511628211ULL;
        }
    }
    template<typename T>
    void value(const T& v)
    {
        add(&v, sizeof(v));
    }
    void text(const Glib::ustring& s)
    {
        add(s.raw().data(), s.raw().size());
        value(s.raw().size());
    }
    template<typename T>
    void list(const std::vector<T>& v)
    {
        value(v.size());
        if (!v.empty()) {
            add(v.data(), v.size() * sizeof(T));
        }
    }
    std::uint64_t get() const
    {
        return hash_;
    }

private:
    std::uint64_t hash_ = 14695981039346656037ULL;
};

}

std::uint64_t aiMaskGeometryKey(const procparams::ProcParams& params)
{
    Fnv h;
    // Earlier cache entries could come from a fast preview demosaic.
    // Keep that input generation separate, including in the disk cache.
    // 5: class maps that line up with the picture (see AISegmentationEngine)
    // and follow its colour edges (see snapToColour in AIMaskCache).
    h.value(std::uint32_t(5));
    // Preserve the disk key for ordinary single-frame defaults. Dimensions
    // alone cannot distinguish equal-sized frames or a shifted RAW border.
    if (params.raw.bayersensor.imageNum != 0 || params.raw.bayersensor.border != 4
            || params.raw.xtranssensor.border != 7) {
        h.value(params.raw.bayersensor.imageNum);
        h.value(params.raw.bayersensor.border);
        h.value(params.raw.xtranssensor.border);
    }
    h.text(params.icm.workingProfile);
    h.value(params.coarse.rotate);
    h.value(params.coarse.hflip);
    h.value(params.coarse.vflip);
    h.value(params.rotate.degree);
    h.value(params.distortion.amount);
    h.value(params.distortion.defish);
    h.value(params.distortion.focal_length);
    const auto& p = params.perspective;
    h.text(p.method);
    h.value(p.render);
    for (double v : {p.horizontal, p.vertical, p.camera_crop_factor, p.camera_focal_length, p.camera_pitch,
                     p.camera_roll, p.camera_shift_horiz, p.camera_shift_vert, p.camera_yaw, p.projection_pitch,
                     p.projection_rotate, p.projection_shift_horiz, p.projection_shift_vert, p.projection_yaw}) {
        h.value(v);
    }
    h.value(p.mesh_grid_size);
    h.list(p.mesh_offsets_x);
    h.list(p.mesh_offsets_y);
    const auto& l = params.lensProf;
    h.value(l.lcMode);
    h.text(l.lcpFile);
    h.value(l.useDist);
    h.text(l.lfCameraMake);
    h.text(l.lfCameraModel);
    h.text(l.lfLens);
    h.text(params.commonTrans.method);
    h.value(params.commonTrans.autofill);
    h.value(params.commonTrans.scale);
    h.value(params.commonTrans.scale_horizontally);
    h.value(params.commonTrans.scale_vertically);
    return h.get();
}

static int maskInputSkip(int fw, int fh, int maxDim)
{
    // The source only subsamples by whole factors; take the nearest one, so
    // a 6240 px frame gets ~2080 rather than dropping to ~1560.
    return std::max(1, static_cast<int>(std::lround(static_cast<double>(std::max(fw, fh)) / maxDim)));
}

bool restoreArchivedAIMasks(ImageSource* source, const procparams::ProcParams& params, std::uint64_t key)
{
    int fw = 0, fh = 0, w = 0, h = 0;
    source->getFullSize(fw, fh, getCoarseBitMask(params.coarse));
    if (fw <= 0 || fh <= 0) {
        return false;
    }
    source->getSize(PreviewProps(0, 0, fw, fh, maskInputSkip(fw, fh, AI_MASK_INPUT_DIMENSION)), w, h);
    return AIMaskCache::getInstance().restoreArchived(source->getFileName().raw(), w, h, fw, fh,
                                                       params.icm.workingProfile.raw(), key);
}

std::unique_ptr<Imagefloat> buildAIMaskInput(ImageSource* source,
                                             const procparams::ProcParams& params,
                                             const ColorTemp& wb,
                                             int maxDim,
                                             bool multiThread)
{
    if (!source || maxDim < 16) {
        return nullptr;
    }

    const int tr = getCoarseBitMask(params.coarse);
    int fw = 0;
    int fh = 0;
    source->getFullSize(fw, fh, tr);
    if (fw <= 0 || fh <= 0) {
        return nullptr;
    }

    const int skip = maskInputSkip(fw, fh, maxDim);
    const PreviewProps pp(0, 0, fw, fh, skip);
    int w = 0;
    int h = 0;
    source->getSize(pp, w, h);
    if (w <= 0 || h <= 0) {
        return nullptr;
    }

    std::unique_ptr<Imagefloat> image(new Imagefloat(w, h));
    source->getImage(wb, tr, image.get(), pp, params.toneCurve, params.raw);
    source->convertColorSpace(image.get(), params.icm, wb);

    // The same geometry the preview gets (lens, rotation, perspective), so a
    // class map pixel sits where the local adjustment will read it.
    ImProcFunctions ipf(&params, multiThread);
    ipf.setScale(skip);
    if (ipf.needsTransform(fw, fh, source->getRotateDegree(), source->getMetaData())) {
        std::unique_ptr<Imagefloat> transformed(new Imagefloat(w, h));
        ipf.transform(image.get(), transformed.get(), 0, 0, 0, 0, w, h, fw, fh,
                      source->getMetaData(), source->getRotateDegree(), false);
        image = std::move(transformed);
    }

    if (source->isRAW()) {
        // A raw file rendered neutrally is scene-linear with no tone curve:
        // its middle sits a stop or two under a camera JPEG's. Lift it so its
        // median luminance lands where a typical photo's does.
        const TMatrix toXYZ = ICCStore::getInstance()->workingSpaceMatrix(params.icm.workingProfile);
        const float ky[3] = {static_cast<float>(toXYZ[1][0]), static_cast<float>(toXYZ[1][1]), static_cast<float>(toXYZ[1][2])};
        constexpr int bins = 4096;
        std::vector<unsigned> histogram(bins, 0);
        const int step = std::max(1, std::min(w, h) / 256);
        unsigned count = 0;
        for (int y = 0; y < h; y += step) {
            for (int x = 0; x < w; x += step) {
                const float lum = (ky[0] * image->r(y, x) + ky[1] * image->g(y, x) + ky[2] * image->b(y, x)) / 65535.f;
                histogram[std::max(0, std::min(bins - 1, static_cast<int>(lum * bins)))]++;
                ++count;
            }
        }
        unsigned seen = 0;
        int medianBin = 0;
        for (; medianBin < bins - 1 && seen < count / 2; ++medianBin) {
            seen += histogram[medianBin];
        }
        const float median = (medianBin + 0.5f) / bins;
        const float gain = std::max(0.5f, std::min(16.f, 0.18f / std::max(median, 1e-4f)));
        if (std::fabs(gain - 1.f) > 0.05f) {
#ifdef _OPENMP
            #pragma omp parallel for if(multiThread)
#endif
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    image->r(y, x) *= gain;
                    image->g(y, x) *= gain;
                    image->b(y, x) *= gain;
                }
            }
        }
    }

    if (std::getenv("STEEP_TRACE_MASK_INPUT")) {
        Fnv hash;
        for (int y = 0; y < h; ++y) {
            hash.add(image->r.ptrs[y], w * sizeof(float));
            hash.add(image->g.ptrs[y], w * sizeof(float));
            hash.add(image->b.ptrs[y], w * sizeof(float));
        }
        std::fprintf(stderr, "[aiMask] input=%dx%d hash=%016llx\n", w, h,
                     static_cast<unsigned long long>(hash.get()));
    }
    return image;
}

bool aiMasksNeedDepth(const procparams::ProcParams& params)
{
    if (!params.locallab.enabled) {
        return false;
    }
    for (const auto& spot : params.locallab.spots) {
        if (spot.useAIMask
                && (spot.aiMaskClass == static_cast<int>(AISegClass::FOREGROUND_DEPTH)
                    || spot.aiMaskClass == static_cast<int>(AISegClass::BACKGROUND_DEPTH))) {
            return true;
        }
    }
    return false;
}

namespace
{

// Splits the near and far depth classes out of the scene depth of the same
// frame the class maps came from, so the split lines up with them.
void computeDepthClasses(const std::string& imageId, std::uint64_t key, const Imagefloat& input,
                         int fullW, int fullH, const Glib::ustring& workingProfile)
{
    AIMaskCache& cache = AIMaskCache::getInstance();
    if (!cache.hasCachedMasks(imageId, key) || cache.hasDepthClasses(imageId, key)) {
        return;
    }
    const auto depth = PartnerDepthStore::getInstance().getSceneDepth(imageId, input, fullW, fullH, workingProfile);
    if (depth && depth->valid()) {
        cache.setDepthClasses(imageId, key, *depth);
    }
}

}

bool ensureAIMasks(ImageSource* source, const procparams::ProcParams& params,
                   const ColorTemp& wb, bool multiThread, bool needDepth)
{
    if (!source || !getAISegmentationEngine().isInitialized()) {
        return false;
    }

    const std::string imageId = source->getFileName().raw();
    const std::uint64_t key = aiMaskGeometryKey(params);
    AIMaskCache& cache = AIMaskCache::getInstance();
    // A warm editor cache may refer to a different working profile or an
    // earlier model generation, even when the geometry key is unchanged.
    const bool haveMasks = bool(cache.pinForExport(imageId, key, params.icm.workingProfile.raw(), false));
    if (haveMasks && (!needDepth || cache.hasDepthClasses(imageId, key))) {
        return true;
    }

    const std::unique_ptr<Imagefloat> input = buildAIMaskInput(source, params, wb, AI_MASK_INPUT_DIMENSION, multiThread);
    if (!input) {
        return false;
    }

    int fullW = 0;
    int fullH = 0;
    source->getFullSize(fullW, fullH, getCoarseBitMask(params.coarse));
    if (!haveMasks) {
        cache.computeMasks(imageId, input->r.ptrs, input->g.ptrs, input->b.ptrs,
                           input->getWidth(), input->getHeight(), fullW, fullH,
                           params.icm.workingProfile.raw(), multiThread, key);
    }
    if (needDepth) {
        computeDepthClasses(imageId, key, *input, fullW, fullH, params.icm.workingProfile);
    }
    return cache.hasCachedMasks(imageId, key) && (!needDepth || cache.hasDepthClasses(imageId, key));
}

namespace
{

// The one thread the editor's AI mask analysis runs on (see requestAIMasks).
// It holds at most one job waiting: a newer photo replaces an older one that
// has not started, since nobody is looking at that photo any more.
class AIMaskWorker
{
public:
    struct Job
    {
        std::string imageId;
        std::uint64_t key = 0;
        std::string workingProfile;
        std::unique_ptr<Imagefloat> input;
        int fullW = 0;
        int fullH = 0;
        bool multiThread = true;
        bool needDepth = false;
    };

    static AIMaskWorker& instance()
    {
        // Never destroyed: the thread is detached and may be mid-inference
        // when static destructors run at exit.
        static AIMaskWorker* const worker = new AIMaskWorker();
        return *worker;
    }

    bool failed(const std::string& imageId, std::uint64_t key)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return !failedId_.empty() && failedId_ == imageId && failedKey_ == key;
    }

    // Registers the callback when this photo is queued or computing, in the
    // same lock the worker takes to collect callbacks, so it cannot miss one.
    bool attachIfBusy(const std::string& imageId, std::uint64_t key, bool needDepth,
                      const void* owner, std::function<void()>& onReady)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool queued = queued_ && queued_->imageId == imageId && queued_->key == key;
        // A running job that will not estimate depth cannot answer a depth
        // request: the caller queues one more (its maps step is a cache hit).
        const bool running = running_ && runningId_ == imageId && runningKey_ == key
                             && (!needDepth || runningNeedDepth_);
        if (!queued && !running) {
            return false;
        }
        if (queued && needDepth) {
            queued_->needDepth = true;
        }
        addWaiterLocked(imageId, key, owner, onReady);
        return true;
    }

    bool runningOther(const std::string& imageId, std::uint64_t key)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return running_ && (runningId_ != imageId || runningKey_ != key);
    }

    void submit(std::unique_ptr<Job> job, const void* owner, std::function<void()>& onReady)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queued_) {
            // Replaced before it started: its callbacks would only start a
            // pass for a photo that is no longer coming.
            const std::string id = queued_->imageId;
            const std::uint64_t key = queued_->key;
            waiters_.erase(std::remove_if(waiters_.begin(), waiters_.end(),
                                          [&](const Waiter& w) { return w.imageId == id && w.key == key; }),
                           waiters_.end());
        }
        addWaiterLocked(job->imageId, job->key, owner, onReady);
        // Whatever was waiting to be retried is replaced by what the editor
        // asks for now (the same photo again starts a fresh attempt).
        retry_.reset();
        retryWaiters_.clear();
        queued_ = std::move(job);
        if (!started_) {
            started_ = true;
            std::thread([this]() { run(); }).detach();
        }
        ready_.notify_one();
    }

    void forget(const void* owner)
    {
        std::lock_guard<std::mutex> fire(fireMutex_);
        std::lock_guard<std::mutex> lock(mutex_);
        waiters_.erase(std::remove_if(waiters_.begin(), waiters_.end(),
                                      [owner](const Waiter& w) { return w.owner == owner; }),
                       waiters_.end());
        retryWaiters_.erase(std::remove_if(retryWaiters_.begin(), retryWaiters_.end(),
                                           [owner](const Waiter& w) { return w.owner == owner; }),
                            retryWaiters_.end());
        if (retryWaiters_.empty()) {
            retry_.reset();    // nobody left to show it to
        }
    }

private:
    struct Waiter
    {
        const void* owner;
        std::string imageId;
        std::uint64_t key;
        std::function<void()> onReady;
    };

    AIMaskWorker() = default;

    void addWaiterLocked(const std::string& imageId, std::uint64_t key,
                         const void* owner, std::function<void()>& onReady)
    {
        if (!onReady) {
            return;
        }
        for (Waiter& w : waiters_) {
            if (w.owner == owner && w.imageId == imageId && w.key == key) {
                w.onReady = std::move(onReady);
                return;
            }
        }
        waiters_.push_back({owner, imageId, key, std::move(onReady)});
    }

    void run()
    {
#ifdef _OPENMP
        // This thread lives as long as the process and so does its OpenMP
        // team; the models bring their own thread pools, so four is plenty
        // for the resampling around them.
        omp_set_num_threads(4);
#endif
        while (true) {
            std::unique_ptr<Job> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                while (!queued_) {
                    if (!retry_) {
                        ready_.wait(lock);
                        continue;
                    }
                    // A photo whose analysis failed (usually memory) is tried
                    // again on its own once the cool-down passes, unless a
                    // newer request took the worker first.
                    if (ready_.wait_until(lock, retryAt_) == std::cv_status::timeout && !queued_ && retry_) {
                        queued_ = std::move(retry_);
                        for (Waiter& w : retryWaiters_) {
                            waiters_.push_back(std::move(w));
                        }
                        retryWaiters_.clear();
                        failedId_.clear();
                        retryingNow_ = true;
                    }
                }
                job = std::move(queued_);
                running_ = true;
                runningId_ = job->imageId;
                runningKey_ = job->key;
                runningNeedDepth_ = job->needDepth;
            }

            const long long startUs = edittrace::enabled() ? edittrace::nowUs() : 0;
            AIMaskCache& cache = AIMaskCache::getInstance();
            bool retrying = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                retrying = retryingNow_;
                retryingNow_ = false;
            }
            if (retrying) {
                std::fprintf(stderr, "AI Masking: retrying the analysis that failed for %s\n", job->imageId.c_str());
                if (cache.restoreOrBeginPending(job->imageId, job->input->getWidth(), job->input->getHeight(),
                                                job->fullW, job->fullH, job->workingProfile, job->key, false)) {
                    // Restored from the archive meanwhile: nothing to compute.
                }
            }
            // A failed analysis is usually memory -- another program holding
            // the GPU for a moment. Free the models and try again a little
            // later, unless the editor has moved on to another photo.
            constexpr int kRetries = 2;
            for (int attempt = 0;; ++attempt) {
                // An exception escaping this detached thread aborts the whole
                // app (seen 2026-11-23: bad_alloc from an array2D in
                // computeMasks). Treat it as a failed attempt instead, so the
                // free-models-and-retry path below handles it.
                try {
                    cache.computeMasks(job->imageId, job->input->r.ptrs, job->input->g.ptrs, job->input->b.ptrs,
                                       job->input->getWidth(), job->input->getHeight(), job->fullW, job->fullH,
                                       job->workingProfile, job->multiThread, job->key,
                                       job->needDepth && !retrying && attempt == 0);
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "AI Masking: analysis threw: %s\n", e.what());
                } catch (...) {
                    std::fprintf(stderr, "AI Masking: analysis threw an unknown exception\n");
                }
                if (cache.hasCachedMasks(job->imageId, job->key) || !cache.isPending(job->imageId, job->key)
                        || attempt == kRetries) {
                    break;
                }
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (queued_) {
                        break;
                    }
                }
                std::fprintf(stderr, "AI Masking: analysis failed; freeing models, retry %d of %d\n",
                             attempt + 1, kRetries);
                AIIdleReaper::releaseNow();
                std::this_thread::sleep_for(std::chrono::seconds(2 * (attempt + 1)));
            }
            if (job->needDepth && cache.hasCachedMasks(job->imageId, job->key)) {
                try {
                    computeDepthClasses(job->imageId, job->key, *job->input, job->fullW, job->fullH,
                                        job->workingProfile);
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "AI Masking: depth estimation threw: %s\n", e.what());
                } catch (...) {
                    std::fprintf(stderr, "AI Masking: depth estimation threw an unknown exception\n");
                }
            }
            const bool ready = cache.hasCachedMasks(job->imageId, job->key);
            // Not ready and still the photo the cache waits for: the models
            // produced nothing. Superseded (another photo took the cache) is
            // not a failure; the next pass asks again.
            const bool failedNow = !ready && cache.isPending(job->imageId, job->key);
            if (failedNow) {
                cache.clearPending(job->imageId, job->key);
            }
            // Up to three slow retries per photo (15 s, 30 s, 45 s): enough
            // for a game or another app to let go of the memory, without
            // hammering a machine that really cannot fit the models.
            constexpr int kSlowRetries = 3;
            bool scheduleRetry = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const std::string retryKey = job->imageId + "#" + std::to_string(job->key);
                if (ready) {
                    slowRetryCount_.erase(retryKey);
                } else if (failedNow && !queued_ && slowRetryCount_[retryKey] < kSlowRetries) {
                    const int n = ++slowRetryCount_[retryKey];
                    retryAt_ = std::chrono::steady_clock::now() + std::chrono::seconds(15 * n);
                    scheduleRetry = true;
                    std::fprintf(stderr, "AI Masking: analysis failed for %s; trying again in %d s (%d of %d)\n",
                                 job->imageId.c_str(), 15 * n, n, kSlowRetries);
                }
            }
            if (!scheduleRetry) {
                job->input.reset();
            }
            if (edittrace::enabled()) {
                edittrace::logf("[aiMask] worker %s img=%s %.0fms",
                                ready ? "ready" : failedNow ? "failed" : "superseded",
                                job->imageId.c_str(), (edittrace::nowUs() - startUs) / 1000.0);
            }

            std::lock_guard<std::mutex> fire(fireMutex_);
            std::vector<std::function<void()>> callbacks;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                running_ = false;
                if (failedNow) {
                    failedId_ = job->imageId;
                    failedKey_ = job->key;
                } else if (ready && failedId_ == job->imageId) {
                    failedId_.clear();
                }
                retryWaiters_.clear();
                for (auto it = waiters_.begin(); it != waiters_.end();) {
                    if (it->imageId == job->imageId && it->key == job->key) {
                        if (scheduleRetry) {
                            retryWaiters_.push_back(*it);
                        }
                        callbacks.push_back(std::move(it->onReady));
                        it = waiters_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            // Under fireMutex_ only: forget() waits here, so an owner that
            // has returned from it is never called back.
            for (const auto& callback : callbacks) {
                callback();
            }
            if (scheduleRetry) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!queued_) {
                    retry_ = std::move(job);
                } else {
                    retryWaiters_.clear();
                }
            }
        }
    }

    std::mutex mutex_;
    std::mutex fireMutex_;
    std::condition_variable ready_;
    std::unique_ptr<Job> queued_;
    bool started_ = false;
    bool running_ = false;
    std::string runningId_;
    std::uint64_t runningKey_ = 0;
    bool runningNeedDepth_ = false;
    std::vector<Waiter> waiters_;
    std::string failedId_;
    std::uint64_t failedKey_ = 0;
    // A failed photo waiting for its slow retry, and who to tell when it runs.
    std::unique_ptr<Job> retry_;
    std::vector<Waiter> retryWaiters_;
    std::chrono::steady_clock::time_point retryAt_;
    bool retryingNow_ = false;
    std::map<std::string, int> slowRetryCount_;
};

}

AIMaskRequest requestAIMasks(ImageSource* source, const procparams::ProcParams& params,
                             const ColorTemp& wb, bool multiThread,
                             const void* owner, std::function<void()> onReady, bool needDepth)
{
    if (!source || !getAISegmentationEngine().isInitialized()) {
        return AIMaskRequest::UNAVAILABLE;
    }

    const std::string imageId = source->getFileName().raw();
    const std::uint64_t key = aiMaskGeometryKey(params);
    AIMaskCache& cache = AIMaskCache::getInstance();
    const bool haveMasks = cache.hasCachedMasks(imageId, key)
        || restoreArchivedAIMasks(source, params, key);
    if (haveMasks && (!needDepth || cache.hasDepthClasses(imageId, key))) {
        return AIMaskRequest::READY;
    }

    AIMaskWorker& worker = AIMaskWorker::instance();
    if (worker.failed(imageId, key)) {
        return haveMasks ? AIMaskRequest::READY : AIMaskRequest::UNAVAILABLE;
    }
    if (worker.attachIfBusy(imageId, key, needDepth, owner, onReady)) {
        return AIMaskRequest::PENDING;
    }

    const long long startUs = edittrace::enabled() ? edittrace::nowUs() : 0;
    std::unique_ptr<Imagefloat> input = buildAIMaskInput(source, params, wb, AI_MASK_INPUT_DIMENSION, multiThread);
    if (!input) {
        return AIMaskRequest::UNAVAILABLE;
    }

    std::unique_ptr<AIMaskWorker::Job> job(new AIMaskWorker::Job());
    source->getFullSize(job->fullW, job->fullH, getCoarseBitMask(params.coarse));
    job->workingProfile = params.icm.workingProfile.raw();
    // With the maps already in, only the depth step is left: the job's maps
    // step is then a cache hit.
    if (!haveMasks
            && cache.restoreOrBeginPending(imageId, input->getWidth(), input->getHeight(),
                                           job->fullW, job->fullH, job->workingProfile, key,
                                           worker.runningOther(imageId, key))
            && (!needDepth || cache.hasDepthClasses(imageId, key))) {
        return AIMaskRequest::READY;
    }

    if (edittrace::enabled()) {
        edittrace::logf("[aiMask] queued img=%s input=%dx%d build=%.0fms",
                        imageId.c_str(), input->getWidth(), input->getHeight(),
                        (edittrace::nowUs() - startUs) / 1000.0);
    }
    job->imageId = imageId;
    job->key = key;
    job->input = std::move(input);
    job->multiThread = multiThread;
    job->needDepth = needDepth;
    worker.submit(std::move(job), owner, onReady);
    return AIMaskRequest::PENDING;
}

void cancelAIMaskRequests(const void* owner)
{
    AIMaskWorker::instance().forget(owner);
}

namespace
{

// The editor's scene depth for tools that need the map and nothing else
// (Lens Blur). Its own persistent thread, for the reason AIMaskWorker has
// one; PartnerDepthStore serialises the two on the model.
class SceneDepthWorker
{
public:
    struct Job
    {
        std::string imageId;
        std::uint64_t key = 0;
        Glib::ustring workingProfile;
        std::unique_ptr<Imagefloat> input;
        int fullW = 0;
        int fullH = 0;
        bool findSubject = false;
    };

    static SceneDepthWorker& instance()
    {
        static SceneDepthWorker* const worker = new SceneDepthWorker();
        return *worker;
    }

    std::shared_ptr<const PartnerDepth> preview(const std::string& imageId, std::uint64_t key,
                                                int fullW, int fullH)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return running_ && partial_ && runningId_ == imageId && runningKey_ == key
            && partial_->fullWidth == fullW && partial_->fullHeight == fullH ? partial_ : nullptr;
    }

    // READY when this photo's map was estimated under this geometry; PENDING
    // (callback attached) while it is queued or running.
    // `haveMap`: the store still holds a map for this frame. It keeps only
    // a few, so one estimated here may have been pushed out by other photos
    // since; that is estimated again, but not more often than every few
    // seconds, so a map that can never be found cannot spin the pipeline.
    // `haveSubject`: that map has had its subject looked for, if one is
    // wanted. Failing that takes a minute's wait, as the model ran out of
    // memory and each try is seconds of work.
    bool known(const std::string& imageId, std::uint64_t key, bool haveMap, bool haveSubject, const void* owner,
               std::function<void(bool)>& onReady, SceneDepthRequest& state)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (doneId_ == imageId && doneKey_ == key) {
            if (doneOk_ && !(haveMap && haveSubject)
                    && std::chrono::steady_clock::now() - doneAt_ > std::chrono::seconds(haveMap ? 60 : 5)) {
                return false;
            }
            state = doneOk_ ? SceneDepthRequest::READY : SceneDepthRequest::UNAVAILABLE;
            return true;
        }
        const bool queued = queued_ && queued_->imageId == imageId && queued_->key == key;
        const bool running = running_ && runningId_ == imageId && runningKey_ == key;
        if (queued || running) {
            addWaiterLocked(imageId, key, owner, onReady);
            state = SceneDepthRequest::PENDING;
            return true;
        }
        return false;
    }

    void markDone(const std::string& imageId, std::uint64_t key, bool ok)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        doneId_ = imageId;
        doneKey_ = key;
        doneOk_ = ok;
        doneAt_ = std::chrono::steady_clock::now();
    }

    void warm()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!queued_ && !running_ && !warmRequested_) {
            warmRequested_ = true;
            wakeLocked();
        }
    }

    void submit(std::unique_ptr<Job> job, const void* owner, std::function<void(bool)>& onReady)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queued_) {
            const std::string id = queued_->imageId;
            const std::uint64_t key = queued_->key;
            waiters_.erase(std::remove_if(waiters_.begin(), waiters_.end(),
                                          [&](const Waiter& w) { return w.imageId == id && w.key == key; }),
                           waiters_.end());
        }
        addWaiterLocked(job->imageId, job->key, owner, onReady);
        queued_ = std::move(job);
        wakeLocked();
    }

    void wakeLocked()
    {
        if (!started_) {
            started_ = true;
            std::thread([this]() { run(); }).detach();
        }
        ready_.notify_one();
    }

    void forget(const void* owner)
    {
        std::lock_guard<std::mutex> fire(fireMutex_);
        std::lock_guard<std::mutex> lock(mutex_);
        waiters_.erase(std::remove_if(waiters_.begin(), waiters_.end(),
                                      [owner](const Waiter& w) { return w.owner == owner; }),
                       waiters_.end());
    }

private:
    struct Waiter
    {
        const void* owner;
        std::string imageId;
        std::uint64_t key;
        std::function<void(bool)> onReady;
    };

    SceneDepthWorker() = default;
    bool warmRequested_ = false;

    std::shared_ptr<const PartnerDepth> partial_;

    void publishBase(const Job& job, std::shared_ptr<const PartnerDepth> base, long long startUs)
    {
        // Use the same cancellation barrier as completion. Keep the waiters
        // registered so the detailed map always replaces this first result.
        std::lock_guard<std::mutex> fire(fireMutex_);
        std::vector<std::function<void(bool)>> callbacks;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& w : waiters_) {
                if (w.imageId == job.imageId && w.key == job.key) {
                    callbacks.push_back(w.onReady);
                }
            }
            partial_ = std::move(base);
        }
        if (edittrace::enabled()) {
            edittrace::logf("[sceneDepth] first map %.1fms", (edittrace::nowUs() - startUs) / 1000.);
        }
        for (const auto& callback : callbacks) {
            callback(true);
        }
    }

    void addWaiterLocked(const std::string& imageId, std::uint64_t key,
                         const void* owner, std::function<void(bool)>& onReady)
    {
        if (!onReady) {
            return;
        }
        for (Waiter& w : waiters_) {
            if (w.owner == owner && w.imageId == imageId && w.key == key) {
                w.onReady = std::move(onReady);
                return;
            }
        }
        waiters_.push_back({owner, imageId, key, std::move(onReady)});
    }

    void run()
    {
#ifdef _OPENMP
        omp_set_num_threads(4);
#endif
        while (true) {
            std::unique_ptr<Job> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                ready_.wait(lock, [this]() { return warmRequested_ || queued_; });
                warmRequested_ = false;
                if (!queued_) {
                    lock.unlock();
                    try {
                        PartnerDepthStore::getInstance().warmSceneModel();
                    } catch (...) {
                        // Optional. A real request still uses the normal
                        // error reporting and out-of-memory retry path.
                        edittrace::logf("[sceneDepth] session preparation skipped");
                    }
                    continue;
                }
                job = std::move(queued_);
                running_ = true;
                runningId_ = job->imageId;
                runningKey_ = job->key;
            }

            const long long startUs = edittrace::enabled() ? edittrace::nowUs() : 0;
            bool ok = false;
            // An exception escaping a detached thread aborts the app.
            try {
                const auto depth = PartnerDepthStore::getInstance().getSceneDepth(
                    job->imageId, *job->input, job->fullW, job->fullH, job->workingProfile,
                    [&](std::shared_ptr<const PartnerDepth> base) {
                        publishBase(*job, std::move(base), startUs);
                    }, job->findSubject);
                ok = depth && depth->valid();
            } catch (const std::exception& e) {
                std::fprintf(stderr, "Scene depth: estimation threw: %s\n", e.what());
            } catch (...) {
                std::fprintf(stderr, "Scene depth: estimation threw an unknown exception\n");
            }
            job->input.reset();
            if (edittrace::enabled()) {
                edittrace::logf("[sceneDepth] worker %s img=%s %.0fms", ok ? "ready" : "failed",
                                job->imageId.c_str(), (edittrace::nowUs() - startUs) / 1000.0);
            }

            std::lock_guard<std::mutex> fire(fireMutex_);
            std::vector<std::function<void(bool)>> callbacks;
            bool hadBase = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                hadBase = bool(partial_);
                partial_.reset();
                running_ = false;
                doneId_ = job->imageId;
                doneKey_ = job->key;
                doneOk_ = ok;
                doneAt_ = std::chrono::steady_clock::now();
                for (auto it = waiters_.begin(); it != waiters_.end();) {
                    if (it->imageId == job->imageId && it->key == job->key) {
                        callbacks.push_back(std::move(it->onReady));
                        it = waiters_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            if (ok || hadBase) {
                for (const auto& callback : callbacks) {
                    callback(false);
                }
            }
        }
    }

    std::mutex mutex_;
    std::mutex fireMutex_;
    std::condition_variable ready_;
    std::unique_ptr<Job> queued_;
    bool started_ = false;
    bool running_ = false;
    std::string runningId_;
    std::uint64_t runningKey_ = 0;
    std::vector<Waiter> waiters_;
    // The last photo estimated here and whether it gave a map. One entry is
    // enough: it only saves rebuilding the input on every pass of the open
    // photo, and PartnerDepthStore keeps the maps themselves.
    std::string doneId_;
    std::uint64_t doneKey_ = 0;
    bool doneOk_ = false;
    std::chrono::steady_clock::time_point doneAt_;
};

// Everything the depth estimate depends on: the frame's geometry, the
// profile its pixels are in and whether the subject is looked for too.
std::uint64_t sceneDepthKey(const procparams::ProcParams& params, bool findSubject)
{
    std::uint64_t key = aiMaskGeometryKey(params);
    for (const char c : params.icm.workingProfile.raw()) {
        key = (key ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    }
    return findSubject ? (key ^ 1u) * 1099511628211ull : key;
}

}

void warmSceneDepthModel()
{
    if (PartnerDepthStore::getInstance().available() && !std::getenv("STEEP_NO_DEPTH_WARMUP")) {
        SceneDepthWorker::instance().warm();
    }
}

std::shared_ptr<const PartnerDepth> previewSceneDepth(const std::string& imageId,
                       const procparams::ProcParams& params, int fullW, int fullH)
{
    const bool findSubject = ImProcFunctions::lensBlurSceneNeedsSubject(params.lensBlur);
    return SceneDepthWorker::instance().preview(imageId, sceneDepthKey(params, findSubject), fullW, fullH);
}

SceneDepthRequest requestSceneDepth(ImageSource* source, const procparams::ProcParams& params,
                                    const ColorTemp& wb, bool multiThread,
                                    const void* owner, std::function<void(bool)> onReady)
{
    if (!source || !PartnerDepthStore::getInstance().available()) {
        return SceneDepthRequest::UNAVAILABLE;
    }

    const std::string imageId = source->getFileName().raw();
    const bool needSubject = ImProcFunctions::lensBlurSceneNeedsSubject(params.lensBlur);
    SceneDepthWorker& worker = SceneDepthWorker::instance();
    SceneDepthRequest state = SceneDepthRequest::UNAVAILABLE;
    int fullW = 0;
    int fullH = 0;
    source->getFullSize(fullW, fullH, getCoarseBitMask(params.coarse));
    const auto map = PartnerDepthStore::getInstance().peekSceneDepth(imageId, fullW, fullH, params.icm.workingProfile);
    const bool haveMap = bool(map);
    const bool haveSubject = !needSubject || (map && map->subjectResolved);
    // Placing a focus point over a map that has its subject asks for nothing new.
    const bool findSubject = needSubject || (map && map->subjectResolved);
    const std::uint64_t key = sceneDepthKey(params, findSubject);
    if (worker.known(imageId, key, haveMap, haveSubject, owner, onReady, state)) {
        return state;
    }

    std::unique_ptr<Imagefloat> input = buildAIMaskInput(source, params, wb, AI_MASK_INPUT_DIMENSION, multiThread);
    if (!input) {
        return SceneDepthRequest::UNAVAILABLE;
    }

    std::unique_ptr<SceneDepthWorker::Job> job(new SceneDepthWorker::Job());
    job->fullW = fullW;
    job->fullH = fullH;
    job->imageId = imageId;
    job->key = key;
    job->workingProfile = params.icm.workingProfile;
    job->findSubject = findSubject;
    job->input = std::move(input);
    worker.submit(std::move(job), owner, onReady);
    return SceneDepthRequest::PENDING;
}

std::shared_ptr<const PartnerDepth> prepareSceneDepth(ImageSource* source, const procparams::ProcParams& params,
                      const ColorTemp& wb, bool multiThread)
{
    if (!source || !PartnerDepthStore::getInstance().available()) {
        return {};
    }

    const std::unique_ptr<Imagefloat> input = buildAIMaskInput(source, params, wb, AI_MASK_INPUT_DIMENSION, multiThread);
    if (!input) {
        return {};
    }

    int fullW = 0;
    int fullH = 0;
    source->getFullSize(fullW, fullH, getCoarseBitMask(params.coarse));
    const std::string imageId = source->getFileName().raw();
    const bool findSubject = ImProcFunctions::lensBlurSceneNeedsSubject(params.lensBlur);
    const auto depth = PartnerDepthStore::getInstance().getSceneDepth(imageId, *input, fullW, fullH,
                                                                      params.icm.workingProfile, {}, findSubject);
    // Without the subject the export would focus at the Focus depth slider,
    // and not look like the photo in the editor.
    const bool ok = depth && depth->valid() && (depth->subjectResolved || !findSubject);
    SceneDepthWorker::instance().markDone(imageId, sceneDepthKey(params, findSubject), ok);
    return ok ? depth : nullptr;
}

void cancelSceneDepthRequests(const void* owner)
{
    SceneDepthWorker::instance().forget(owner);
}

}
