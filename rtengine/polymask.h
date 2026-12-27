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
#pragma once

#include <vector>
#include <utility>
#include <mutex>
#include <list>
#include <memory>
#include "array2D.h"

namespace rtengine {

// Rasterize a polygon mask from a list of vertices.
// vertices: polygon vertices as (x,y) pairs in absolute image pixel coordinates
// width, height: output mask dimensions (full image size)
// feather: feather width in pixels (0 = hard edge, up to ~100)
// Returns a float mask: 0.0 = outside, 1.0 = inside, 0..1 = feather zone
void rasterizePolygonMask(
    const std::vector<std::pair<float, float>>& vertices,
    int width, int height,
    float feather,
    array2D<float>& mask
);

// Cache for rasterized polygon masks — avoids re-rasterization when
// vertices, feather, and output resolution haven't changed.
class PolyMaskCache {
public:
    static PolyMaskCache& getInstance();

    // A render holds the snapshot for as long as it samples the mask,
    // including after a different editor has evicted it from the LRU.
    using Snapshot = std::shared_ptr<const array2D<float>>;
    Snapshot getOrCreate(const std::vector<int>& points, float feather,
                         float scaleX, float scaleY, int width, int height);
    void clear();

private:
    PolyMaskCache() = default;

    struct CacheEntry {
        std::vector<int> points;
        float feather, scaleX, scaleY;
        int width, height;
        std::size_t bytes;
        Snapshot mask;
    };

    // Full-resolution masks can exceed 100 MiB each. Bound both the total
    // cached storage and the cost of searching small preview entries.
    static constexpr std::size_t kMaxEntries = 8;
    static constexpr std::size_t kMaxBytes = 128U * 1024 * 1024;
    std::mutex mutex_;
    std::list<CacheEntry> entries_;
    std::size_t bytes_ = 0;
};

} // namespace rtengine
