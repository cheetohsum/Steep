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
 *  along with RawTherapee.  If not, see <http://www.gnu.org/licenses/>.
 */
#include "polymask.h"
#include "rt_math.h"
#include "segmentfield.h"
#include <algorithm>
#include <cmath>
#include <cfloat>
#include <iterator>
#include <vector>

#ifdef _OPENMP
#include <omp.h>
#endif

namespace rtengine {

// Compute scanline intersections for a single row.
// Returns sorted x-intercepts where the polygon boundary crosses scanline y=py.
static void scanlineIntersections(float py,
                                  const std::vector<std::pair<float, float>>& vertices,
                                  std::vector<float>& xIntersections)
{
    xIntersections.clear();
    const int n = static_cast<int>(vertices.size());

    for (int i = 0, j = n - 1; i < n; j = i++) {
        const float yi = vertices[i].second;
        const float yj = vertices[j].second;

        // Edge must cross the scanline (not touch at endpoints to avoid double-counting)
        if ((yi > py) != (yj > py)) {
            const float xi = vertices[i].first;
            const float xj = vertices[j].first;
            const float xHit = xi + (py - yi) / (yj - yi) * (xj - xi);
            xIntersections.push_back(xHit);
        }
    }
    std::sort(xIntersections.begin(), xIntersections.end());
}

void rasterizePolygonMask(
    const std::vector<std::pair<float, float>>& vertices,
    int width, int height,
    float feather,
    array2D<float>& mask)
{
    mask(width, height, ARRAY2D_CLEAR_DATA);

    const int n = static_cast<int>(vertices.size());
    if (n < 3) {
        return;
    }

    // Compute bounding box with feather margin
    float minX = FLT_MAX, minY = FLT_MAX;
    float maxX = -FLT_MAX, maxY = -FLT_MAX;
    for (const auto& v : vertices) {
        minX = std::min(minX, v.first);
        minY = std::min(minY, v.second);
        maxX = std::max(maxX, v.first);
        maxY = std::max(maxY, v.second);
    }

    const int y0 = std::max(0, static_cast<int>(std::floor(minY - feather)));
    const int y1 = std::min(height - 1, static_cast<int>(std::ceil(maxY + feather)));
    const int x0 = std::max(0, static_cast<int>(std::floor(minX - feather)));
    const int x1 = std::min(width - 1, static_cast<int>(std::ceil(maxX + feather)));

    if (feather <= 0.f) {
        // --- Hard edge: scanline fill, no distance computation ---
#ifdef _OPENMP
        #pragma omp parallel
#endif
        {
            std::vector<float> xHits;
#ifdef _OPENMP
            #pragma omp for schedule(dynamic, 16)
#endif
            for (int y = y0; y <= y1; ++y) {
                const float py = static_cast<float>(y) + 0.5f;
                scanlineIntersections(py, vertices, xHits);

                // Fill between pairs of intersections (even-odd rule)
                for (size_t k = 0; k + 1 < xHits.size(); k += 2) {
                    const int xa = std::max(x0, static_cast<int>(std::ceil(xHits[k] - 0.5f)));
                    const int xb = std::min(x1, static_cast<int>(std::floor(xHits[k + 1] - 0.5f)));
                    for (int x = xa; x <= xb; ++x) {
                        mask[y][x] = 1.f;
                    }
                }
            }
        }
        return;
    }

    // --- Feathered edge: two-pass approach ---
    // Pass 1: Scanline fill to determine inside/outside efficiently
    // Pass 2: Apply feathering only near polygon edges

    const float featherInv = 1.f / feather;

    // Tight bounding box of the polygon itself (no feather)
    const int iy0 = std::max(0, static_cast<int>(std::floor(minY)));
    const int iy1 = std::min(height - 1, static_cast<int>(std::ceil(maxY)));

    // Pass 1: Fill interior with 1.0 using scanline
#ifdef _OPENMP
    #pragma omp parallel
#endif
    {
        std::vector<float> xHits;
#ifdef _OPENMP
        #pragma omp for schedule(dynamic, 16)
#endif
        for (int y = iy0; y <= iy1; ++y) {
            const float py = static_cast<float>(y) + 0.5f;
            scanlineIntersections(py, vertices, xHits);

            for (size_t k = 0; k + 1 < xHits.size(); k += 2) {
                const int xa = std::max(x0, static_cast<int>(std::ceil(xHits[k] - 0.5f)));
                const int xb = std::min(x1, static_cast<int>(std::floor(xHits[k + 1] - 0.5f)));
                for (int x = xa; x <= xb; ++x) {
                    mask[y][x] = 1.f;
                }
            }
        }
    }

    // Pass 2: Apply feathering wherever an edge is within reach.
    std::vector<float> outlineX, outlineY;
    for (const auto& v : vertices) {
        outlineX.push_back(v.first);
        outlineY.push_back(v.second);
    }
    if (x1 < x0 || y1 < y0) {
        return;
    }
    const SegmentField outline(outlineX, outlineY, true, feather, y0, y1);

#ifdef _OPENMP
    #pragma omp parallel
#endif
    {
        std::vector<float> distance(x1 - x0 + 4);
#ifdef _OPENMP
        #pragma omp for schedule(dynamic, 16)
#endif
        for (int y = y0; y <= y1; ++y) {
            outline.row(y, x0, x1, distance.data());

            for (int x = x0; x <= x1; ++x) {
                const float dist = distance[x - x0];

                if (dist >= feather) {
                    continue; // Outside feather zone, keep current value
                }

                // From 1 at feather depth inside, through a half on the line,
                // to 0 at feather distance outside.
                float& value = mask[y][x];
                const float ramp = 0.5f + (value > 0.5f ? 0.5f : -0.5f) * dist * featherInv;
                value = ramp * ramp * (3.f - 2.f * ramp);
            }
        }
    }
}

// --- PolyMaskCache implementation ---

PolyMaskCache& PolyMaskCache::getInstance()
{
    static PolyMaskCache instance;
    return instance;
}

PolyMaskCache::Snapshot PolyMaskCache::getOrCreate(const std::vector<int>& points, float feather,
                                                    float scaleX, float scaleY, int width, int height)
{
    if (points.size() < 6 || width <= 0 || height <= 0) {
        return {};
    }
    // The overlay sees its single spot as index zero. Key by all the raster
    // inputs instead, including the source-to-preview scale on each axis.
    const auto findLocked = [&]() -> Snapshot {
        const auto it = std::find_if(entries_.begin(), entries_.end(), [&](const CacheEntry& entry) {
            return entry.width == width && entry.height == height && entry.feather == feather
                && entry.scaleX == scaleX && entry.scaleY == scaleY && entry.points == points;
        });
        if (it == entries_.end()) {
            return {};
        }
        entries_.splice(entries_.begin(), entries_, it);
        return entries_.front().mask;
    };
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto cached = findLocked()) {
            return cached;
        }
    }

    std::vector<std::pair<float, float>> vertices;
    vertices.reserve(points.size() / 2);
    for (std::size_t i = 0; i + 1 < points.size(); i += 2) {
        vertices.emplace_back(static_cast<float>(points[i]) * scaleX,
                              static_cast<float>(points[i + 1]) * scaleY);
    }
    auto mask = std::make_shared<array2D<float>>();
    rasterizePolygonMask(vertices, width, height, feather, *mask);
    const std::size_t bytes = std::size_t(height) * (std::size_t(width) * sizeof(float) + sizeof(float*))
        + points.size() * sizeof(int);
    if (bytes > kMaxBytes) {
        return mask;
    }

    // Only publication and list operations need the lock. A simultaneous
    // render may already have published this geometry while we drew it.
    CacheEntry entry{points, feather, scaleX, scaleY, width, height, bytes, mask};
    std::list<CacheEntry> retired;
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto cached = findLocked()) {
        return cached;
    }
    entries_.push_front(std::move(entry));
    bytes_ += bytes;
    while (entries_.size() > kMaxEntries || bytes_ > kMaxBytes) {
        bytes_ -= entries_.back().bytes;
        retired.splice(retired.end(), entries_, std::prev(entries_.end()));
    }
    return mask;
}

void PolyMaskCache::clear()
{
    std::list<CacheEntry> retired;
    std::lock_guard<std::mutex> lock(mutex_);
    retired.swap(entries_);
    bytes_ = 0;
}

} // namespace rtengine
