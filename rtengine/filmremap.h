// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "rt_math.h"
#ifdef RT_SIMDE
#include <simde/x86/sse2.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace rtengine {
namespace filmremap {

// Apply one reduced Film Lab preview row to the full-size Lab planes.
// The caller has already converted the graded grid to per-cell deltas.
template<class Image>
inline void applyRow(Image& lab, const Image& base, const Image& graded, int y, int step, bool vectorize)
{
    const int w = base.W, h = base.H;
    const float sy = LIM((y + .5f) / step - .5f, 0.f, float(h - 1));
    const int y0 = int(sy), y1 = std::min(y0 + 1, h - 1);
    const float fy = sy - y0;
    int x = 0;
    const auto scalar = [&](int x) {
        const float sx = LIM((x + .5f) / step - .5f, 0.f, float(w - 1));
        const int x0 = int(sx), x1 = std::min(x0 + 1, w - 1);
        const float fx = sx - x0;
        float dl = 0, da = 0, db = 0, weight = 0;
        const float light = lab.L[y][x];
        const auto accumulate = [&](int j, int i, float spatial) {
            // Prefer corrections from the same side of a luminance edge.
            const float d = (base.L[j][i] - light) / 3276.8f;
            const float k = spatial / (1.f + d * d);
            dl += k * graded.L[j][i];
            da += k * graded.a[j][i];
            db += k * graded.b[j][i];
            weight += k;
        };
        accumulate(y0, x0, (1.f - fx) * (1.f - fy));
        accumulate(y0, x1, fx * (1.f - fy));
        accumulate(y1, x0, (1.f - fx) * fy);
        accumulate(y1, x1, fx * fy);
        lab.L[y][x] = LIM(light + dl / weight, 0.f, MAXVALF);
        lab.a[y][x] += da / weight;
        lab.b[y][x] += db / weight;
    };
#if defined(__SSE2__) || defined(RT_SIMDE)
    // At 4:1 the four pixels from 4i+2 to 4i+5 use the same four
    // neighbours. Broadcast the grid values, retaining per-pixel edge
    // weights. Leave clamped edge cells to the scalar implementation.
    if (vectorize && step == 4) {
        for (; x < 2 && x < lab.W; ++x) scalar(x);
        const __m128 fx = _mm_set_ps(.875f, .625f, .375f, .125f);
        const __m128 one = _mm_set1_ps(1.f);
        const __m128 left = _mm_sub_ps(one, fx);
        const __m128 top = _mm_set1_ps(1.f - fy), bottom = _mm_set1_ps(fy);
        for (int i = 0; i + 1 < w && x + 3 < lab.W; ++i, x += 4) {
            const __m128 light = _mm_loadu_ps(&lab.L[y][x]);
            __m128 dl = _mm_setzero_ps(), da = dl, db = dl, weight = dl;
            const auto add = [&](int j, int col, __m128 spatial) {
                const __m128 d = _mm_div_ps(_mm_sub_ps(_mm_set1_ps(base.L[j][col]), light),
                                            _mm_set1_ps(3276.8f));
                const __m128 k = _mm_div_ps(spatial, _mm_add_ps(one, _mm_mul_ps(d, d)));
                dl = _mm_add_ps(dl, _mm_mul_ps(k, _mm_set1_ps(graded.L[j][col])));
                da = _mm_add_ps(da, _mm_mul_ps(k, _mm_set1_ps(graded.a[j][col])));
                db = _mm_add_ps(db, _mm_mul_ps(k, _mm_set1_ps(graded.b[j][col])));
                weight = _mm_add_ps(weight, k);
            };
            add(y0, i, _mm_mul_ps(left, top));
            add(y0, i + 1, _mm_mul_ps(fx, top));
            add(y1, i, _mm_mul_ps(left, bottom));
            add(y1, i + 1, _mm_mul_ps(fx, bottom));
            const __m128 l = _mm_add_ps(light, _mm_div_ps(dl, weight));
            _mm_storeu_ps(&lab.L[y][x], _mm_min_ps(_mm_set1_ps(MAXVALF), _mm_max_ps(_mm_setzero_ps(), l)));
            _mm_storeu_ps(&lab.a[y][x], _mm_add_ps(_mm_loadu_ps(&lab.a[y][x]), _mm_div_ps(da, weight)));
            _mm_storeu_ps(&lab.b[y][x], _mm_add_ps(_mm_loadu_ps(&lab.b[y][x]), _mm_div_ps(db, weight)));
        }
    }
#else
    (void)vectorize;
#endif
    for (; x < lab.W; ++x) scalar(x);
}

} // namespace filmremap
} // namespace rtengine
