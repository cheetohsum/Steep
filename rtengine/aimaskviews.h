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
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <vector>

#include "array2D.h"

/*
 * Settles what the segmentation model says about a whole photo against what
 * it says about close-ups of its parts. Seen whole, a bus down the street is
 * a few pixels and goes unnoticed; seen close, a rock fills the frame and may
 * be called a truck. So:
 *  - something the model has no name for (its guesses split between classes)
 *    is outlined and classed as one thing, not in patches;
 *  - people and vehicles are added where two different close-ups agree and
 *    the whole photo had an inkling;
 *  - people and vehicles neither close-up sees are dropped.
 * Works on a small grid; only the changes are written to the full maps.
 */
namespace rtengine
{
namespace aimaskviews
{

constexpr int kClasses = 8;
constexpr int kPerson = 1, kVehicle = 5, kAnimal = 6, kObject = 7;   // AISegClass
constexpr int kGridSide = 1024;
constexpr int kLogits = 256;    // side of a SAM mask

using Plane = std::vector<float>;
struct Grid {
    int w = 0, h = 0;
    std::array<Plane, kClasses> p;
    void reset(int width, int height)
    {
        w = width;
        h = height;
        for (auto& plane : p) plane.assign(size_t(w) * h, 0.f);
    }
};

inline std::pair<int, int> gridSize(int width, int height)
{
    const float k = std::min(1.f, float(kGridSide) / std::max(width, height));
    return {std::max(1, int(std::lround(width * k))), std::max(1, int(std::lround(height * k)))};
}

// Each grid cell is the mean of the map pixels it covers.
inline Grid shrink(const std::vector<array2D<float>>& maps)
{
    Grid g;
    const int W = maps[0].getWidth(), H = maps[0].getHeight();
    const auto size = gridSize(W, H);
    g.reset(size.first, size.second);
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int y = 0; y < g.h; ++y) {
        const int y0 = int((long long)y * H / g.h), y1 = std::max(y0 + 1, int((long long)(y + 1) * H / g.h));
        for (int x = 0; x < g.w; ++x) {
            const int x0 = int((long long)x * W / g.w), x1 = std::max(x0 + 1, int((long long)(x + 1) * W / g.w));
            for (int c = 0; c < kClasses; ++c) {
                float sum = 0.f;
                for (int yy = y0; yy < y1; ++yy)
                    for (int xx = x0; xx < x1; ++xx) sum += maps[c][yy][xx];
                g.p[c][size_t(y) * g.w + x] = sum / ((y1 - y0) * (x1 - x0));
            }
        }
    }
    return g;
}

inline float sample(const float* map, int w, int h, float x, float y)
{
    x = std::max(0.f, std::min(float(w - 1), x));
    y = std::max(0.f, std::min(float(h - 1), y));
    const int x0 = int(x), y0 = int(y), x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
    const float fx = x - x0, fy = y - y0;
    const float top = map[size_t(y0) * w + x0] * (1.f - fx) + map[size_t(y0) * w + x1] * fx;
    const float low = map[size_t(y1) * w + x0] * (1.f - fx) + map[size_t(y1) * w + x1] * fx;
    return top * (1.f - fy) + low * fy;
}

struct Region {
    int x0, y0, x1, y1;         // inclusive
    std::vector<int> cells;
};

// Connected cells of a map above a level.
inline std::vector<Region> regions(const Plane& map, int w, int h, float level, int minArea = 1)
{
    std::vector<Region> found;
    std::vector<char> seen(map.size(), 0);
    for (int start = 0; start < int(map.size()); ++start) {
        if (seen[start] || !(map[start] > level)) continue;
        Region r{start % w, start / w, start % w, start / w, {start}};
        seen[start] = 1;
        for (size_t k = 0; k < r.cells.size(); ++k) {
            const int at = r.cells[k], x = at % w, y = at / w;
            r.x0 = std::min(r.x0, x);
            r.x1 = std::max(r.x1, x);
            r.y0 = std::min(r.y0, y);
            r.y1 = std::max(r.y1, y);
            const int next[4] = {x > 0 ? at - 1 : -1, x < w - 1 ? at + 1 : -1, y > 0 ? at - w : -1, y < h - 1 ? at + w : -1};
            for (const int n : next) {
                if (n >= 0 && !seen[n] && map[n] > level) {
                    seen[n] = 1;
                    r.cells.push_back(n);
                }
            }
        }
        if (int(r.cells.size()) >= minArea) found.push_back(std::move(r));
    }
    return found;
}

inline float mean(const Plane& map, const std::vector<int>& cells)
{
    double sum = 0.;
    for (const int at : cells) sum += map[at];
    return cells.empty() ? 0.f : float(sum / cells.size());
}

using Points = std::vector<std::array<float, 3>>;   // as SamSelector::select's prompts

inline Grid votes(const Grid& whole, const Grid& a, const Grid& b)
{
    Grid v;
    v.reset(whole.w, whole.h);
    for (int c = 0; c < kClasses; ++c)
        for (size_t i = 0; i < v.p[c].size(); ++i) v.p[c][i] = .5f * whole.p[c][i] + .25f * (a.p[c][i] + b.p[c][i]);
    return v;
}

// Where to ask for an outline: points spread over the photo that the model
// is unsure about, and two points inside each thing it half recognises.
inline std::vector<Points> questions(const Grid& whole, const Grid& votes)
{
    constexpr int kAcross = 16;
    const int w = whole.w, h = whole.h;
    const int gx = w >= h ? kAcross : std::max(1, int(std::lround(double(kAcross) * w / h)));
    const int gy = w >= h ? std::max(1, int(std::lround(double(kAcross) * h / w))) : kAcross;
    const int r = std::max(1, w / (4 * kAcross));
    std::vector<Points> asked;
    for (int j = 0; j < gy; ++j) {
        for (int i = 0; i < gx; ++i) {
            const int cx = std::min(w - 1, int((i + .5f) / gx * w)), cy = std::min(h - 1, int((j + .5f) / gy * h));
            float share[kClasses] = {};
            int n = 0;
            for (int y = std::max(0, cy - r); y <= std::min(h - 1, cy + r); y += 2)
                for (int x = std::max(0, cx - r); x <= std::min(w - 1, cx + r); x += 2, ++n)
                    for (int c = 0; c < kClasses; ++c) share[c] += votes.p[c][size_t(y) * w + x];
            const float top = *std::max_element(share, share + kClasses) / n;
            const float thing = (share[kPerson] + share[kVehicle] + share[kAnimal] + share[kObject]) / n;
            if (top < .65f && thing > .15f) asked.push_back({{(i + .5f) / gx, (j + .5f) / gy, 1.f}});
        }
    }
    auto half = regions(whole.p[kObject], w, h, .35f, std::max(4, int(.001f * w * h)));
    std::sort(half.begin(), half.end(), [](const Region& a, const Region& b) { return a.cells.size() > b.cells.size(); });
    if (half.size() > 10) half.resize(10);
    for (const Region& region : half) {
        // depth inside the region: the deepest cell, and the one farthest
        // from it among those well inside
        const int bw = region.x1 - region.x0 + 3, bh = region.y1 - region.y0 + 3;
        std::vector<float> d(size_t(bw) * bh, 0.f);
        for (const int at : region.cells) d[size_t(at / w - region.y0 + 1) * bw + at % w - region.x0 + 1] = 1e9f;
        const auto relax = [&](int x, int y, int s) {
            float& v = d[size_t(y) * bw + x];
            v = std::min({v, d[size_t(y) * bw + x - s] + 1.f, d[size_t(y - s) * bw + x] + 1.f,
                          d[size_t(y - s) * bw + x - 1] + 1.414f, d[size_t(y - s) * bw + x + 1] + 1.414f});
        };
        for (int y = 1; y < bh - 1; ++y) for (int x = 1; x < bw - 1; ++x) relax(x, y, 1);
        for (int y = bh - 2; y > 0; --y) for (int x = bw - 2; x > 0; --x) relax(x, y, -1);
        const int deepest = int(std::max_element(d.begin(), d.end()) - d.begin());
        const int px = deepest % bw, py = deepest / bw;
        int qx = px, qy = py;
        for (int y = 1; y < bh - 1; ++y) {
            for (int x = 1; x < bw - 1; ++x) {
                const auto away = [&](int ax, int ay) { return (ax - px) * (ax - px) + (ay - py) * (ay - py); };
                if (d[size_t(y) * bw + x] >= .4f * d[deepest] && away(x, y) > away(qx, qy)) {
                    qx = x;
                    qy = y;
                }
            }
        }
        asked.push_back({{(region.x0 + px - .5f) / w, (region.y0 + py - .5f) / h, 1.f},
                         {(region.x0 + qx - .5f) / w, (region.y0 + qy - .5f) / h, 1.f}});
    }
    return asked;
}

// One SAM candidate: kLogits x kLogits logits over the whole photo.
struct Outline {
    std::vector<float> logits;
    float score = 0.f;
    float share = 0.f;      // of the photo
};

// Worth a vote: confident, or less so with a very firm edge, and neither a
// speck nor a scene.
inline bool usable(Outline& o, bool singlePoint)
{
    int in = 0, sure = 0, wide = 0;
    for (const float v : o.logits) {
        if (!std::isfinite(v)) return false;
        in += v > 0.f;
        sure += v > 1.f;
        wide += v > -1.f;
    }
    o.share = in / float(kLogits * kLogits);
    const bool good = o.score > .8f ? !singlePoint || sure > .85f * wide : o.score > .5f && sure > .92f * wide;
    return good && o.share > .0004f && o.share < .06f;
}

// Class c becomes `value` at one pixel; the others share what is left.
inline void assign(std::vector<array2D<float>>& maps, int y, int x, int c, float value)
{
    const float now = maps[c][y][x];
    const float rest = now < 1.f - 1e-4f ? (1.f - value) / (1.f - now) : 0.f;
    for (int k = 0; k < kClasses; ++k) maps[k][y][x] *= rest;
    maps[c][y][x] = value;
}

inline void settle(std::vector<array2D<float>>& maps, const Grid& whole, const Grid& a, const Grid& b, const Grid& vote,
                   std::vector<Outline> outlines, bool multiThread)
{
    const int W = maps[0].getWidth(), H = maps[0].getHeight(), w = whole.w, h = whole.h;
    const size_t cells = size_t(w) * h;
    const float kx = float(w) / W, ky = float(h) / H;
    std::vector<char> taken(cells, 0);

    // Things without a name, largest first so that parts have the last word.
    std::sort(outlines.begin(), outlines.end(), [](const Outline& p, const Outline& q) { return p.share > q.share; });
    for (const Outline& o : outlines) {
        const auto logit = [&](float x, float y) {     // 0..1 across the photo
            return sample(o.logits.data(), kLogits, kLogits, x * kLogits - .5f, y * kLogits - .5f);
        };
        std::vector<int> inside;
        int x0 = w, y0 = h, x1 = -1, y1 = -1;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                if (logit((x + .5f) / w, (y + .5f) / h) > 0.f) {
                    inside.push_back(y * w + x);
                    x0 = std::min(x0, x);
                    x1 = std::max(x1, x);
                    y0 = std::min(y0, y);
                    y1 = std::max(y1, y);
                }
            }
        }
        if (inside.empty()) continue;
        float share[kClasses];
        for (int c = 0; c < kClasses; ++c) share[c] = mean(vote.p[c], inside);
        const float thing = share[kPerson] + share[kVehicle] + share[kAnimal] + share[kObject];
        if (*std::max_element(share, share + kClasses) >= .5f || thing < .25f) continue;
        // Largely seen as a person, vehicle or animal, up close as well: then
        // all of it is.
        int to = share[kPerson] >= share[kVehicle] ? kPerson : kVehicle;
        to = share[kAnimal] > share[to] ? kAnimal : to;
        to = share[to] >= .35f && std::min(mean(a.p[to], inside), mean(b.p[to], inside)) >= .2f ? to : kObject;
        if (to == kObject) {
            // Someone already recognised is not a thing for being in shade.
            int known = 0;
            for (const int at : inside) known += std::max({whole.p[kPerson][at], whole.p[kVehicle][at], whole.p[kAnimal][at]}) > .5f;
            if (4 * known > int(inside.size())) continue;
        }
        for (const int at : inside) taken[at] = to == kObject;
        const int fx0 = std::max(0, int((x0 - 4) / kx)), fx1 = std::min(W - 1, int((x1 + 5) / kx));
        const int fy0 = std::max(0, int((y0 - 4) / ky)), fy1 = std::min(H - 1, int((y1 + 5) / ky));
#ifdef _OPENMP
        #pragma omp parallel for schedule(static) if(multiThread)
#endif
        for (int y = fy0; y <= fy1; ++y) {
            for (int x = fx0; x <= fx1; ++x) {
                float m = 1.f / (1.f + std::exp(-logit((x + .5f) / W, (y + .5f) / H)));
                // What is already recognised in it, someone in a boat, stays.
                float own = 0.f;
                for (const int c : {kPerson, kVehicle, kAnimal}) if (c != to) own = std::max(own, maps[c][y][x]);
                if (own > .5f) m *= 1.f - own;
                if (m > maps[to][y][x]) assign(maps, y, x, to, m);
            }
        }
    }

    // Small people and vehicles both close-ups see.
    for (const int c : {kPerson, kVehicle}) {
        Plane both(cells);
        for (size_t i = 0; i < cells; ++i) both[i] = std::sqrt(std::max(0.f, a.p[c][i] * b.p[c][i]));
        for (const Region& r : regions(both, w, h, .4f, 8)) {
            if (std::max(r.x1 - r.x0, r.y1 - r.y0) + 1 > .16f * std::max(w, h)) continue;
            std::vector<float> seen;
            int gone = 0;
            for (const int at : r.cells) {
                seen.push_back(both[at]);
                gone += taken[at];
            }
            const size_t tenth = seen.size() - 1 - seen.size() / 10;
            std::nth_element(seen.begin(), seen.begin() + tenth, seen.end());
            if (seen[tenth] < .55f || mean(whole.p[c], r.cells) < .12f || mean(whole.p[kAnimal], r.cells) >= .3f || 2 * gone > int(r.cells.size())) continue;
            // the region and a two-cell margin, softened by the sampling
            const int bx0 = std::max(0, r.x0 - 3), by0 = std::max(0, r.y0 - 3);
            const int bw = std::min(w - 1, r.x1 + 3) - bx0 + 1, bh = std::min(h - 1, r.y1 + 3) - by0 + 1;
            Plane mask(size_t(bw) * bh, 0.f);
            for (const int at : r.cells)
                for (int dy = -2; dy <= 2; ++dy)
                    for (int dx = -2; dx <= 2; ++dx) {
                        const int x = at % w + dx - bx0, y = at / w + dy - by0;
                        if (std::abs(dx) + std::abs(dy) <= 2 && x >= 0 && y >= 0 && x < bw && y < bh) mask[size_t(y) * bw + x] = 1.f;
                    }
            const int fy1 = std::min(H - 1, int((by0 + bh) / ky)), fx1 = std::min(W - 1, int((bx0 + bw) / kx));
            for (int y = int(by0 / ky); y <= fy1; ++y) {
                for (int x = int(bx0 / kx); x <= fx1; ++x) {
                    const float gx = (x + .5f) * kx - .5f, gy = (y + .5f) * ky - .5f;
                    const float v = sample(both.data(), w, h, gx, gy) * sample(mask.data(), bw, bh, gx - bx0, gy - by0);
                    if (v > maps[c][y][x]) assign(maps, y, x, c, v);
                }
            }
        }
    }

    // People and vehicles nothing else supports, and faint leftovers.
    const Grid now = shrink(maps);
    for (const int c : {kPerson, kVehicle}) {
        Plane drop(cells, 0.f);
        bool any = false;
        const auto clear = [&](const Region& r) {
            any = true;
            for (const int at : r.cells) {
                const int x = at % w, y = at / w;
                for (int yy = std::max(0, y - 2); yy <= std::min(h - 1, y + 2); ++yy)
                    for (int xx = std::max(0, x - 2); xx <= std::min(w - 1, x + 2); ++xx) drop[size_t(yy) * w + xx] = 1.f;
            }
        };
        for (const Region& r : regions(now.p[c], w, h, .3f)) {
            const float close = std::max(mean(a.p[c], r.cells), mean(b.p[c], r.cells));
            if (close < .05f || (close < .12f && mean(whole.p[c], r.cells) < .4f)) clear(r);
        }
        for (const Region& r : regions(now.p[c], w, h, .2f)) {
            float peak = 0.f;
            for (const int at : r.cells) peak = std::max(peak, now.p[c][at]);
            // Two close-ups that see it outweigh a faint whole view.
            if (peak < .55f && std::min(mean(a.p[c], r.cells), mean(b.p[c], r.cells)) < .35f) clear(r);
        }
        if (!any) continue;
#ifdef _OPENMP
        #pragma omp parallel for schedule(static) if(multiThread)
#endif
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const float d = sample(drop.data(), w, h, (x + .5f) * kx - .5f, (y + .5f) * ky - .5f);
                if (d > 0.f && maps[c][y][x] > 0.f) assign(maps, y, x, c, maps[c][y][x] * (1.f - d));
            }
        }
    }
}

} // namespace aimaskviews
} // namespace rtengine
