/* -*- C++ -*-
 *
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
#include "partnerdepthstore.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <atomic>
#include <stdexcept>
#include <thread>
#include <vector>

#include <glibmm/fileutils.h>
#include <glibmm/miscutils.h>

#include "aiidlereaper.h"
#ifdef RT_AI_MASKING
#include "aisubjectmodel.h"
#endif
#include "cache.h"
#include "color.h"
#include "compositemath.h"
#include "depthestimator.h"
#include "iccstore.h"
#include "imagefloat.h"
#include "partnerimagestore.h"

namespace rtengine
{

namespace
{

// How surely each pixel of the scene frame is subject, 0..1 at the frame's
// size; empty when there is no subject model. `failed` when there is one but
// it could not run.
array2D<float> subjectSaliency(const Imagefloat& source, const Glib::ustring& workingProfile, bool& failed)
{
    array2D<float> saliency;
    failed = false;
#ifdef RT_AI_MASKING
    AISubjectEngine& engine = getAISubjectEngine();

    if (!engine.isInitialized()) {
        engine.waitForDeferredInit();
    }

    if (!engine.isInitialized() && !engine.retryLoad()) {
        failed = engine.loadPending();
        return saliency;
    }

    // The model is given sRGB primaries, as the AI masks give it.
    const int w = source.getWidth();
    const int h = source.getHeight();
    const auto matrix = ICCStore::getInstance()->workingSpaceMatrix(workingProfile);
    Imagefloat srgb(w, h);

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float X, Y, Z;
            Color::rgbxyz(source.r(y, x), source.g(y, x), source.b(y, x), X, Y, Z, matrix);
            Color::xyz2srgb(X, Y, Z, srgb.r(y, x), srgb.g(y, x), srgb.b(y, x));
        }
    }

    array2D<float> map = engine.saliency(srgb.r.ptrs, srgb.g.ptrs, srgb.b.ptrs, w, h, true);

    if (map.getWidth() == w && map.getHeight() == h) {
        saliency(w, h);
        for (int y = 0; y < h; ++y) {
            std::copy(map[y], map[y] + w, saliency[y]);
        }
    } else {
        failed = true;
    }
#else
    (void)source;
    (void)workingProfile;
#endif
    return saliency;
}

// Where the subject is, in the map's depth values. A weighted median, so the
// subject's outline (where the map ramps into the background) and a stray
// bright patch of background carry little weight. -1 without a clear subject
// (under 0.5% of the frame surely subject).
float subjectDepthOf(const PartnerDepth& depth, const array2D<float>& saliency)
{
    const int sw = saliency.getWidth();
    const int sh = saliency.getHeight();

    if (sw < 1 || sh < 1) {
        return -1.f;
    }

    std::vector<std::pair<float, float>> samples;   // depth, weight
    samples.reserve(static_cast<size_t>(depth.width) * depth.height / 4);
    double total = 0.0;
    int sure = 0;

    for (int y = 0; y < depth.height; ++y) {
        const int sy = std::min(sh - 1, static_cast<int>((y + 0.5) * sh / depth.height));

        for (int x = 0; x < depth.width; ++x) {
            const float d = depth.depth[y][x];
            const int sx = std::min(sw - 1, static_cast<int>((x + 0.5) * sw / depth.width));
            const float s = saliency[sy][sx];

            if (d < 0.f || !(s >= 0.5f)) {
                continue;
            }

            // Weight rises from nothing at 0.5 to full at 1: the outline's
            // half-sure pixels count least.
            const float weight = 2.f * (s - 0.5f);
            samples.emplace_back(d, weight);
            total += weight;
            sure += s >= 0.9f;
        }
    }

    if (sure < 0.005 * depth.width * depth.height || total <= 0.0) {
        return -1.f;
    }

    std::sort(samples.begin(), samples.end());
    double run = 0.0;

    for (const auto& sample : samples) {
        run += sample.second;

        if (run >= 0.5 * total) {
            return sample.first;
        }
    }

    return samples.back().first;
}

}

float PartnerDepth::sample(float u, float v) const
{
    if (!valid()) {
        return -1.f;
    }

    const float tu = u * width / std::max(1, fullWidth) - 0.5f;
    const float tv = v * height / std::max(1, fullHeight) - 0.5f;

    int x0 = static_cast<int>(std::floor(tu));
    int y0 = static_cast<int>(std::floor(tv));
    float dx = tu - x0;
    float dy = tv - y0;

    if (x0 < 0) {
        x0 = 0;
        dx = 0.f;
    } else if (x0 > width - 1) {
        x0 = width - 1;
        dx = 0.f;
    }

    if (y0 < 0) {
        y0 = 0;
        dy = 0.f;
    } else if (y0 > height - 1) {
        y0 = height - 1;
        dy = 0.f;
    }

    const int x1 = x0 + 1 < width ? x0 + 1 : width - 1;
    const int y1 = y0 + 1 < height ? y0 + 1 : height - 1;
    const float d00 = depth[y0][x0], d10 = depth[y0][x1], d01 = depth[y1][x0], d11 = depth[y1][x1];

    if (d00 < 0.f || d10 < 0.f || d01 < 0.f || d11 < 0.f) {
        return -1.f;
    }

    return (d00 * (1.f - dx) + d10 * dx) * (1.f - dy) + (d01 * (1.f - dx) + d11 * dx) * dy;
}

bool DepthSelection::operator==(const DepthSelection& other) const
{
    return range == other.range && nearShape == other.nearShape && farShape == other.farShape
           && invert == other.invert;
}

float DepthSelection::weight(float depth) const
{
    return composite::depthWeight(depth, range, nearShape, farShape, invert);
}

namespace
{

// Runs `estimate` with the store's estimator. Out of memory -- often another
// program's, on the GPU it shares -- frees its session and every idle model
// and runs it once more; any other failure (or a second) is logged and gives
// no map, which the next request asks for again.
template<typename Estimate>
std::unique_ptr<Imagefloat> estimateWithRetry(std::unique_ptr<DepthEstimator>& estimator, const char* what,
                                              Estimate estimate)
{
    for (int attempt = 0;; ++attempt) {
        try {
            if (!estimator) {
                estimator.reset(new DepthEstimator());
            }

            return estimate(*estimator);
        } catch (const std::exception& e) {
            if (attempt == 0 && AIIdleReaper::outOfMemory(e.what())) {
                std::fprintf(stderr, "%s: out of memory; freeing models and retrying\n", what);
                estimator.reset();
                AIIdleReaper::releaseNow();
                std::this_thread::sleep_for(std::chrono::milliseconds(750));
                continue;
            }

            std::fprintf(stderr, "%s: %s\n", what, e.what());
            return nullptr;
        }
    }
}

}

struct PartnerDepthStore::Impl {
    std::mutex mutex;                        // the directory, the estimator and its session
    Glib::ustring directory;
    // The estimator mutex can be held for seconds. Preview requests and
    // tool availability checks need only the last published capability.
    std::atomic<bool> haveModel{false};
    std::unique_ptr<DepthEstimator> estimator;
    Cache<Glib::ustring, std::shared_ptr<PartnerDepth>> cache{8};

    // Main-image maps, newest first. The fingerprint tells a re-framed
    // photograph (crop rotation, perspective, lens geometry) from the same
    // frame rendered at another resolution or exposure.
    struct SceneEntry {
        std::string imageId;
        Glib::ustring profile;
        std::array<std::uint64_t, 4> fingerprint;
        std::shared_ptr<PartnerDepth> depth;
    };
    std::mutex sceneMutex;
    std::vector<SceneEntry> scenes;
};

namespace
{

constexpr std::size_t kSceneEntries = 3;
constexpr int kFingerprintBitsTolerated = 40;   // of 256

bool sameShape(const PartnerDepth& depth, int fullWidth, int fullHeight)
{
    if (fullWidth <= 0 || fullHeight <= 0 || depth.fullWidth <= 0 || depth.fullHeight <= 0) {
        return false;
    }

    const double a = double(fullWidth) / fullHeight;
    const double b = double(depth.fullWidth) / depth.fullHeight;
    return std::fabs(a / b - 1.0) < 0.01;
}

// 256-bit difference hash of the frame's luminance on a 17x16 grid: each bit
// says whether a cell is brighter than its right-hand neighbour. Exposure,
// white balance and resolution leave it alone; moving the content does not.
std::array<std::uint64_t, 4> frameFingerprint(const Imagefloat& source)
{
    constexpr int GW = 17;
    constexpr int GH = 16;
    const int w = source.getWidth();
    const int h = source.getHeight();
    std::array<double, GW * GH> sum{};
    std::array<int, GW * GH> count{};
    const int step = std::max(1, std::max(w, h) / 512);

    for (int y = 0; y < h; y += step) {
        const int gy = std::min(GH - 1, y * GH / std::max(1, h));

        for (int x = 0; x < w; x += step) {
            const int gx = std::min(GW - 1, x * GW / std::max(1, w));
            const float v = source.r(y, x) + 2.f * source.g(y, x) + source.b(y, x);

            if (std::isfinite(v)) {
                sum[gy * GW + gx] += v;
                ++count[gy * GW + gx];
            }
        }
    }

    std::array<std::uint64_t, 4> bits{};
    int bit = 0;

    for (int gy = 0; gy < GH; ++gy) {
        for (int gx = 0; gx + 1 < GW; ++gx, ++bit) {
            const double l = sum[gy * GW + gx] / std::max(1, count[gy * GW + gx]);
            const double r = sum[gy * GW + gx + 1] / std::max(1, count[gy * GW + gx + 1]);

            if (l > r) {
                bits[bit / 64] |= std::uint64_t(1) << (bit % 64);
            }
        }
    }

    return bits;
}

int fingerprintDistance(const std::array<std::uint64_t, 4>& a, const std::array<std::uint64_t, 4>& b)
{
    int d = 0;

    for (int i = 0; i < 4; ++i) {
        std::uint64_t v = a[i] ^ b[i];

        while (v) {
            v &= v - 1;
            ++d;
        }
    }

    return d;
}

} // namespace

PartnerDepthStore::PartnerDepthStore() : impl(new Impl)
{
}

PartnerDepthStore::~PartnerDepthStore() = default;

PartnerDepthStore& PartnerDepthStore::getInstance()
{
    static PartnerDepthStore instance;
    return instance;
}

void PartnerDepthStore::setModelDirectory(const Glib::ustring& directory)
{
    std::lock_guard<std::mutex> lock(impl->mutex);
    impl->directory = directory;
    impl->haveModel = !directory.empty()
                      && Glib::file_test(Glib::build_filename(directory, "composite_depth.onnx"), Glib::FILE_TEST_EXISTS);
}

void PartnerDepthStore::warmSceneModel()
{
    std::unique_lock<std::mutex> lock(impl->mutex, std::try_to_lock);
    if (lock.owns_lock() && available() && !impl->estimator) {
        std::unique_ptr<DepthEstimator> estimator(new DepthEstimator());
        estimator->prepare(impl->directory.raw());
        impl->estimator = std::move(estimator);
    }
}

bool PartnerDepthStore::available() const
{
#ifdef RT_AI_MASKING
    return impl->haveModel.load(std::memory_order_relaxed);
#else
    return false;
#endif
}

std::shared_ptr<const PartnerDepth> PartnerDepthStore::peekDepth(const Glib::ustring& path, const Glib::ustring& workingProfile)
{
    if (path.empty()) {
        return nullptr;
    }

    std::shared_ptr<PartnerDepth> result;

    if (impl->cache.get(path + "\n" + workingProfile, result)) {
        return result;
    }

    return nullptr;
}

std::shared_ptr<const PartnerDepth> PartnerDepthStore::getDepth(const Glib::ustring& path, const Glib::ustring& workingProfile)
{
    if (path.empty() || !available()) {
        return nullptr;
    }

    const Glib::ustring key = path + "\n" + workingProfile;
    std::shared_ptr<PartnerDepth> result;

    if (impl->cache.get(key, result)) {
        return result;
    }

    // The preview tier the composite already decoded; the estimator reads a
    // 518 pixel square, so nothing larger would help it.
    auto partner = PartnerImageStore::getInstance().getPartner(path, workingProfile, false);

    if (!partner || !partner->image || partner->fullWidth <= 0 || partner->fullHeight <= 0) {
        return nullptr;
    }

    std::unique_ptr<Imagefloat> map;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);

        if (impl->cache.get(key, result)) {
            return result;
        }

        map = estimateWithRetry(impl->estimator, "Double exposure depth", [&](DepthEstimator& estimator) {
            return estimator.depth(*partner->image, impl->directory.raw(), workingProfile);
        });

        if (!map) {
            return nullptr;
        }
    }

    if (!map || map->getWidth() < 1 || map->getHeight() < 1) {
        return nullptr;
    }

    result = std::make_shared<PartnerDepth>();
    result->width = map->getWidth();
    result->height = map->getHeight();
    result->fullWidth = partner->fullWidth;
    result->fullHeight = partner->fullHeight;
    result->depth(result->width, result->height);

    for (int y = 0; y < result->height; ++y) {
        for (int x = 0; x < result->width; ++x) {
            const float d = map->r(y, x);
            result->depth[y][x] = std::isfinite(d) && d >= 0.f ? std::min(1.f, d / 65535.f) : -1.f;
        }
    }

    impl->cache.insert(key, result);
    return result;
}

std::shared_ptr<const PartnerDepth> PartnerDepthStore::getSceneDepth(const std::string& imageId, const Imagefloat& source,
                                                                     int fullWidth, int fullHeight, const Glib::ustring& workingProfile,
                                                                     const std::function<void(std::shared_ptr<const PartnerDepth>)>& onBase,
                                                                     bool findSubject)
{
    if (imageId.empty() || source.getWidth() < 8 || source.getHeight() < 8 || !available()) {
        return nullptr;
    }

    const auto fingerprint = frameFingerprint(source);

    // Caller holds sceneMutex.
    const auto find = [&]() -> std::shared_ptr<PartnerDepth> {
        for (auto it = impl->scenes.begin(); it != impl->scenes.end(); ++it) {
            if (it->imageId == imageId && it->profile == workingProfile && sameShape(*it->depth, fullWidth, fullHeight)
                    && fingerprintDistance(it->fingerprint, fingerprint) <= kFingerprintBitsTolerated) {
                Impl::SceneEntry entry = *it;
                impl->scenes.erase(it);
                impl->scenes.insert(impl->scenes.begin(), entry);
                return entry.depth;
            }
        }

        return nullptr;
    };

    const auto lookUp = [&]() {
        std::lock_guard<std::mutex> lock(impl->sceneMutex);
        return find();
    };
    auto hit = lookUp();

    if (hit && (hit->subjectResolved || !findSubject)) {
        return hit;
    }

    // Before taking the estimator: the subject model may have to load, and
    // frees other models when memory is short.
    bool subjectFailed = false;
    const array2D<float> saliency = findSubject ? subjectSaliency(source, workingProfile, subjectFailed) : array2D<float>();

    // The same map with its subject filled in. Maps are shared with renders
    // in progress, so it replaces the stored one rather than changing it.
    const auto withSubject = [&](const std::shared_ptr<PartnerDepth>& plain) {
        if (subjectFailed) {
            return plain;
        }
        auto found = std::make_shared<PartnerDepth>(*plain);
        found->subjectDepth = subjectDepthOf(*plain, saliency);
        found->subjectResolved = true;
        std::lock_guard<std::mutex> lock(impl->sceneMutex);
        for (auto& entry : impl->scenes) {
            if (entry.depth == plain) {
                entry.depth = found;
            }
        }
        return found;
    };

    if (hit) {
        return withSubject(hit);
    }

    std::unique_ptr<Imagefloat> map;
    float farRatio = 0.f;
    const auto convert = [&](const Imagefloat& plane) {
        auto result = std::make_shared<PartnerDepth>();
        result->width = plane.getWidth();
        result->height = plane.getHeight();
        result->fullWidth = fullWidth;
        result->fullHeight = fullHeight;
        result->farRatio = farRatio;
        result->depth(result->width, result->height);

        for (int y = 0; y < result->height; ++y) {
            for (int x = 0; x < result->width; ++x) {
                const float d = plane.r(y, x);
                result->depth[y][x] = std::isfinite(d) && d >= 0.f ? std::min(1.f, d / 65535.f) : -1.f;
            }
        }
        if (findSubject && !subjectFailed) {
            result->subjectDepth = subjectDepthOf(*result, saliency);
            result->subjectResolved = true;
        }
        return result;
    };
    std::function<void(const Imagefloat&)> preview;
    if (onBase && !std::getenv("STEEP_NO_DEPTH_PREVIEW")) {
        // Deliver directly to the requesting worker. Only complete tiled
        // results may enter the store shared with masks and export.
        preview = [&](const Imagefloat& plane) { onBase(convert(plane)); };
    }
    // Publish before releasing the estimator. Otherwise a waiting mask or
    // lens job could miss the same map during conversion and repeat all six
    // tiles. Readers of the finished maps only take sceneMutex.
    std::lock_guard<std::mutex> estimating(impl->mutex);
    hit = lookUp();
    if (hit) {
        return hit->subjectResolved || !findSubject ? hit : withSubject(hit);
    }

    map = estimateWithRetry(impl->estimator, "Scene depth", [&](DepthEstimator& estimator) {
        return estimator.detailedDepth(source, impl->directory.raw(), workingProfile, 1024, &farRatio, preview);
    });
    if (!map || map->getWidth() < 1 || map->getHeight() < 1) {
        return nullptr;
    }

    auto result = convert(*map);

    std::lock_guard<std::mutex> lock(impl->sceneMutex);
    impl->scenes.insert(impl->scenes.begin(), Impl::SceneEntry{imageId, workingProfile, fingerprint, result});

    if (impl->scenes.size() > kSceneEntries) {
        impl->scenes.resize(kSceneEntries);
    }

    return result;
}

std::shared_ptr<const PartnerDepth> PartnerDepthStore::peekSceneDepth(const std::string& imageId, int fullWidth, int fullHeight,
                                                                      const Glib::ustring& workingProfile)
{
    if (imageId.empty()) {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(impl->sceneMutex);

    for (const auto& entry : impl->scenes) {
        if (entry.imageId == imageId && entry.profile == workingProfile && sameShape(*entry.depth, fullWidth, fullHeight)) {
            return entry.depth;
        }
    }

    return nullptr;
}

void PartnerDepthStore::trimMemory(int)
{
    std::unique_lock<std::mutex> lock(impl->mutex, std::try_to_lock);
    if (lock.owns_lock() && impl->estimator) {
        impl->estimator.reset();
        std::fprintf(stderr, "Depth: model unloaded to free memory\n");
    }
}

void PartnerDepthStore::clearCache()
{
    impl->cache.clear();
    std::lock_guard<std::mutex> lock(impl->sceneMutex);
    impl->scenes.clear();
}

} // namespace rtengine
