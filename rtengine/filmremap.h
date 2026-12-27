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
    if (vectorize && step >= 2 && step <= 4) {
        // In each group of four, the left grid column is either i or i+1.
        // The same pattern applies to the right column starting at i+1.
        // Only the clamped edge pixels need the scalar path.
        const __m128 one = _mm_set1_ps(1.f);
        const __m128 top = _mm_set1_ps(1.f - fy), bottom = _mm_set1_ps(fy);
        const auto four = [&](int i, __m128 fx, auto columns) {
            const __m128 left = _mm_sub_ps(one, fx);
            const __m128 light = _mm_loadu_ps(&lab.L[y][x]);
            __m128 dl = _mm_setzero_ps(), da = dl, db = dl, weight = dl;
            const auto add = [&](int j, int col, __m128 spatial) {
                const __m128 d = _mm_div_ps(_mm_sub_ps(columns(&base.L[j][col]), light),
                                            _mm_set1_ps(3276.8f));
                const __m128 k = _mm_div_ps(spatial, _mm_add_ps(one, _mm_mul_ps(d, d)));
                dl = _mm_add_ps(dl, _mm_mul_ps(k, columns(&graded.L[j][col])));
                da = _mm_add_ps(da, _mm_mul_ps(k, columns(&graded.a[j][col])));
                db = _mm_add_ps(db, _mm_mul_ps(k, columns(&graded.b[j][col])));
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
            x += 4;
        };
        const auto pair = [](const float* p) { return _mm_set_ps(p[1], p[1], p[0], p[0]); };
        for (; x < step / 2 && x < lab.W; ++x) scalar(x);
        if (step == 4) {
            for (int i = 0; i + 1 < w && x + 3 < lab.W; ++i) {
                four(i, _mm_set_ps(.875f, .625f, .375f, .125f),
                     [](const float* p) { return _mm_set1_ps(*p); });
            }
        } else if (step == 2) {
            for (int i = 0; i + 2 < w && x + 3 < lab.W; i += 2) {
                four(i, _mm_set_ps(.75f, .25f, .75f, .25f), pair);
            }
        } else {
            // Three groups of four repeat the column pattern. Compute
            // fractions at the actual coordinates: 1/3 and 2/3 rounded at
            // the origin differ from the scalar fractions farther right.
            const auto fractions = [](int col) {
                const __m128 center = _mm_add_ps(_mm_set1_ps(float(col)), _mm_set_ps(3.5f, 2.5f, 1.5f, .5f));
                const __m128 sx = _mm_sub_ps(_mm_div_ps(center, _mm_set1_ps(3.f)), _mm_set1_ps(.5f));
                return _mm_sub_ps(sx, _mm_cvtepi32_ps(_mm_cvttps_epi32(sx)));
            };
            for (int i = 0; i + 4 < w && x + 11 < lab.W; i += 4) {
                four(i, fractions(x), [](const float* p) { return _mm_set_ps(p[1], p[0], p[0], p[0]); });
                four(i + 1, fractions(x), pair);
                four(i + 2, fractions(x), [](const float* p) { return _mm_set_ps(p[1], p[1], p[1], p[0]); });
            }
        }
    }
#else
    (void)vectorize;
#endif
    for (; x < lab.W; ++x) scalar(x);
}

} // namespace filmremap
} // namespace rtengine
