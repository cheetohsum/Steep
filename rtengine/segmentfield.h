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

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <vector>

#include "float4.h"

namespace rtengine
{

// Distances from pixel centres to a chain of line segments, a row at a time:
// what a brush stroke, a lasso's soft rim and a polygon's feather are drawn
// from. Each segment is measured only on the rows and columns it can reach.
// Testing every pixel of the box against every segment made a freehand
// outline cost its area times its number of points.
class SegmentField
{
public:
    // Rows [y0, y1] will be asked for. `closed` joins the last point to the first.
    SegmentField(const std::vector<float>& px, const std::vector<float>& py, bool closed, float reach, int y0, int y1) :
        reach_(reach), top_(y0), buckets_(std::max(0, y1 - y0) / ROWS + 1)
    {
        const std::size_t n = px.size();
        const std::size_t count = n < 2 ? n : closed ? n : n - 1;
        segments_.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const std::size_t next = i + 1 < n ? i + 1 : 0;
            const Segment s{px[i], py[i], px[next], py[next]};
            const float low = std::min(s.ay, s.by) - reach - 1.f;
            const float high = std::max(s.ay, s.by) + reach + 1.f;
            if (high < y0 || low > y1 + 1) {
                continue;
            }
            const int first = std::max(0.f, low - y0) / ROWS;
            const int last = std::min<float>(buckets_.size() - 1, (high - y0) / ROWS);
            for (int b = first; b <= last; ++b) {
                buckets_[b].push_back(static_cast<int>(segments_.size()));
            }
            segments_.push_back(s);
        }
    }

    // Distance of the pixels [x0, x1] of row y, no more than the reach.
    // `out` has room for three values past the end.
    void row(int y, int x0, int x1, float* out) const
    {
        const int width = x1 - x0 + 1;
        std::fill(out, out + width, FLT_MAX);
        const float fy = y + 0.5f;
        const float margin = reach_ + 1.f;

        for (const int index : buckets_[(y - top_) / ROWS]) {
            const Segment& s = segments_[index];
            const float vx = s.bx - s.ax;
            const float vy = s.by - s.ay;
            // The stretch of the segment within reach of this row.
            float t0 = 0.f;
            float t1 = 1.f;
            if (std::fabs(vy) > 1e-3f) {
                const float a = (fy - margin - s.ay) / vy;
                const float b = (fy + margin - s.ay) / vy;
                t0 = std::max(0.f, std::min(a, b));
                t1 = std::min(1.f, std::max(a, b));
                if (t0 > t1) {
                    continue;
                }
            }
            const float xa = s.ax + t0 * vx;
            const float xb = s.ax + t1 * vx;
            const float left = std::max<float>(std::min(xa, xb) - margin - 1.f, x0);
            const float right = std::min<float>(std::max(xa, xb) + margin, x1);
            if (left > right) {
                continue;
            }

            const float lengthSquared = vx * vx + vy * vy;
            const bool dot = !(lengthSquared > 1e-12f);
            const Float4 length(dot ? 1.f : lengthSquared);
            const Float4 dx(dot ? 0.f : vx);
            const Float4 dy(dot ? 0.f : vy);
            const Float4 ax(s.ax);
            const Float4 ay(s.ay);
            const Float4 py(fy);
            const Float4 rise((fy - s.ay) * (dot ? 0.f : vy));
            const Float4 zero;
            const Float4 one(1.f);
            const int end = static_cast<int>(right);
            for (int x = static_cast<int>(left); x <= end; x += 4) {
                const Float4 px(x + 0.5f, x + 1.5f, x + 2.5f, x + 3.5f);
                const Float4 t = min(max(((px - ax) * dx + rise) / length, zero), one);
                const Float4 ex = px - (ax + t * dx);
                const Float4 ey = py - (ay + t * dy);
                float* const o = out + (x - x0);
                min(Float4::load(o), ex * ex + ey * ey).store(o);
            }
        }

        const Float4 most(reach_);
        for (int i = 0; i < width; i += 4) {
            min(most, sqrt(Float4::load(out + i))).store(out + i);
        }
    }

private:
    static constexpr int ROWS = 8;
    struct Segment {
        float ax, ay, bx, by;
    };
    float reach_;
    int top_;
    std::vector<Segment> segments_;
    std::vector<std::vector<int>> buckets_;
};

} // namespace rtengine
