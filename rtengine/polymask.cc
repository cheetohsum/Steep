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

bool PolyMaskCache::getCached(int spotIndex,
                               const std::vector<int>& points,
                               float feather,
                               int width, int height,
                               array2D<float>& mask)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(entries_.begin(), entries_.end(), [&](const CacheEntry& entry) {
        return entry.spotIndex == spotIndex && entry.width == width && entry.height == height
            && std::abs(entry.feather - feather) <= 0.01f && entry.points == points;
    });
    if (it == entries_.end()) {
        return false;
    }

    entries_.splice(entries_.begin(), entries_, it);
    const auto& entry = entries_.front();

    // Cache hit: copy the mask
    mask(width, height);
#ifdef _OPENMP
    #pragma omp parallel for
#endif
    for (int y = 0; y < height; ++y) {
        std::copy(entry.mask[y], entry.mask[y] + width, mask[y]);
    }
    return true;
}

void PolyMaskCache::store(int spotIndex,
                           const std::vector<int>& points,
                           float feather,
                           int width, int height,
                           const array2D<float>& mask)
{
    std::lock_guard<std::mutex> lock(mutex_);
    // Replace this spot's entry at this size, if any; other sizes stay.
    entries_.remove_if([&](const CacheEntry& entry) {
        return entry.spotIndex == spotIndex && entry.width == width && entry.height == height;
    });
    entries_.emplace_front();
    auto& entry = entries_.front();
    entry.spotIndex = spotIndex;
    entry.points = points;
    entry.feather = feather;
    entry.width = width;
    entry.height = height;
    entry.mask(width, height);
#ifdef _OPENMP
    #pragma omp parallel for
#endif
    for (int y = 0; y < height; ++y) {
        std::copy(mask[y], mask[y] + width, entry.mask[y]);
    }
    while (entries_.size() > kMaxEntries) {
        entries_.pop_back();
    }
}

void PolyMaskCache::clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

} // namespace rtengine
