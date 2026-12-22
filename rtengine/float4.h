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
#include <cmath>

#if defined(__SSE2__) || defined(RT_SIMDE)
#include "sleefsseavx.h"
#endif

namespace rtengine
{

// Four floats worked on together: a pixel's three layers plus a spare lane,
// or four neighbouring pixels. Written for the per-pixel stages whose cost is
// arithmetic on r, g and b in step. max/min treat NaN and equal values as
// std::max/std::min do, so a scalar expression can be carried over as it is.
struct Float4 {
#if defined(__SSE2__) || defined(RT_SIMDE)
    vfloat v;

    Float4() : v(_mm_setzero_ps()) {}
    Float4(vfloat x) : v(x) {}
    explicit Float4(float x) : v(_mm_set1_ps(x)) {}
    Float4(float a, float b, float c, float d) : v(_mm_setr_ps(a, b, c, d)) {}

    static Float4 load(const float* p) { return _mm_loadu_ps(p); }
    void store(float* p) const { _mm_storeu_ps(p, v); }

    friend Float4 operator+(Float4 a, Float4 b) { return _mm_add_ps(a.v, b.v); }
    friend Float4 operator-(Float4 a, Float4 b) { return _mm_sub_ps(a.v, b.v); }
    friend Float4 operator*(Float4 a, Float4 b) { return _mm_mul_ps(a.v, b.v); }
    friend Float4 operator/(Float4 a, Float4 b) { return _mm_div_ps(a.v, b.v); }
    friend Float4 max(Float4 a, Float4 b) { return _mm_max_ps(b.v, a.v); }
    friend Float4 min(Float4 a, Float4 b) { return _mm_min_ps(b.v, a.v); }
    friend Float4 sqrt(Float4 a) { return _mm_sqrt_ps(a.v); }

    // Table position in [0, last], split into the entry below and the way to
    // the next one. NaN reads entry 0.
    static void split(Float4 x, float last, int index[4], Float4& fraction)
    {
        const vfloat c = _mm_min_ps(_mm_max_ps(x.v, _mm_setzero_ps()), _mm_set1_ps(last));
        const vint i = _mm_cvttps_epi32(_mm_min_ps(c, _mm_set1_ps(last - 1.f)));
        _mm_storeu_si128(reinterpret_cast<vint*>(index), i);
        fraction = _mm_sub_ps(c, _mm_cvtepi32_ps(i));
    }

    // Of values above zero.
    static Float4 log2(Float4 x) { return _mm_mul_ps(xlogfNoCheck(x.v), _mm_set1_ps(1.4426950408889634f)); }

    template<int lane>
    Float4 spread() const { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(lane, lane, lane, lane)); }
#else
    float v[4];

    Float4() : v{0.f, 0.f, 0.f, 0.f} {}
    explicit Float4(float x) : v{x, x, x, x} {}
    Float4(float a, float b, float c, float d) : v{a, b, c, d} {}

    static Float4 load(const float* p) { return Float4(p[0], p[1], p[2], p[3]); }
    void store(float* p) const { std::copy(v, v + 4, p); }

    template<class F>
    static Float4 each(const Float4& a, const Float4& b, F f)
    {
        return Float4(f(a.v[0], b.v[0]), f(a.v[1], b.v[1]), f(a.v[2], b.v[2]), f(a.v[3], b.v[3]));
    }
    friend Float4 operator+(Float4 a, Float4 b) { return each(a, b, [](float x, float y) { return x + y; }); }
    friend Float4 operator-(Float4 a, Float4 b) { return each(a, b, [](float x, float y) { return x - y; }); }
    friend Float4 operator*(Float4 a, Float4 b) { return each(a, b, [](float x, float y) { return x * y; }); }
    friend Float4 operator/(Float4 a, Float4 b) { return each(a, b, [](float x, float y) { return x / y; }); }
    friend Float4 max(Float4 a, Float4 b) { return each(a, b, [](float x, float y) { return std::max(x, y); }); }
    friend Float4 min(Float4 a, Float4 b) { return each(a, b, [](float x, float y) { return std::min(x, y); }); }
    friend Float4 sqrt(Float4 a) { return Float4(std::sqrt(a.v[0]), std::sqrt(a.v[1]), std::sqrt(a.v[2]), std::sqrt(a.v[3])); }

    static void split(Float4 x, float last, int index[4], Float4& fraction)
    {
        for (int k = 0; k < 4; ++k) {
            const float c = x.v[k] > 0.f ? std::min(x.v[k], last) : 0.f;
            index[k] = static_cast<int>(std::min(c, last - 1.f));
            fraction.v[k] = c - index[k];
        }
    }

    static Float4 log2(Float4 x) { return Float4(std::log2(x.v[0]), std::log2(x.v[1]), std::log2(x.v[2]), std::log2(x.v[3])); }

    template<int lane>
    Float4 spread() const { return Float4(v[lane]); }
#endif

    // Towards b by t.
    static Float4 mix(Float4 a, Float4 b, Float4 t) { return a + t * (b - a); }
    static Float4 clamp(Float4 x, Float4 low, Float4 high) { return max(low, min(x, high)); }
};

// A 3x3 matrix by columns, for one pixel held in lanes 0..2.
struct Matrix4 {
    Float4 column[3];

    Matrix4() = default;
    explicit Matrix4(const float m[3][3])
    {
        for (int c = 0; c < 3; ++c) {
            column[c] = Float4(m[0][c], m[1][c], m[2][c], 0.f);
        }
    }
    explicit Matrix4(const float* rows)
    {
        for (int c = 0; c < 3; ++c) {
            column[c] = Float4(rows[c], rows[3 + c], rows[6 + c], 0.f);
        }
    }
    Float4 operator*(Float4 p) const
    {
        return column[0] * p.spread<0>() + column[1] * p.spread<1>() + column[2] * p.spread<2>();
    }
};

} // namespace rtengine
