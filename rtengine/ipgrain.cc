/* -*- C++ -*-
 *
 *  This file is part of RawTherapee.
 *
 *  Copyright (c) 2018 Alberto Griggio <alberto.griggio@gmail.com>
 *  Small adaptation to Rawtherapee Locallab October 2019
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

/* film grain emulation.
 * Ported from darktable (src/iop/grain.c). Original copyright/license follows
 */
/*
    This file is part of darktable,
    copyright (c) 2010-2012 Henrik Andersson.
    adaptation to Rawtherapee 2021 Jacques Desmis jdesmis@gmail.com

    darktable is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    darktable is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with darktable.  If not, see <http://www.gnu.org/licenses/>.
*/

#include <atomic>
#include <cstring>
#include "imagefloat.h"
#include "improcfun.h"
#include "graincharacter.h"
#include "grainpreview.h"
#include "labimage.h"
#include "procparams.h"
#ifdef _OPENMP
#include <omp.h>
#endif
#include "edittrace.h"
#include <chrono>
#include <cstdlib>
#include "rt_math.h"
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>


namespace rtengine {

namespace {

constexpr float GRAIN_LIGHTNESS_STRENGTH_SCALE = 0.15f;
constexpr float GRAIN_SCALE_FACTOR = 213.2f;

constexpr int GRAIN_LUT_SIZE = 128;
constexpr float GRAIN_LUT_DELTA_MAX = 2.0f;
constexpr float GRAIN_LUT_DELTA_MIN = 0.0001f;
constexpr float GRAIN_LUT_PAPER_GAMMA = 1.0f;


const int grad3[12][3] = { { 1, 1, 0 },
                           { -1, 1, 0 },
                           { 1, -1, 0 },
                           { -1, -1, 0 },
                           { 1, 0, 1 },
                           { -1, 0, 1 },
                           { 1, 0, -1 },
                           { -1, 0, -1 },
                           { 0, 1, 1 },
                           { 0, -1, 1 },
                           { 0, 1, -1 },
                           { 0, -1, -1 } };

const int permutation[]
    = { 151, 160, 137, 91,  90,  15,  131, 13,  201, 95,  96,  53,  194, 233, 7,   225, 140, 36,  103, 30,
        69,  142, 8,   99,  37,  240, 21,  10,  23,  190, 6,   148, 247, 120, 234, 75,  0,   26,  197, 62,
        94,  252, 219, 203, 117, 35,  11,  32,  57,  177, 33,  88,  237, 149, 56,  87,  174, 20,  125, 136,
        171, 168, 68,  175, 74,  165, 71,  134, 139, 48,  27,  166, 77,  146, 158, 231, 83,  111, 229, 122,
        60,  211, 133, 230, 220, 105, 92,  41,  55,  46,  245, 40,  244, 102, 143, 54,  65,  25,  63,  161,
        1,   216, 80,  73,  209, 76,  132, 187, 208, 89,  18,  169, 200, 196, 135, 130, 116, 188, 159, 86,
        164, 100, 109, 198, 173, 186, 3,   64,  52,  217, 226, 250, 124, 123, 5,   202, 38,  147, 118, 126,
        255, 82,  85,  212, 207, 206, 59,  227, 47,  16,  58,  17,  182, 189, 28,  42,  223, 183, 170, 213,
        119, 248, 152, 2,   44,  154, 163, 70,  221, 153, 101, 155, 167, 43,  172, 9,   129, 22,  39,  253,
        19,  98,  108, 110, 79,  113, 224, 232, 178, 185, 112, 104, 218, 246, 97,  228, 251, 34,  242, 193,
        238, 210, 144, 12,  191, 179, 162, 241, 81,  51,  145, 235, 249, 14,  239, 107, 49,  192, 214, 31,
        181, 199, 106, 157, 184, 84,  204, 176, 115, 121, 50,  45,  127, 4,   150, 254, 138, 236, 205, 93,
        222, 114, 67,  29,  24,  72,  243, 141, 128, 195, 78,  66,  215, 61,  156, 180 };


class GrainEvaluator {
public:
    GrainEvaluator(int offset_x, int offset_y, int full_width, int full_height, double scale, float divgr, int call, int fww, int fhh):
        ox(offset_x),
        oy(offset_y),
        fw(full_width),
        fh(full_height),
        scale(scale)
    {
        simplex_noise_init();
        constexpr float mb = 100.f;// * divgr;
        evaluate_grain_lut(mb, divgr);
    }
    
    // Legacy locallab path. The standalone Grain tool (Effects > Grain) uses
    // the dye-cloud model in grainv3 below.
    void operator()(int isogr, int strengr, int scalegr, float divgr, Imagefloat *lab, bool multithread, int call, int fww, int fhh)
    {
        const double strength = (strengr / 100.0);
        const double octaves = 3.;
        const double wd = std::min(fw, fh);
        const double wdf = std::min(fww, fhh);
        
        const double zoom = (1.0 + 8 * (double(isogr) / GRAIN_SCALE_FACTOR) / 100.0) / 800.0;
        const double s = std::max(scale / 3.0, 1.0) / (double(std::max(scalegr, 1)) / 100.0);
        const int W = lab->getWidth();
        const int H = lab->getHeight();
        float **lab_L = lab->g.ptrs;
        double wddf = wd;
        if (call == 1 || call == 3) {
            wddf = wdf;
        }


#ifdef _OPENMP
#       pragma omp parallel for if (multithread)
#endif
        for (int j = 0; j < H; ++j) {
            double wy = oy + j;
            double y = wy / wddf;
            for (int i = 0; i < W; ++i) {
                double wx = ox + i;
                double x = wx / wddf;
                double noise = simplex_2d_noise(x, y, octaves, zoom) / s;
                lab_L[j][i] += lut_lookup(noise * strength * GRAIN_LIGHTNESS_STRENGTH_SCALE, lab_L[j][i] / 32768.f);
            }
        }
    }

private:
    void simplex_noise_init()
    {
        for(int i = 0; i < 512; i++) perm[i] = permutation[i & 255];
    }

    double dot(const int *g, double x, double y, double z)
    {
        return g[0] * x + g[1] * y + g[2] * z;
    }

    float FASTFLOOR(float x)
    {
        return (x > 0 ? (int)(x) : (int)(x)-1);
    }

    double simplex_noise(double xin, double yin, double zin)
    {
        double n0, n1, n2, n3; // Noise contributions from the four corners
        // Skew the input space to determine which simplex cell we're in
        const double F3 = 1.0 / 3.0;
        const double s = (xin + yin + zin) * F3; // Very nice and simple skew factor for 3D
        const int i = FASTFLOOR(xin + s);
        const int j = FASTFLOOR(yin + s);
        const int k = FASTFLOOR(zin + s);
        const double G3 = 1.0 / 6.0; // Very nice and simple unskew factor, too
        const double t = (i + j + k) * G3;
        const double X0 = i - t; // Unskew the cell origin back to (x,y,z) space
        const double Y0 = j - t;
        const double Z0 = k - t;
        const double x0 = xin - X0; // The x,y,z distances from the cell origin
        const double y0 = yin - Y0;
        const double z0 = zin - Z0;
        // For the 3D case, the simplex shape is a slightly irregular tetrahedron.
        // Determine which simplex we are in.
        int i1, j1, k1; // Offsets for second corner of simplex in (i,j,k) coords
        int i2, j2, k2; // Offsets for third corner of simplex in (i,j,k) coords
        if(x0 >= y0)
        {
            if(y0 >= z0)
            {
                i1 = 1; // X Y Z order
                j1 = 0;
                k1 = 0;
                i2 = 1;
                j2 = 1;
                k2 = 0;
            }
            else if(x0 >= z0)
            {
                i1 = 1; // X Z Y order
                j1 = 0;
                k1 = 0;
                i2 = 1;
                j2 = 0;
                k2 = 1;
            }
            else
            {
                i1 = 0; // Z X Y order
                j1 = 0;
                k1 = 1;
                i2 = 1;
                j2 = 0;
                k2 = 1;
            }
        }
        else // x0<y0
        {
            if(y0 < z0)
            {
                i1 = 0; // Z Y X order
                j1 = 0;
                k1 = 1;
                i2 = 0;
                j2 = 1;
                k2 = 1;
            }
            else if(x0 < z0)
            {
                i1 = 0; // Y Z X order
                j1 = 1;
                k1 = 0;
                i2 = 0;
                j2 = 1;
                k2 = 1;
            }
            else
            {
                i1 = 0; // Y X Z order
                j1 = 1;
                k1 = 0;
                i2 = 1;
                j2 = 1;
                k2 = 0;
            }
        }
        //  A step of (1,0,0) in (i,j,k) means a step of (1-c,-c,-c) in (x,y,z),
        //  a step of (0,1,0) in (i,j,k) means a step of (-c,1-c,-c) in (x,y,z), and
        //  a step of (0,0,1) in (i,j,k) means a step of (-c,-c,1-c) in (x,y,z), where
        //  c = 1/6.
        const double x1 = x0 - i1 + G3; // Offsets for second corner in (x,y,z) coords
        const double y1 = y0 - j1 + G3;
        const double z1 = z0 - k1 + G3;
        const double x2 = x0 - i2 + 2.0 * G3; // Offsets for third corner in (x,y,z) coords
        const double y2 = y0 - j2 + 2.0 * G3;
        const double z2 = z0 - k2 + 2.0 * G3;
        const double x3 = x0 - 1.0 + 3.0 * G3; // Offsets for last corner in (x,y,z) coords
        const double y3 = y0 - 1.0 + 3.0 * G3;
        const double z3 = z0 - 1.0 + 3.0 * G3;
        // Work out the hashed gradient indices of the four simplex corners
        const int ii = i & 255;
        const int jj = j & 255;
        const int kk = k & 255;
        const int gi0 = perm[ii + perm[jj + perm[kk]]] % 12;
        const int gi1 = perm[ii + i1 + perm[jj + j1 + perm[kk + k1]]] % 12;
        const int gi2 = perm[ii + i2 + perm[jj + j2 + perm[kk + k2]]] % 12;
        const int gi3 = perm[ii + 1 + perm[jj + 1 + perm[kk + 1]]] % 12;
        // Calculate the contribution from the four corners
        double t0 = 0.6 - x0 * x0 - y0 * y0 - z0 * z0;
        if(t0 < 0)
            n0 = 0.0;
        else
        {
            t0 *= t0;
            n0 = t0 * t0 * dot(grad3[gi0], x0, y0, z0);
        }
        double t1 = 0.6 - x1 * x1 - y1 * y1 - z1 * z1;
        if(t1 < 0)
            n1 = 0.0;
        else
        {
            t1 *= t1;
            n1 = t1 * t1 * dot(grad3[gi1], x1, y1, z1);
        }
        double t2 = 0.6 - x2 * x2 - y2 * y2 - z2 * z2;
        if(t2 < 0)
            n2 = 0.0;
        else
        {
            t2 *= t2;
            n2 = t2 * t2 * dot(grad3[gi2], x2, y2, z2);
        }
        double t3 = 0.6 - x3 * x3 - y3 * y3 - z3 * z3;
        if(t3 < 0)
            n3 = 0.0;
        else
        {
            t3 *= t3;
            n3 = t3 * t3 * dot(grad3[gi3], x3, y3, z3);
        }
        // Add contributions from each corner to get the final noise value.
        // The result is scaled to stay just inside [-1,1]
        return 32.0 * (n0 + n1 + n2 + n3);
    }

    double simplex_2d_noise(double x, double y, uint32_t octaves, double z)
    {
        double total = 0;

        // parametrization of octaves to match power spectrum of real grain scans
        static double f[] = {0.4910, 0.9441, 1.7280};
        static double a[] = {0.2340, 0.7850, 1.2150};

        for(uint32_t o = 0; o < octaves; o++)
        {
            total += (simplex_noise(x * f[o] / z, y * f[o] / z, o) * a[o]);
        }
        return total;
    }

    float paper_resp(float exposure, float mb, float gp, float divgr)
    {   
        float dived = 1.f;
        if(divgr > 1.8f) {
            dived = 1.f + (divgr - 1.8f);
        }
        const float delta = dived * GRAIN_LUT_DELTA_MAX * expf((mb / 100.0f) * logf(GRAIN_LUT_DELTA_MIN / dived));
        const float density = (1.0f + 2.0f * delta) / (1.0f + expf( (4.0f * gp * (0.5f - exposure)) / (1.0f + 2.0f * delta) )) - delta;
        return density;
    }

    float paper_resp_inverse(float density, float mb, float gp, float divgr)
    {
        float dived = 1.f;
        if(divgr > 1.8f) {
            dived = 1.f + (divgr - 1.8f);
        }
        const float delta =  dived * GRAIN_LUT_DELTA_MAX * expf((mb / 100.0f) * logf(GRAIN_LUT_DELTA_MIN / dived));
        const float exposure = -logf((1.0f + 2.0f * delta) / (density + delta) - 1.0f) * (1.0f + 2.0f * delta) / (4.0f * gp) + 0.5f;
        return exposure;
    }

    void evaluate_grain_lut(const float mb, float divgr)
    {
        for(int i = 0; i < GRAIN_LUT_SIZE; i++)
        {
            for(int j = 0; j < GRAIN_LUT_SIZE; j++)
            {
                float gu = (float)i / (GRAIN_LUT_SIZE - 1) - 0.5;
                float l = (float)j / (GRAIN_LUT_SIZE - 1);
                float divg = divgr; //1.f
                grain_lut[j * GRAIN_LUT_SIZE + i] = 32768.f * (paper_resp(gu + paper_resp_inverse(l, mb, divg * GRAIN_LUT_PAPER_GAMMA, divgr), mb, divg * GRAIN_LUT_PAPER_GAMMA, divgr) - l);
            }
        }
    }

    float lut_lookup(const float x, const float y)
    {
        const float _x = LIM((x + 0.5f) * (GRAIN_LUT_SIZE - 1), 0.f, float(GRAIN_LUT_SIZE - 1));
        const float _y = LIM(y * (GRAIN_LUT_SIZE - 1), 0.f, float(GRAIN_LUT_SIZE - 1));

        const int _x0 = _x < GRAIN_LUT_SIZE - 2 ? _x : GRAIN_LUT_SIZE - 2;
        const int _y0 = _y < GRAIN_LUT_SIZE - 2 ? _y : GRAIN_LUT_SIZE - 2;

        const int _x1 = _x0 + 1;
        const int _y1 = _y0 + 1;

        const float x_diff = _x - _x0;
        const float y_diff = _y - _y0;

        const float l00 = grain_lut[_y0 * GRAIN_LUT_SIZE + _x0];
        const float l01 = grain_lut[_y0 * GRAIN_LUT_SIZE + _x1];
        const float l10 = grain_lut[_y1 * GRAIN_LUT_SIZE + _x0];
        const float l11 = grain_lut[_y1 * GRAIN_LUT_SIZE + _x1];

        const float xy0 = (1.0 - y_diff) * l00 + l10 * y_diff;
        const float xy1 = (1.0 - y_diff) * l01 + l11 * y_diff;
        return xy0 * (1.0f - x_diff) + xy1 * x_diff;
    }

    int ox;
    int oy;
    int fw;
    int fh;
    double scale;
    int perm[512];
    float grain_lut[GRAIN_LUT_SIZE * GRAIN_LUT_SIZE];
};

// ---------------------------------------------------------------------------
// Grain V3: silver clumps and dye clouds, not value noise.
//
// A developed emulsion is a random field of opaque clumps (silver) or soft
// clouds (dye), each a few micrometres across, scattered with Poisson-like
// irregularity and gathering into larger clumps. What a scan or print shows
// is that field integrated by the sampling aperture. This renderer builds it
// literally: on a jittered lattice whose pitch is the grain diameter in
// image pixels (from the film format, the ISO and the Size slider), each
// cell holds a couple of soft blobs with random position, size and signed
// density; a second lattice 2.7x coarser adds the clumping. The blobs are
// splatted into the image, so the cost is a few additions per pixel and the
// pattern is anchored to full-image coordinates: the detail window, the main
// preview and the export show the same grains in the same places.
//
// Previews integrate: an output pixel spanning s full-resolution pixels
// widens every blob by the pixel's own footprint and scales it to keep its
// integral, and once a pixel is larger than a grain the lattice itself
// coarsens with the density of blobs reduced accordingly (Selwyn's law), so
// a zoomed-out view shows the fine, quiet noise a real scan would, never a
// blow-up of the texture.
//
// Structure (V4). A grain you can see is not one crystal but a cluster of
// them, so the texture is built as a cascade rather than a sum of octaves:
// a crystal lattice (finer than the nominal grain) and the grain lattice
// carry the fine texture, and the clump lattice both adds to it and
// modulates its amplitude, which is what makes real grain look gathered and
// intermittent instead of evenly blurred. A fourth, much coarser lattice adds
// the faint mottle every emulsion coating has.
//
// The texture also changes along the tone scale, as it does on film. The
// largest crystals are the most sensitive, so the thinly exposed parts of a
// negative (the print's shadows) hold few, large, isolated grains, and the
// heavily exposed parts hold all of them, small ones included, overlapping.
// So toward the shadows the field is coarser and its histogram leans to
// light specks (lone grains on clear base print lighter); toward the
// highlights it is finer and leans to dark specks (the gaps left in an
// almost continuous deposit).
//
// The field is applied as density: light is multiplied by exp(noise *
// sigma), with sigma following where real granularity lives in the tone
// scale (lighter mid-tones for a negative, whose dense areas print as
// highlights; shadows for reversal film), fading at paper white and in the
// empty shadows of a thin negative.
//
// Colour grain is not a tint laid over grey grain. A colour film has three
// emulsion layers, each with its own crystals and so its own dye clouds, the
// blue-sensitive layer's the coarsest. The Color control sets how far the
// three layers' fields are independent: at 0 they are one field (a silver
// image), at 100 nearly separate. Each layer's field multiplies the light of
// its own primary, so the luminance grain is the weighted sum of the three
// and the colour grain their difference, in the proportion film gives them.
// ---------------------------------------------------------------------------

namespace grainv3 {

inline uint32_t mix(uint32_t h)
{
    h ^= h >> 16;
    h *= 0x7feb352dU;
    h ^= h >> 15;
    h *= 0x846ca68bU;
    h ^= h >> 16;
    return h;
}

inline uint32_t cellHash(int32_t x, int32_t y, uint32_t k, uint32_t seed)
{
    return mix(uint32_t(x) * 0x9E3779B1U ^ mix(uint32_t(y) * 0x85EBCA77U ^ (k * 0xC2B2AE3DU) ^ seed));
}

inline float unitFloat(uint32_t h)
{
    return (h >> 8) * (1.f / 16777216.f);
}

constexpr int GRAINS_PER_CELL = 2;

struct Lattice {
    double cell;     // pitch in full-resolution pixels
    double amp;      // amplitude multiplier
    uint32_t seed;
};

// Accumulate one lattice's blobs over a band of output rows [y0, y0 + rows).
// Output pixel (i, j) sits at full-resolution (ox + (i + .5) * s, oy + (j + .5) * s).
void splat(float* out, int W, int y0, int rows, const Lattice& lattice, double s, double ox, double oy)
{
    const double cell = lattice.cell;
    const double widen = s * s * .25;              // the output pixel's own footprint
    const double reach = std::sqrt(cell * cell + widen);
    const double bandY0 = oy + y0 * s, bandY1 = oy + (y0 + rows) * s;
    const int32_t gy0 = int32_t(std::floor((bandY0 - reach) / cell));
    const int32_t gy1 = int32_t(std::floor((bandY1 + reach) / cell));
    const int32_t gx0 = int32_t(std::floor((ox - reach) / cell));
    const int32_t gx1 = int32_t(std::floor((ox + W * s + reach) / cell));

    // At fit zoom most lattices touch only the two nearest pixel centres
    // per axis. The exact radial test below still decides every contribution.
    const bool compact = reach < s;
    for (int32_t gy = gy0; gy <= gy1; ++gy) {
        for (int32_t gx = gx0; gx <= gx1; ++gx) {
            for (uint32_t k = 0; k < GRAINS_PER_CELL; ++k) {
                const uint32_t h0 = cellHash(gx, gy, k, lattice.seed);
                const uint32_t h1 = mix(h0 ^ 0x68E31DA4U);
                const uint32_t h2 = mix(h0 ^ 0xB5297A4DU);
                const uint32_t h3 = mix(h0 ^ 0x1B56C4E9U);
                const float u0 = unitFloat(h0), u1 = unitFloat(h1), u2 = unitFloat(h2), u3 = unitFloat(h3);
                const double px = (gx + u0) * cell, py = (gy + u1) * cell;
                // Diameter spread: most grains near the nominal size, a few
                // large ones. Bounded at one cell so neighbouring cells suffice.
                const double rad = cell * (.5 + .5 * u2 * u2);
                // Signed density: triangular, slightly heavy toward dense
                // clumps, which is what real granularity histograms show.
                const float t = u3 * 2.f - 1.f;
                const float amp = float(lattice.amp) * (t + .35f * t * std::fabs(t));
                const double r2 = rad * rad + widen;
                const float keep = float(rad * rad / r2);   // integral preserved when widened
                int i0, i1, j0, j1;
                if (compact) {
                    const int x = int(std::floor((px - ox) / s - .5));
                    const int y = int(std::floor((py - oy) / s - .5));
                    i0 = std::max(0, x);
                    i1 = std::min(W - 1, x + 1);
                    j0 = std::max(y0, y);
                    j1 = std::min(y0 + rows - 1, y + 1);
                } else {
                    const double rr = std::sqrt(r2);
                    i0 = std::max(0, int(std::ceil((px - rr - ox) / s - .5)));
                    i1 = std::min(W - 1, int(std::floor((px + rr - ox) / s - .5)));
                    j0 = std::max(y0, int(std::ceil((py - rr - oy) / s - .5)));
                    j1 = std::min(y0 + rows - 1, int(std::floor((py + rr - oy) / s - .5)));
                }
                if (i0 > i1 || j0 > j1) continue;
                const float inv = float(1. / r2);
                for (int j = j0; j <= j1; ++j) {
                    const double dy = oy + (j + .5) * s - py;
                    float* row = out + size_t(j - y0) * W;
                    for (int i = i0; i <= i1; ++i) {
                        const double dx = ox + (i + .5) * s - px;
                        const float q = 1.f - float(dx * dx + dy * dy) * inv;
                        if (q > 0.f) row[i] += amp * keep * q * q;
                    }
                }
            }
        }
    }
}

// Standard deviation of a unit-amplitude lattice at full resolution, so the
// field can be expressed in sigma units. The field is self-similar, so one
// measurement serves every cell size.
float unitSigma()
{
    static const float sigma = [] {
        const int n = 192;
        std::vector<float> patch(size_t(n) * n, 0.f);
        splat(patch.data(), n, 0, n, {6., 1., 0x51A7F00DU}, 1., 0., 0.);
        double sum = 0, sq = 0;
        for (float v : patch) { sum += v; sq += double(v) * v; }
        const double mean = sum / patch.size();
        return float(std::sqrt(std::max(1e-12, sq / patch.size() - mean * mean)));
    }();
    return sigma;
}

// The grain field (the splatted lattices) depends only on where the buffer
// sits in the frame, its scale and the lattices -- not on the picture or the
// strength. A slider tick on any other tool, or on Grain's strength, would
// otherwise redraw an identical field: ~300 ms of every preview pass at fit
// zoom. Kept for the preview and the detail crop; thumbnails (tiny) and
// exports (one pass, too big to hold) draw it band by band as before.
constexpr int FIELD_BAND = 32;
constexpr int FIELD_MAX = 7;

struct FieldKey {
    int width = 0;
    int height = 0;
    int originX = 0;
    int originY = 0;
    double scale = 0.;
    int fields = 0;
    Lattice lattice[FIELD_MAX] = {};

    bool operator==(const FieldKey& o) const
    {
        if (width != o.width || height != o.height || originX != o.originX || originY != o.originY
            || scale != o.scale || fields != o.fields) {
            return false;
        }
        for (int f = 0; f < fields; ++f) {
            if (lattice[f].cell != o.lattice[f].cell || lattice[f].amp != o.lattice[f].amp
                || lattice[f].seed != o.lattice[f].seed) {
                return false;
            }
        }
        return true;
    }
};

// Per-pixel terms before multiplying by strength. Only lightness enters
// these terms. Colour conversion still reads the current a and b every time.
struct GrainTerms {
    float lightness, factor, noise[3];
};

struct GrainField {
    FieldKey key;
    std::mutex termsMutex;
    std::unique_ptr<GrainTerms[]> terms;
    int style = -1;
    float peak = 0.f, clumping = 0.f, independence = 0.f;
    bool valid = false;
    std::vector<float> data;   // `fields` planes of width x height
};

std::mutex fieldCacheMutex;
std::deque<std::shared_ptr<GrainField>> fieldCache;

bool fieldCacheable(int width, int height, int fields)
{
    const double pixels = double(width) * height;
    return pixels >= 256. * 256. && pixels * fields * sizeof(float) <= 64. * 1024 * 1024;
}

// The planes exactly as the banded loop draws them (same bands, so every
// pixel sums its blobs in the same order: bit-identical).
std::shared_ptr<GrainField> grainField(const FieldKey& key, bool multiThread)
{
    {
        std::lock_guard<std::mutex> lock(fieldCacheMutex);
        for (const auto& entry : fieldCache) {
            if (entry->key == key) {
                return entry;
            }
        }
    }

    auto field = std::make_shared<GrainField>();
    field->key = key;
    const int W = key.width, H = key.height;
    const size_t plane = size_t(W) * H;
    field->data.assign(plane * key.fields, 0.f);
    const int bands = (H + FIELD_BAND - 1) / FIELD_BAND;
#ifdef _OPENMP
#   pragma omp parallel for schedule(dynamic) if (multiThread)
#endif
    for (int band = 0; band < bands; ++band) {
        const int y0 = band * FIELD_BAND, rows = std::min(FIELD_BAND, H - y0);
        for (int f = 0; f < key.fields; ++f) {
            splat(field->data.data() + f * plane + size_t(y0) * W, W, y0, rows, key.lattice[f], key.scale,
                  key.originX, key.originY);
        }
    }

    std::lock_guard<std::mutex> lock(fieldCacheMutex);
    fieldCache.push_front(field);
    while (fieldCache.size() > 2) {   // the preview and one detail crop
        fieldCache.pop_back();
    }
    return field;
}

// Where in the tone scale the granularity lives: a hump centred on the
// stock's density peak, reaching well down into the shadows (a thin negative
// printed up is where grain is seen most), short toward white, with a floor
// so the emptiest shadows are not glassily clean.
inline float granularity(float lstar, float peak)
{
    const float d = lstar - peak;
    const float width = d < 0.f ? .50f : .22f;
    const float hump = std::exp(-d * d / (width * width));
    const float paperWhite = 1.f - .85f * LIM((lstar - .88f) / .12f, 0.f, 1.f);
    return (.24f + .76f * hump) * paperWhite;
}

// The field's tails are bounded smoothly: a grain is at most a few times
// denser than its surroundings, and a hard clip would leave flat specks.
inline float soften(float n)
{
    return 3.2f * std::tanh(n * (1.f / 3.2f));
}

inline float labToY(float L)
{
    const float fy = (L * (100.f / 32768.f) + 16.f) / 116.f;
    return fy > 6.f / 29.f ? fy * fy * fy : 3.f * (6.f / 29.f) * (6.f / 29.f) * (fy - 4.f / 29.f);
}

inline float yToLab(float Y)
{
    const float fy = Y > 216.f / 24389.f ? std::cbrt(Y) : (24389.f / 27.f * Y + 16.f) / 116.f;
    return (116.f * fy - 16.f) * (32768.f / 100.f);
}

// Lab (scaled by 327.68) to the linear light of three layer primaries and
// back. The primaries are sRGB's, adapted to D50: close enough to a film's
// three records for the purpose, and the round trip is exact.
inline void labToLayers(float L, float a, float b, float& r, float& g, float& bl)
{
    const auto finv = [](float f) {
        return f > 6.f / 29.f ? f * f * f : 3.f * (6.f / 29.f) * (6.f / 29.f) * (f - 4.f / 29.f);
    };
    const float fy = (L * (100.f / 32768.f) + 16.f) / 116.f;
    const float fx = fy + a * (1.f / (327.68f * 500.f));
    const float fz = fy - b * (1.f / (327.68f * 200.f));
    const float X = .96422f * finv(fx), Y = finv(fy), Z = .82521f * finv(fz);
    r = 3.1338561f * X - 1.6168667f * Y - .4906146f * Z;
    g = -.9787684f * X + 1.9161415f * Y + .0334540f * Z;
    bl = .0719453f * X - .2289914f * Y + 1.4052427f * Z;
}

inline void layersToLab(float r, float g, float bl, float& L, float& a, float& b)
{
    const auto f = [](float v) {
        return v > 216.f / 24389.f ? std::cbrt(v) : (24389.f / 27.f * v + 16.f) / 116.f;
    };
    const float X = .4360747f * r + .3850649f * g + .1430804f * bl;
    const float Y = .2225045f * r + .7168786f * g + .0606169f * bl;
    const float Z = .0139322f * r + .0971045f * g + .7141733f * bl;
    const float fx = f(X / .96422f), fy = f(Y), fz = f(Z / .82521f);
    L = (116.f * fy - 16.f) * (32768.f / 100.f);
    a = 500.f * (fx - fy) * 327.68f;
    b = 200.f * (fy - fz) * 327.68f;
}

// What each style does to the emulsion model.
struct StyleShape {
    float size;        // multiplies the grain diameter
    float amount;      // multiplies sigma
    float crystal;     // multiplies the crystal lattice's weight
    float clump;       // multiplies the clump weight
    float gather;      // multiplies how far clumps modulate the fine texture
    float gatherFloor; // least the fine texture is allowed to fade to
    float skew;        // multiplies the tone-dependent skew
    float toneFloor;   // lifts granularity toward even across the tone scale
};

inline StyleShape styleShape(int style)
{
    switch (style) {
        case GRAIN_PUSHED:
            return {1.6f, 1.4f, .8f, 1.7f, 2.2f, .45f, 1.8f, .35f};
        case GRAIN_SOFT:
            return {2.3f, 1.15f, 0.f, 1.6f, 1.f, .65f, .5f, .2f};
        case GRAIN_RETICULATED:
            return {1.5f, 1.2f, 1.f, 1.f, 1.f, .65f, 1.f, .5f};
        case GRAIN_STIPPLE:
            return {1.15f, 1.5f, 1.3f, .6f, 1.f, .65f, 1.f, .45f};
        default:
            return {1.f, 1.f, 1.f, 1.f, 1.f, .65f, 1.f, 0.f};
    }
}

} // namespace grainv3

} // namespace

int grainStyleFromName(const char* name)
{
    static const char* const names[] = {"film", "pushed", "soft", "reticulated", "stipple", "halftone", "linescreen"};
    for (int k = 0; k < 7; ++k) {
        if (name && !std::strcmp(name, names[k])) {
            return k;
        }
    }
    return GRAIN_FILM;
}


void ImProcFunctions::filmGrain(Imagefloat *rgb, int isogr, int strengr, int scalegr, float divgr, int bfw, int bfh, int call, int fw, int fh)
{
    if (settings->verbose) {
        printf("iso=%i strength=%i scale=%i gamma=%f\n", isogr, strengr, scalegr, divgr);
    }

    GrainEvaluator ge(0, 0, bfw, bfh, scale, divgr, call, fw, fh);
    ge(isogr, strengr, scalegr, divgr, rgb, multiThread, call, fw, fh);
}

void ImProcFunctions::filmGrainV2(Imagefloat *lab, int isogr, int strengr, int scalegr, int colorgr,
                                  int originX, int originY, double oscale, int fullW, int fullH,
                                  const GrainCharacter &character)
{
    filmGrainPlanes(lab->g.ptrs, lab->r.ptrs, lab->b.ptrs, lab->getWidth(), lab->getHeight(), true,
                    isogr, strengr, scalegr, colorgr, originX, originY, oscale, fullW, fullH, character);
}

static bool renderGrainPlanes(float **planeL, float **planeA, float **planeB, int W, int H, bool chroma,
                              int isogr, int strengr, int scalegr, int colorgr,
                              int originX, int originY, double oscale, int fullW, int fullH,
                              const GrainCharacter& character, bool multiThread, bool keepTerms,
                              const std::function<bool()>& superseded)
{
    using namespace grainv3;
    if (W <= 0 || H <= 0 || strengr <= 0) return true;
    const double s = std::max(oscale, 1.);
    const double wd = std::max(1, std::min(fullW, fullH));

    // Grain diameter: micrometres on a 35 mm frame (24 mm short side), from
    // the ISO slider. Fine-grained slow film near 8 um, the fastest about 23:
    // what is seen as grain is a cluster of crystals, and clusters level off.
    const double micrometres = (5. + 3.2 * std::pow(std::max(isogr, 20) / 100., .42))
                               * (std::max(scalegr, 10) / 100.) * std::max(.25f, character.sizeMul);
    const StyleShape shape = styleShape(character.style);

    if (character.style == GRAIN_HALFTONE || character.style == GRAIN_LINESCREEN) {
        // A printer's screen, not grain: the tone becomes the size of an ink
        // dot (or the width of an ink line) on a 45 degree lattice anchored to
        // the full image. Its pitch follows the grain size, nine diameters:
        // about 250 dots across the short side at ISO 400, 40 at the coarsest.
        const double pitch = std::max(3., micrometres * 9. * wd / 24000.);
        const float amount = std::min(strengr / 100.f, 1.f);
        const float drain = LIM(strengr / 100.f - 1.f, 0.f, 1.f);     // past 100 the colour goes too
        // A preview too small to hold the dots shows the tone they average to.
        const float fade = LIM(float(pitch / s - 2.) * .5f, 0.f, 1.f) * amount;
        const float edge = LIM(float(1.6 * s / pitch), .04f, .5f);
        const bool lines = character.style == GRAIN_LINESCREEN;
        const double k = 2. * RT_PI / pitch * std::sqrt(.5);
        constexpr float PAPER = .96f * 32768.f, INK = .06f * 32768.f;
        float **pL = planeL, **pa = planeA, **pb = planeB;
#ifdef _OPENMP
#       pragma omp parallel for schedule(static) if (multiThread)
#endif
        for (int j = 0; j < H; ++j) {
            const double fy = originY + (j + .5) * s;
            for (int i = 0; i < W; ++i) {
                const double fx = originX + (i + .5) * s;
                const float u = float((fx + fy) * k), v = float((fy - fx) * k);
                const float screen = lines ? .5f + .5f * std::cos(u) : .5f + .25f * (std::cos(u) + std::cos(v));
                const float dark = 1.f - LIM(pL[j][i] / 32768.f, 0.f, 1.f);
                const float ink = LIM((dark - screen) / (2.f * edge) + .5f, 0.f, 1.f);
                pL[j][i] += (PAPER + (INK - PAPER) * ink - pL[j][i]) * fade;
                if (chroma) {
                    const float keep = 1.f - drain * fade;
                    pa[j][i] *= keep;
                    pb[j][i] *= keep;
                }
            }
        }
        return true;
    }

    const double cell = std::max(.75, micrometres * shape.size * wd / 24000.);
    const float sigmaUnit = unitSigma();

    // Once an output pixel outspans a grain the lattice follows the pixel
    // and the blob density drops with it: Selwyn's law for the integrated
    // texture, applied to how the field is built rather than as a fudge on
    // the result.
    const auto lattice = [&](double pitch, double amplitude, uint32_t seed) {
        const double effective = std::max(pitch, s * .5);
        return Lattice{effective, amplitude * (pitch / effective) / sigmaUnit, seed};
    };
    const float clumping = LIM(character.clumping, 0.f, 1.f);
    // Crystals, grains, clumps, coating mottle. Each lattice is unit variance;
    // they are weighted and normalised per pixel below, because the weights
    // follow the tone scale.
    const Lattice crystal = lattice(cell / 2.2, 1., 0x3C6EF372U);
    const Lattice fine = lattice(cell, 1., 0x12345678U);
    const Lattice clump = lattice(cell * 2.7, 1., 0x9ABCDEF0U);
    const Lattice mottle = lattice(cell * 7.5, 1., 0x7F4A7C15U);
    const bool colour = colorgr > 0 && !character.mono && character.chroma > 0.f;
    // Dye clouds are larger than the crystals that made them, the
    // blue-sensitive layer's the largest.
    const Lattice dyeR = lattice(cell * 1.3, 1., 0x56789ABCU);
    const Lattice dyeG = lattice(cell * 1.5, 1., 0x2468ACE0U);
    const Lattice dyeB = lattice(cell * 2.0, 1., 0x0F1E2D3CU);

    const float strength = strengr / 100.f;
    const float sigma = strength * .26f * std::max(.1f, character.gain) * shape.amount;
    // How far the three colour layers go their own way.
    const float independence = colour ? LIM(colorgr / 100.f * character.chroma * .55f, 0.f, .9f) : 0.f;
    const float shared = std::sqrt(1.f - independence * independence);
    const float peak = LIM(character.densityPeak, .1f, .9f);

    float **lab_L = planeL;
    float **lab_a = planeA;
    float **lab_b = planeB;
    constexpr int BAND = FIELD_BAND;
    const int bands = (H + BAND - 1) / BAND;
    const int fields = colour ? 7 : 4;

    const bool trace = edittrace::enabled();
    using Clock = std::chrono::steady_clock;
    const auto start = trace ? Clock::now() : Clock::time_point{};
    std::shared_ptr<GrainField> cached;
    if (fieldCacheable(W, H, fields)) {
        FieldKey key;
        key.width = W;
        key.height = H;
        key.originX = originX;
        key.originY = originY;
        key.scale = s;
        key.fields = fields;
        const Lattice all[FIELD_MAX] = {crystal, fine, clump, mottle, dyeR, dyeG, dyeB};
        for (int f = 0; f < fields; ++f) {
            key.lattice[f] = all[f];
        }
        cached = grainField(key, multiThread);
    }
    const auto built = trace ? Clock::now() : Clock::time_point{};
    const size_t fieldPlane = size_t(W) * H;
    // Never wait behind another renderer or retain full-resolution terms.
    // Limit to 32 MiB per preview in the existing two-entry field cache.
    std::unique_lock<std::mutex> lease;
    GrainTerms* terms = nullptr;
    bool reuse = false;
    if (keepTerms && cached && s > 1. && fieldPlane * sizeof(GrainTerms) <= 32 * 1024 * 1024
            && !std::getenv("STEEP_NO_GRAIN_TERMS")) {
        lease = std::unique_lock<std::mutex>(cached->termsMutex, std::try_to_lock);
        if (lease) {
            if (!cached->terms) {
                cached->terms.reset(new (std::nothrow) GrainTerms[fieldPlane]);
            }
            terms = cached->terms.get();
            reuse = terms && cached->valid && cached->peak == peak && cached->clumping == clumping
                && cached->style == character.style && cached->independence == independence;
            cached->valid = false;
            cached->peak = peak;
            cached->clumping = clumping;
            cached->style = character.style;
            cached->independence = independence;
        }
    }

    std::atomic<bool> cancelled{false};
    size_t hits = 0;
#ifdef _OPENMP
#   pragma omp parallel if (multiThread) reduction(+:hits)
#endif
    {
        std::vector<float> buffer(cached ? 0 : size_t(fields) * BAND * W);
#ifdef _OPENMP
#       pragma omp for schedule(dynamic)
#endif
        for (int band = 0; band < bands; ++band) {
            // Only the calling thread may inspect the coordinator. Other
            // workers read its decision at the same band boundaries.
            if (superseded) {
#ifdef _OPENMP
                if (omp_get_thread_num() == 0)
#endif
                {
                    if (superseded()) cancelled.store(true, std::memory_order_relaxed);
                }
                if (cancelled.load(std::memory_order_relaxed)) continue;
            }
            const int y0 = band * BAND, rows = std::min(BAND, H - y0);
            const float* fieldCrystal;
            const float* fieldFine;
            const float* fieldClump;
            const float* fieldMottle;
            const float* fieldR = nullptr;
            const float* fieldG = nullptr;
            const float* fieldB = nullptr;
            if (cached) {
                // Each plane from this band's first row on.
                const float* base = cached->data.data() + size_t(y0) * W;
                fieldCrystal = base;
                fieldFine = base + fieldPlane;
                fieldClump = base + 2 * fieldPlane;
                fieldMottle = base + 3 * fieldPlane;
                if (colour) {
                    fieldR = base + 4 * fieldPlane;
                    fieldG = base + 5 * fieldPlane;
                    fieldB = base + 6 * fieldPlane;
                }
            } else {
                std::fill(buffer.begin(), buffer.end(), 0.f);
                const size_t plane = size_t(BAND) * W;
                float* const bufCrystal = buffer.data();
                float* const bufFine = bufCrystal + plane;
                float* const bufClump = bufFine + plane;
                float* const bufMottle = bufClump + plane;
                splat(bufCrystal, W, y0, rows, crystal, s, originX, originY);
                splat(bufFine, W, y0, rows, fine, s, originX, originY);
                splat(bufClump, W, y0, rows, clump, s, originX, originY);
                splat(bufMottle, W, y0, rows, mottle, s, originX, originY);
                fieldCrystal = bufCrystal;
                fieldFine = bufFine;
                fieldClump = bufClump;
                fieldMottle = bufMottle;
                if (colour) {
                    float* const bufR = bufMottle + plane;
                    float* const bufG = bufR + plane;
                    float* const bufB = bufG + plane;
                    splat(bufR, W, y0, rows, dyeR, s, originX, originY);
                    splat(bufG, W, y0, rows, dyeG, s, originX, originY);
                    splat(bufB, W, y0, rows, dyeB, s, originX, originY);
                    fieldR = bufR;
                    fieldG = bufG;
                    fieldB = bufB;
                }
            }
            for (int j = y0; j < y0 + rows; ++j) {
                const size_t row = size_t(j - y0) * W;
                for (int i = 0; i < W; ++i) {
                    const float L = lab_L[j][i];
                    auto* item = terms ? &terms[size_t(j) * W + i] : nullptr;
                    GrainTerms local{};
                    if (!item) {
                        item = &local;
                    }
                    if (!reuse || std::memcmp(&item->lightness, &L, sizeof(float)) != 0) {
                        item->lightness = L;
                        const float lstar = LIM(L / 32768.f, 0.f, 1.2f);
                        const float tone = std::min(lstar, 1.f);
                        item->factor = shape.toneFloor + (1.f - shape.toneFloor) * granularity(lstar, peak);

                        // Coarse and gathered in the shadows, fine in the highlights.
                        const float wCrystal = (.75f + .7f * tone) * shape.crystal;
                        const float wClump = clumping * (.6f - .3f * tone) * shape.clump;
                        const float wGather = (.08f + .25f * clumping) * (1.2f - .4f * tone) * shape.gather;
                        const float wMottle = .08f * (1.3f - .6f * tone);
                        const float c = fieldClump[row + i];
                        const float gather = std::max(shape.gatherFloor, 1.f + wGather * c);
                        const float texture = (wCrystal * fieldCrystal[row + i] + fieldFine[row + i])
                                              / std::sqrt(1.f + wCrystal * wCrystal);
                        const float norm = 1.f / std::sqrt(1.f + wGather * wGather + wClump * wClump + wMottle * wMottle);
                        float n = (texture * gather + wClump * c + wMottle * fieldMottle[row + i]) * norm;
                        // Lone light grains in the shadows, dark gaps in the highlights.
                        const float skew = (.055f * (1.f - 2.f * tone) - .02f) * shape.skew;

                        if (character.style == GRAIN_RETICULATED) {
                            // Gelatin that has wrinkled: plates of even density
                            // divided by dark creases, which run where the clump
                            // field crosses zero. The grain rides on top.
                            const float crease = 1.f - std::min(1.f, std::fabs(c) * 1.5f);
                            n = .55f * n - 2.6f * (crease * crease * crease - .22f);
                        } else if (character.style == GRAIN_STIPPLE) {
                            // Two tones only: every grain fully developed or not at all.
                            n = 2.2f * std::tanh(n * 2.5f);
                        }

                        if (!colour) {
                            item->noise[0] = soften(n + skew * (n * n - 1.f));
                        } else {
                            const float own[3] = {fieldR[row + i], fieldG[row + i], fieldB[row + i]};
                            const float dyeNorm = std::sqrt(1.f + wGather * wGather);
                            const float common = shared * n;
                            for (int k = 0; k < 3; ++k) {
                                const float v = common + independence * own[k] * gather / dyeNorm;
                                item->noise[k] = soften(v + skew * (v * v - 1.f));
                            }
                        }
                    } else if (trace) {
                        ++hits;
                    }

                    const float g = item->factor * sigma;
                    if (!colour) {
                        const float Y = labToY(L);
                        if (Y > 0.f) {
                            lab_L[j][i] = yToLab(Y * std::exp(item->noise[0] * g));
                        }
                        continue;
                    }

                    float layer[3];
                    labToLayers(L, lab_a[j][i], lab_b[j][i], layer[0], layer[1], layer[2]);
                    // The blue-sensitive layer is the fastest and the grainiest.
                    constexpr float layerGain[3] = {1.f, 1.f, 1.25f};
                    for (int k = 0; k < 3; ++k) {
                        layer[k] *= std::exp(item->noise[k] * g * layerGain[k]);
                    }
                    layersToLab(layer[0], layer[1], layer[2], lab_L[j][i], lab_a[j][i], lab_b[j][i]);
                }
            }
        }
    }
    if (cancelled.load(std::memory_order_relaxed)) {
        return false;
    }
    if (terms) {
        cached->valid = true;
    }
    if (trace) {
        using Ms = std::chrono::duration<double, std::milli>;
        edittrace::logf("grain size=%dx%d field=%.2fms apply=%.2fms terms=%d hits=%llu/%llu", W, H,
                        Ms(built - start).count(), Ms(Clock::now() - built).count(), int(reuse),
                        static_cast<unsigned long long>(hits), static_cast<unsigned long long>(fieldPlane));
    }
    return true;
}

void ImProcFunctions::filmGrainPlanes(float **planeL, float **planeA, float **planeB, int W, int H, bool chroma,
                                      int isogr, int strengr, int scalegr, int colorgr,
                                      int originX, int originY, double oscale, int fullW, int fullH,
                                      const GrainCharacter &character)
{
    renderGrainPlanes(planeL, planeA, planeB, W, H, chroma, isogr, strengr, scalegr, colorgr,
                      originX, originY, oscale, fullW, fullH, character, multiThread, true, {});
}

bool applyGrainEffect(LabImage& lab, const procparams::GrainParams& params, int fw, int fh,
                      int originX, int originY, double oscale, const procparams::FilmPresetsParams* film,
                      bool multiThread, bool keepTerms, const std::function<bool()>& superseded)
{
    if (!params.enabled || params.strength == 0) return true;
    GrainCharacter character = film ? filmGrainCharacter(*film) : GrainCharacter();
    character.style = grainStyleFromName(params.style.c_str());
    return renderGrainPlanes(lab.L, lab.a, lab.b, lab.W, lab.H, params.color > 0, params.iso, params.strength,
                             params.scale, params.color, originX, originY, oscale, fw, fh, character,
                             multiThread, keepTerms, superseded);
}

} // namespace rtengine
