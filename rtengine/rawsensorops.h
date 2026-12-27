// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "pixelsmap.h"

#include <algorithm>
#include <bitset>

#if defined(RT_SIMDE)
#include <simde/x86/sse2.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace rtengine {
namespace rawops {

// Count zero samples even if a previous correction already marked the pixel.
// Each worker owns a whole row, so bitmap updates cannot share a word.
inline int markZeroSamples(const float* row, int width, int y, PixelsMap& bad)
{
    int count = 0;
    int x = 0;
#if defined(__SSE2__) || defined(RT_SIMDE)
    const auto mask4 = [](const float* samples) {
        return _mm_movemask_ps(_mm_cmpeq_ps(_mm_loadu_ps(samples), _mm_setzero_ps()));
    };
    for (; x <= width - 16; x += 16) {
        const float* p = row + x;
        const uint16_t bits = mask4(p) | (mask4(p + 4) << 4)
                            | (mask4(p + 8) << 8) | (mask4(p + 12) << 12);
        if (bits) {
            bad.setAligned16(x, y, bits);
            count += std::bitset<16>(bits).count();
        }
    }
#endif
    for (; x < width; ++x) {
        if (row[x] == 0.f) {
            bad.set(x, y);
            ++count;
        }
    }
    return count;
}

// A row repeats every two Bayer or six X-Trans samples. Use one or
// three vectors, then merge the independent maxima by *colour*, not
// by black level. The two Bayer greens have distinct calibration.
template<bool XTrans, class Channel>
inline void scaleRow(const float* src, float* pixels, int width, int row, const Channel& channel,
                     const float* black, const float* gain, float* maxima)
{
    constexpr int period = XTrans ? 12 : 4;
    int colors[period];
    alignas(16) float offsets[period], gains[period], peaks[period] = {};
    for (int i = 0; i < period; ++i) {
        const int c = channel(i);
        const int slot = !XTrans && c == 1 && !(row & 1) ? 3 : c;
        colors[i] = c == 3 ? 1 : c;
        offsets[i] = black[slot];
        gains[i] = gain[slot];
    }

    int x = 0;
#if defined(__SSE2__) || defined(RT_SIMDE)
    __m128 high[period / 4] = {};
    for (; x <= width - period; x += period) {
        for (int i = 0; i < period; i += 4) {
            const auto adjusted = _mm_sub_ps(_mm_loadu_ps(src + x + i), _mm_load_ps(offsets + i));
            const auto v = _mm_mul_ps(_mm_max_ps(adjusted, _mm_setzero_ps()), _mm_load_ps(gains + i));
            _mm_storeu_ps(pixels + x + i, v);
            high[i / 4] = _mm_max_ps(v, high[i / 4]);
        }
    }
    for (int i = 0; i < period; i += 4) {
        _mm_store_ps(peaks + i, high[i / 4]);
    }
#else
    for (; x <= width - period; x += period) {
        for (int i = 0; i < period; ++i) {
            const float v = std::max(0.f, src[x + i] - offsets[i]) * gains[i];
            pixels[x + i] = v;
            peaks[i] = std::max(peaks[i], v);
        }
    }
#endif
    for (int i = 0; i < width - x; ++i) {
        const float v = std::max(0.f, src[x + i] - offsets[i]) * gains[i];
        pixels[x + i] = v;
        peaks[i] = std::max(peaks[i], v);
    }
    for (int i = 0; i < period; ++i) {
        maxima[colors[i]] = std::max(maxima[colors[i]], peaks[i]);
    }
}

template<bool XTrans, class Channel>
inline void scaleRow(float* pixels, int width, int row, const Channel& channel,
                     const float* black, const float* gain, float* maxima)
{
    scaleRow<XTrans>(pixels, pixels, width, row, channel, black, gain, maxima);
}

inline float applyGain(float pixel, float gain, bool clip)
{
    // Keep the original one-sample accumulation, including signed zero.
    const float value = (0.f + pixel) * gain;
    return clip ? std::max(0.f, std::min(value, 65535.f)) : value;
}

inline void gainRow(const float* src, float* dst, int width, float gain, bool clip)
{
    for (int x = 0; x < width; ++x) {
        dst[x] = applyGain(src[x], gain, clip);
    }
}

// Each strip owns independent output rows. Transpose groups of four to
// avoid scattering one float at a time across the full destination.
constexpr int stripWidth = 32;

template<class Source, class Dest>
inline void rotateStrip(const Source& src, Dest& dst, int left, int top, int w, int h,
                        int x0, float gain, bool clip, bool clockwise)
{
    const int xEnd = std::min(w, x0 + stripWidth);
    for (int y0 = 0; y0 < h; y0 += stripWidth) {
        const int yEnd = std::min(h, y0 + stripWidth);
        int y = y0;
#if defined(__SSE2__) || defined(RT_SIMDE)
        for (; y <= yEnd - 4; y += 4) {
            const int ySrc = top + (clockwise ? y + 3 : y);
            const int dy = clockwise ? -1 : 1;
            const int yDst = clockwise ? h - 4 - y : y;
            int x = x0;
            for (; x <= xEnd - 4; x += 4) {
                const auto read = [&](int i) {
                    const auto p = _mm_loadu_ps(src[ySrc + i * dy] + left + x);
                    const auto v = _mm_mul_ps(_mm_add_ps(_mm_setzero_ps(), p), _mm_set1_ps(gain));
                    return clip ? _mm_max_ps(_mm_min_ps(_mm_set1_ps(65535.f), v), _mm_setzero_ps()) : v;
                };
                const auto a = read(0), b = read(1), c = read(2), d = read(3);
                const auto ab0 = _mm_unpacklo_ps(a, b), ab1 = _mm_unpackhi_ps(a, b);
                const auto cd0 = _mm_unpacklo_ps(c, d), cd1 = _mm_unpackhi_ps(c, d);
                const int ix = clockwise ? x : w - 1 - x;
                const int dx = clockwise ? 1 : -1;
                _mm_storeu_ps(dst(ix) + yDst, _mm_movelh_ps(ab0, cd0));
                _mm_storeu_ps(dst(ix + dx) + yDst, _mm_movehl_ps(cd0, ab0));
                _mm_storeu_ps(dst(ix + 2 * dx) + yDst, _mm_movelh_ps(ab1, cd1));
                _mm_storeu_ps(dst(ix + 3 * dx) + yDst, _mm_movehl_ps(cd1, ab1));
            }
            for (; x < xEnd; ++x) {
                auto* out = dst(clockwise ? x : w - 1 - x) + yDst;
                for (int i = 0; i < 4; ++i) {
                    out[i] = applyGain(src[ySrc + i * dy][left + x], gain, clip);
                }
            }
        }
#endif
        for (; y < yEnd; ++y) {
            for (int x = x0; x < xEnd; ++x) {
                dst(clockwise ? x : w - 1 - x)[clockwise ? h - 1 - y : y]
                    = applyGain(src[top + y][left + x], gain, clip);
            }
        }
    }
}

} // namespace rawops
} // namespace rtengine
