// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>

#if defined(RT_SIMDE)
#include <simde/x86/sse2.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace rtengine {
namespace xtrans {

// Only [6, rows - 6) x [6, cols - 6) has fresh scores. The 5x5 sum
// reaches five samples beyond that rectangle on exposed image edges.
// Extend columns first so a corner inherits the nearest valid score too.
template<int Size>
inline void extendHomogeneity(uint8_t (*scores)[Size][Size], int directions, int rows, int cols,
                              bool top, bool left, bool bottom, bool right)
{
    const int first = left ? 1 : 6;
    const int end = right ? cols - 1 : cols - 6;
    for (int d = 0; d < directions; ++d) {
        auto* plane = scores[d];
        if (left || right) {
            for (int y = 6; y < rows - 6; ++y) {
                if (left) {
                    std::fill_n(plane[y] + 1, 5, plane[y][6]);
                }
                if (right) {
                    std::fill_n(plane[y] + cols - 6, 5, plane[y][cols - 7]);
                }
            }
        }
        if (top || bottom) {
            for (int i = 1; i <= 5; ++i) {
                if (top) {
                    std::copy(plane[6] + first, plane[6] + end, plane[6 - i] + first);
                }
                if (bottom) {
                    std::copy(plane[rows - 7] + first, plane[rows - 7] + end, plane[rows - 7 + i] + first);
                }
            }
        }
    }
}

#if defined(__SSE2__) || defined(RT_SIMDE)
// Packed triplets span three registers: RGBR, GBRG and BRGB.
inline void unpack(__m128 a, __m128 b, __m128 c, __m128& red, __m128& green, __m128& blue)
{
    const __m128 gb = _mm_shuffle_ps(a, b, _MM_SHUFFLE(1, 0, 2, 1));
    const __m128 rg = _mm_shuffle_ps(b, c, _MM_SHUFFLE(2, 1, 3, 2));
    red = _mm_shuffle_ps(a, rg, _MM_SHUFFLE(2, 0, 3, 0));
    green = _mm_shuffle_ps(gb, rg, _MM_SHUFFLE(3, 1, 2, 0));
    blue = _mm_shuffle_ps(gb, c, _MM_SHUFFLE(3, 0, 3, 1));
}

inline void loadRGB(const float (*p)[3], __m128& red, __m128& green, __m128& blue)
{
    unpack(_mm_loadu_ps(p[0]), _mm_loadu_ps(&p[1][1]), _mm_loadu_ps(&p[2][2]), red, green, blue);
}

// Process sixteen scores at a time. A tie retains both directions. Apply
// the threshold after discarding the lesser score, even for threshold zero.
template<int Directions, int Size>
inline int combineBlocks(const float (*rgb)[Size][Size][3], const uint8_t (*score)[Size][Size],
                         const uint8_t* threshold, int y, int x, int end,
                         float* red, float* green, float* blue)
{
    for (; x + 16 <= end; x += 16) {
        const __m128i limit = _mm_loadu_si128(reinterpret_cast<const __m128i*>(threshold + x));
        __m128i keep[Directions];
        for (int d = 0; d < 4; ++d) {
            __m128i first = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&score[d][y][x]));
            if (Directions == 8) {
                __m128i second = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&score[d + 4][y][x]));
                const __m128i best = _mm_max_epu8(first, second);
                first = _mm_and_si128(first, _mm_cmpeq_epi8(first, best));
                second = _mm_and_si128(second, _mm_cmpeq_epi8(second, best));
                keep[d + 4] = _mm_cmpeq_epi8(second, _mm_max_epu8(second, limit));
            }
            keep[d] = _mm_cmpeq_epi8(first, _mm_max_epu8(first, limit));
        }

        for (int col = x; col < x + 16; col += 4) {
            __m128 a = _mm_setzero_ps(), b = a, c = a;
            __m128i count = _mm_setzero_si128();
            for (int d = 0; d < Directions; ++d) {
                const __m128i words = _mm_unpacklo_epi8(keep[d], keep[d]);
                const __m128i lanes = _mm_unpacklo_epi16(words, words);
                keep[d] = _mm_srli_si128(keep[d], 4);
                count = _mm_sub_epi32(count, lanes);

                // Mask four packed RGB triplets in their original addition
                // order. Only the final sum needs to be split into planes.
                const __m128 mask = _mm_castsi128_ps(lanes);
                const auto* p = &rgb[d][y][col];
                a = _mm_add_ps(a, _mm_and_ps(_mm_loadu_ps(p[0]), _mm_shuffle_ps(mask, mask, _MM_SHUFFLE(1, 0, 0, 0))));
                b = _mm_add_ps(b, _mm_and_ps(_mm_loadu_ps(&p[1][1]), _mm_shuffle_ps(mask, mask, _MM_SHUFFLE(2, 2, 1, 1))));
                c = _mm_add_ps(c, _mm_and_ps(_mm_loadu_ps(&p[2][2]), _mm_shuffle_ps(mask, mask, _MM_SHUFFLE(3, 3, 3, 2))));
            }
            __m128 r, g, bl;
            unpack(a, b, c, r, g, bl);
            const __m128 n = _mm_cvtepi32_ps(count);
            const auto average = [n](__m128 values) {
                return _mm_max_ps(_mm_div_ps(values, n), _mm_setzero_ps());
            };
            _mm_storeu_ps(red + col, average(r));
            _mm_storeu_ps(green + col, average(g));
            _mm_storeu_ps(blue + col, average(bl));
        }
    }
    return x;
}
#endif

template<int Directions, int Size>
inline void combineRow(const float (*rgb)[Size][Size][3], const uint8_t (*score)[Size][Size],
                       const uint8_t* threshold, int y, int x, int end,
                       float* red, float* green, float* blue)
{
    static_assert(Directions == 4 || Directions == 8, "Unknown X-Trans direction count");
#if defined(__SSE2__) || defined(RT_SIMDE)
    x = combineBlocks<Directions>(rgb, score, threshold, y, x, end, red, green, blue);
#endif
    for (; x < end; ++x) {
        float sum[3] = {};
        int count = 0;
        for (int d = 0; d < Directions; ++d) {
            const uint8_t value = score[d][y][x];
            const bool pairedOut = Directions == 8 && value < score[d ^ 4][y][x];
            if ((pairedOut ? 0 : value) >= threshold[x]) {
                for (int i = 0; i < 3; ++i) {
                    sum[i] += rgb[d][y][x][i];
                }
                ++count;
            }
        }
        red[x]   = std::max(0.f, sum[0] / count);
        green[x] = std::max(0.f, sum[1] / count);
        blue[x]  = std::max(0.f, sum[2] / count);
    }
}

} // namespace xtrans
} // namespace rtengine
