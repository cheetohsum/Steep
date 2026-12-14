#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

namespace rtengine {
namespace repairtexture {

using RGB = std::array<float, 3>;
struct Sample {
    float x, y;
    RGB difference;
};

// Fit a plane to the boundary differences, downweighting outliers on a
// second pass. Normalised coordinates keep the solve stable at small sizes.
struct Correction {
    RGB base{}, slopeX{}, slopeY{};
    float score = 0.f;
    float at(int c, float x, float y) const { return base[c] + slopeX[c]*x + slopeY[c]*y; }
    void fit(const std::vector<Sample>& samples) {
        if (samples.empty()) return;
        for (int pass = 0; pass < 2; ++pass) {
            float sum = 0, mx = 0, my = 0, xx = 0, yy = 0, xy = 0;
            RGB d{}, dx{}, dy{};
            for (const auto& s : samples) {
                const float err = std::abs(s.difference[1] - at(1, s.x, s.y));
                const float w = pass ? 256.f / (256.f + err) : 1.f;
                sum += w; mx += w*s.x; my += w*s.y;
                xx += w*s.x*s.x; yy += w*s.y*s.y; xy += w*s.x*s.y;
                for (int c = 0; c < 3; ++c) {
                    d[c] += w*s.difference[c];
                    dx[c] += w*s.difference[c]*s.x;
                    dy[c] += w*s.difference[c]*s.y;
                }
            }
            if (sum <= 0) return;
            mx /= sum; my /= sum;
            xx += sum*(.005f - mx*mx);
            yy += sum*(.005f - my*my);
            xy -= sum*mx*my;
            const float det = std::max(1.e-10f, xx*yy - xy*xy);
            for (int c = 0; c < 3; ++c) {
                dx[c] -= mx*d[c]; dy[c] -= my*d[c];
                slopeX[c] = (dx[c]*yy - dy[c]*xy) / det;
                slopeY[c] = (dy[c]*xx - dx[c]*xy) / det;
                base[c] = d[c]/sum - mx*slopeX[c] - my*slopeY[c];
            }
        }
        score = 0;
        for (const auto& s : samples) {
            for (int c = 0; c < 3; ++c) score += std::abs(s.difference[c] - at(c,s.x,s.y));
        }
        score /= 3*samples.size();
        for (float channel : base) score += .008f*std::abs(channel);
    }
};

struct Patch {
    Correction color;
    int dx = 0, dy = 0;
    bool valid = false;
};

// Match the perimeter of the entire hole. Only consider non-overlapping
// sources, so applying the winner cannot feed a repaired pixel back into it.
template<class Read, class Excluded>
Patch search(int w, int h, int left, int top, int bw, int bh, Read read, Excluded excluded)
{
    struct Edge { int x, y; RGB rgb; };
    std::vector<Edge> rim;
    const auto add = [&](int x, int y) {
        if (x < 0 || y < 0 || x >= w || y >= h || excluded(x,y)) return;
        const auto v = read(x,y);
        if (std::isfinite(v[0]+v[1]+v[2])) rim.push_back({x,y,v});
    };
    for (int gap : {1, 3, 7, 15}) {
        for (int x = left; x < left + bw; x += std::max(1, bw/32)) {
            add(x, top-gap); add(x, top+bh-1+gap);
        }
        for (int y = top; y < top + bh; y += std::max(1, bh/32)) {
            add(left-gap, y); add(left+bw-1+gap, y);
        }
        if (rim.size() >= 12) break;
    }
    Patch best;
    if (rim.empty()) return best;
    float score = std::numeric_limits<float>::max();
    std::vector<Sample> pairs;
    const auto tryOffset = [&](int dx, int dy) {
        if ((std::abs(dx) <= bw && std::abs(dy) <= bh) || left+dx < 0 || top+dy < 0
                || left+dx+bw > w || top+dy+bh > h) return;
        if (excluded(left + dx + bw/2, top + dy + bh/2)) return;
        pairs.clear();
        for (const auto& p : rim) {
            int x = p.x+dx, y = p.y+dy;
            if (x < 0 || y < 0 || x >= w || y >= h || excluded(x,y)) continue;
            const auto a = read(x,y);
            if (!std::isfinite(a[0]+a[1]+a[2])) continue;
            pairs.push_back({(p.x-left+.5f)/bw-.5f, (p.y-top+.5f)/bh-.5f,
                {p.rgb[0]-a[0],p.rgb[1]-a[1],p.rgb[2]-a[2]}});
        }
        if (pairs.size()*2 < rim.size()) return;
        Correction fit;
        fit.fit(pairs);
        if (fit.score < score) {
            score = fit.score;
            best = {fit,dx,dy,true};
        }
    };
    for (int k : {-2,-1,1,2}) {
        for (int i = -4; i <= 4; ++i) {
            tryOffset(k*(bw+2), i*bh/4);
            tryOffset(i*bw/4, k*(bh+2));
        }
    }
    // Also check axis-aligned neighbours at one-pixel intervals. These
    // preserve straight lines and avoid skipping a repeating texture's phase
    // when the best coarse offset lands against an image edge.
    for (int i = 1; i <= 12; ++i) {
        tryOffset(bw+i,0); tryOffset(-bw-i,0);
        tryOffset(0,bh+i); tryOffset(0,-bh-i);
    }
    if (best.valid) {
        const int dx = best.dx, dy = best.dy;
        const int reach = std::max(bw,bh) >= 100 ? 8 : 4;
        for (int y = -reach; y <= reach; ++y)
            for (int x = -reach; x <= reach; ++x) tryOffset(dx+x,dy+y);
    } else {
        // Near an image edge there may be no clean source of this size.
        // Continue the surrounding ramp instead of painting a black patch.
        pairs.clear();
        for (const auto& p : rim) pairs.push_back({(p.x-left+.5f)/bw-.5f,(p.y-top+.5f)/bh-.5f,p.rgb});
        best.color.fit(pairs);
        best.valid = true;
    }
    return best;
}

}
}
