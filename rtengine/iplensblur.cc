/* -*- C++ -*-
 *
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

#include "float4.h"
#include "improcfun.h"
#include "lenspreview.h"
#include "array2D.h"
#include "color.h"
#include "gauss.h"
#include "imagefloat.h"
#include "labimage.h"
#include "lenscharacter.h"
#include "partnerdepthstore.h"
#include "procparams.h"
#include "rt_math.h"
#include "sleef.h"

#include <cmath>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <vector>

#ifdef _OPENMP
#include <omp.h>
#endif

using namespace rtengine;
using namespace rtengine::procparams;

namespace
{

// Largest aperture radius gathered at the working resolution; anything wider
// is blurred on a box-reduced grid so the tap count stays bounded (~120) and
// a preview pass costs the same at any amount.
constexpr float kMaxGatherRadius = 6.f;

struct Tap {
    int dx;
    int dy;
    float w;
    std::ptrdiff_t offset;   // into the interleaved working grid
};

int bladeCount(const Glib::ustring &shape)
{
    if (shape == "5blade") {
        return 5;
    } else if (shape == "6blade") {
        return 6;
    } else if (shape == "7blade") {
        return 7;
    } else if (shape == "8blade") {
        return 8;
    }

    return 0;
}

// The aperture as a flat kernel: a disc, or a regular n-gon of the same area
// (so switching shape does not change the blur's strength), turned a little
// off square the way stopped-down blades sit. Edges are antialiased by
// coverage so small kernels do not alias into crosses.
std::vector<Tap> apertureKernel(float radius, int blades)
{
    std::vector<Tap> taps;
    float circumradius = radius;
    float inradius = radius;
    float sector = 0.f;
    constexpr float rotation = RT_PI_F / 12.f;

    if (blades >= 3) {
        const float n = blades;
        circumradius = radius * std::sqrt(2.f * RT_PI_F / (n * std::sin(2.f * RT_PI_F / n)));
        inradius = circumradius * std::cos(RT_PI_F / n);
        sector = 2.f * RT_PI_F / n;
    }

    const int extent = static_cast<int>(std::ceil(circumradius + 0.5f));

    for (int dy = -extent; dy <= extent; ++dy) {
        for (int dx = -extent; dx <= extent; ++dx) {
            const float d = std::sqrt(static_cast<float>(dx * dx + dy * dy));
            float edge = radius;

            if (blades >= 3) {
                const float theta = std::atan2(static_cast<float>(dy), static_cast<float>(dx)) - rotation;
                const float t = theta - sector * std::floor(theta / sector) - 0.5f * sector;
                edge = inradius / std::cos(t);
            }

            const float coverage = rtengine::LIM01(edge - d + 0.5f);

            if (coverage > 0.f) {
                taps.push_back({dx, dy, coverage, 0});
            }
        }
    }

    if (taps.empty()) {
        taps.push_back({0, 0, 1.f, 0});
    }

    return taps;
}

// The look Lens Blur had before the depth model (LensBlurParams::model 1):
// one blur radius for the frame, cross-faded with the sharp picture by
// distance from the focus depth, brightness standing in for distance when
// there is no map. Kept so a photo edited with it does not change.
void legacyLensBlur(LabImage *lab, const LensBlurParams &params, int fw, int fh,
                    int originX, int originY, double scale, const PartnerDepth *depth)
{

    const int W = lab->W;
    const int H = lab->H;
    const double s = std::max(scale, 1e-3);

    // Defined on the full frame and mapped into this buffer, so the fit
    // preview, a 1:1 tile, a thumbnail and the export agree. The aperture
    // radius is 4 x amount full-resolution pixels: a disc whose spread matches
    // the old Gaussian (sigma 2 x amount), so an export keeps its strength.
    const double fullW = fw > 0 ? fw : W * s;
    const double fullH = fh > 0 ? fh : H * s;
    const float radius = static_cast<float>(params.amount * 4.0 / s);

    if (radius < 0.6f) {
        return;
    }

    // Full defocus from half way up; below that the sharp image shows through.
    const float mix = std::min(1.f, static_cast<float>(params.amount / 50.0));
    const float focus = params.depth / 100.f;
    const float transRange = std::max(params.range / 100.f, 0.01f);
    const bool focusRange = params.depth > 0 || params.range < 100;
    const float cateye = params.cateye / 100.f;
    const bool useDepth = depth && depth->valid();

    // Cat eye ramps toward the corners of the frame, not of this buffer.
    const double cx = fullW * 0.5;
    const double cy = fullH * 0.5;
    const double maxDist = std::max(1.0, std::sqrt(cx * cx + cy * cy));

    // Per pixel: how defocused it is (blend), and how much it may lend to
    // its neighbours' discs. With a real depth map an in-focus subject must
    // not bleed into the background behind it; a luminance proxy would only
    // bias the colour, so it lends evenly.
    std::vector<float> blend(static_cast<size_t>(W) * H);
    std::vector<float> lend(useDepth ? static_cast<size_t>(W) * H : 0);

#ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 16)
#endif
    for (int y = 0; y < H; ++y) {
        const double fy = originY + y * s;

        for (int x = 0; x < W; ++x) {
            const double fx = originX + x * s;
            float focusTerm = 1.f;

            if (focusRange) {
                float z = useDepth ? depth->sample(static_cast<float>(fx), static_cast<float>(fy)) : -1.f;

                if (z < 0.f) {
                    z = rtengine::LIM01(lab->L[y][x] / 32768.f);
                }

                focusTerm = std::min(1.f, std::fabs(z - focus) / transRange);
            }

            float catTerm = 1.f;

            if (cateye > 0.f) {
                const float dist = static_cast<float>(std::sqrt((fx - cx) * (fx - cx) + (fy - cy) * (fy - cy)) / maxDist);
                catTerm = 1.f - 0.7f * cateye + 0.7f * cateye * dist;
            }

            const size_t i = static_cast<size_t>(y) * W + x;
            blend[i] = rtengine::LIM01(mix * catTerm * focusTerm);

            if (useDepth) {
                lend[i] = 0.05f + focusTerm;
            }
        }
    }

    // Working grid: box-reduce by `factor` so the aperture fits the tap
    // budget. Each cell holds weighted sums of linear XYZ and the weight, so
    // a lone highlight keeps its share of energy at any reduction.
    const int factor = std::max(1, static_cast<int>(std::ceil(radius / kMaxGatherRadius)));
    const int sw = (W + factor - 1) / factor;
    const int sh = (H + factor - 1) / factor;
    const float smallRadius = radius / factor;

    // Bokeh boost: highlights weigh more in every disc they fall into, so a
    // bright point opens into a bright aperture shape instead of averaging
    // away. Keyed to linear Y, not L*.
    const float boost = static_cast<float>(params.bokeh / 100.0) * 24.f;

    std::vector<float> grid(static_cast<size_t>(sw) * sh * 4, 0.f);

#ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 4)
#endif
    for (int gy = 0; gy < sh; ++gy) {
        const int y0 = gy * factor;
        const int y1 = std::min(H, y0 + factor);

        for (int gx = 0; gx < sw; ++gx) {
            const int x0 = gx * factor;
            const int x1 = std::min(W, x0 + factor);
            float sx = 0.f, sy = 0.f, sz = 0.f, wsum = 0.f;

            for (int y = y0; y < y1; ++y) {
                for (int x = x0; x < x1; ++x) {
                    float X, Y, Z;
                    Color::Lab2XYZ(lab->L[y][x], lab->a[y][x], lab->b[y][x], X, Y, Z);
                    const float h = std::min(8.f, std::max(0.f, (Y / 65535.f - 0.45f) / 0.55f));
                    float w = 1.f + boost * h * h;

                    if (useDepth) {
                        w *= lend[static_cast<size_t>(y) * W + x];
                    }

                    sx += w * X;
                    sy += w * Y;
                    sz += w * Z;
                    wsum += w;
                }
            }

            float *cell = &grid[(static_cast<size_t>(gy) * sw + gx) * 4];
            cell[0] = sx;
            cell[1] = sy;
            cell[2] = sz;
            cell[3] = wsum;
        }
    }

    std::vector<Tap> taps = apertureKernel(smallRadius, bladeCount(params.shape));
    int extent = 0;

    for (auto &t : taps) {
        t.offset = (static_cast<std::ptrdiff_t>(t.dy) * sw + t.dx) * 4;
        extent = std::max(extent, std::max(std::abs(t.dx), std::abs(t.dy)));
    }

    // Gather: each cell is the weighted mean of the aperture around it.
    std::vector<float> blurred(static_cast<size_t>(sw) * sh * 3);

#ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 4)
#endif
    for (int gy = 0; gy < sh; ++gy) {
        const bool rowInside = gy >= extent && gy < sh - extent;

        for (int gx = 0; gx < sw; ++gx) {
            const size_t ci = static_cast<size_t>(gy) * sw + gx;
            const float *centre = &grid[ci * 4];
            float ax = 0.f, ay = 0.f, az = 0.f, aw = 0.f;

            if (rowInside && gx >= extent && gx < sw - extent) {
                for (const auto &t : taps) {
                    const float *p = centre + t.offset;
                    ax += t.w * p[0];
                    ay += t.w * p[1];
                    az += t.w * p[2];
                    aw += t.w * p[3];
                }
            } else {
                // Outside the buffer contributes nothing; the mean
                // renormalises over what is there.
                for (const auto &t : taps) {
                    const int xx = gx + t.dx;
                    const int yy = gy + t.dy;

                    if (xx < 0 || yy < 0 || xx >= sw || yy >= sh) {
                        continue;
                    }

                    const float *p = &grid[(static_cast<size_t>(yy) * sw + xx) * 4];
                    ax += t.w * p[0];
                    ay += t.w * p[1];
                    az += t.w * p[2];
                    aw += t.w * p[3];
                }
            }

            float *out = &blurred[ci * 3];

            if (aw > 0.f) {
                out[0] = ax / aw;
                out[1] = ay / aw;
                out[2] = az / aw;
            } else {
                const float cw = std::max(centre[3], 1e-6f);
                out[0] = centre[0] / cw;
                out[1] = centre[1] / cw;
                out[2] = centre[2] / cw;
            }
        }
    }

    // Back to full resolution (bilinear), back to Lab, blended by how far
    // each pixel sits from the focus plane. L, a and b move together, so
    // colour edges defocus with the tones.
    const float invFactor = 1.f / factor;

#ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 16)
#endif
    for (int y = 0; y < H; ++y) {
        const float v = std::max(0.f, std::min(static_cast<float>(sh - 1), (y + 0.5f) * invFactor - 0.5f));
        const int r0 = static_cast<int>(v);
        const int r1 = std::min(r0 + 1, sh - 1);
        const float fv = v - r0;

        for (int x = 0; x < W; ++x) {
            const float m = blend[static_cast<size_t>(y) * W + x];

            if (m <= 1e-4f) {
                continue;
            }

            const float u = std::max(0.f, std::min(static_cast<float>(sw - 1), (x + 0.5f) * invFactor - 0.5f));
            const int c0 = static_cast<int>(u);
            const int c1 = std::min(c0 + 1, sw - 1);
            const float fu = u - c0;

            const float *p00 = &blurred[(static_cast<size_t>(r0) * sw + c0) * 3];
            const float *p01 = &blurred[(static_cast<size_t>(r0) * sw + c1) * 3];
            const float *p10 = &blurred[(static_cast<size_t>(r1) * sw + c0) * 3];
            const float *p11 = &blurred[(static_cast<size_t>(r1) * sw + c1) * 3];
            float xyz[3];

            for (int c = 0; c < 3; ++c) {
                const float top = p00[c] + fu * (p01[c] - p00[c]);
                const float bottom = p10[c] + fu * (p11[c] - p10[c]);
                xyz[c] = top + fv * (bottom - top);
            }

            float L, a, b;
            Color::XYZ2Lab(xyz[0], xyz[1], xyz[2], L, a, b);

            lab->L[y][x] += m * (L - lab->L[y][x]);
            lab->a[y][x] += m * (a - lab->a[y][x]);
            lab->b[y][x] += m * (b - lab->b[y][x]);
        }
    }
}

// --- Depth model ------------------------------------------------------------
//
// Every pixel gets its own blur radius from the scene depth map (thin lens:
// the disc grows with the difference in inverse distance from the focus
// plane), and the picture is rebuilt from layers of equal blur, far to near:
//
//   - a layer is the pixels whose radius sits near the layer's own, with
//     soft membership between neighbouring layers, blurred by that radius
//     with the lens's aperture kernel;
//   - a layer covers everything at its own distance *or nearer*, and takes
//     its colour only from its own pixels. So a blurred background runs on
//     behind a sharp subject instead of picking up the subject's colour,
//     the subject's outline stays sharp, and a blurred foreground spreads
//     over what is behind it.
//
// Wide layers are blurred on a box-reduced grid so the tap count per cell
// stays bounded; the work is done in bands of rows to keep memory at a few
// megabytes per thread whatever the size of the picture.
//
// It works on the scene-linear working image, after the geometric transform
// (the depth map is of that frame) and before local adjustments and every
// tone curve: light adds up as it does through a lens, and a highlight
// spreads the energy it had before the curve's shoulder flattened it.

constexpr float kLayerGatherRadius = 7.f;
constexpr float kLayerGatherMax = 20.f;
constexpr int kZonesX = 12;
constexpr int kZonesY = 8;
constexpr int kBandRows = 64;

struct LensTap {
    int dx;
    int dy;
    float w;    // green kernel (also the weight and the coverage)
    float wc;   // red and blue kernel: differs under longitudinal colour.
                // Scaled to the green kernel's total, so both add up alike.
};

// Weight of the aperture at (px, py) cells from the disc's centre.
// (shiftX, shiftY) is the cat eye's displacement: the aperture and the rim
// that clips it off axis sit half of it either side of the centre.
float apertureWeight(float px, float py, float radius, const lenscharacter::Traits &t, float edge,
                     float shiftX, float shiftY)
{
    px *= t.squeeze;

    const float ax = px - 0.5f * shiftX;
    const float ay = py - 0.5f * shiftY;
    const float d = std::sqrt(ax * ax + ay * ay);
    float rim = radius;

    if (t.blades >= 3 && t.roundness < 0.999f) {
        constexpr float rotation = RT_PI_F / 12.f;
        const float n = t.blades;
        const float circumradius = radius * std::sqrt(2.f * RT_PI_F / (n * std::sin(2.f * RT_PI_F / n)));
        const float inradius = circumradius * std::cos(RT_PI_F / n);
        const float sector = 2.f * RT_PI_F / n;
        const float theta = std::atan2(ay, ax) - rotation;
        const float a = theta - sector * std::floor(theta / sector) - 0.5f * sector;
        const float polygon = inradius / std::cos(a);
        rim = polygon + std::max(0.f, t.roundness) * (radius - polygon);
    }

    float coverage = rtengine::LIM01(rim - d + 0.5f);

    if (coverage <= 0.f) {
        return 0.f;
    }

    if (shiftX != 0.f || shiftY != 0.f) {
        const float bx = px + 0.5f * shiftX;
        const float by = py + 0.5f * shiftY;
        coverage = std::min(coverage, rtengine::LIM01(radius - std::sqrt(bx * bx + by * by) + 0.5f));

        if (coverage <= 0.f) {
            return 0.f;
        }
    }

    if (t.obstruction > 0.f) {
        coverage *= rtengine::LIM01(d - t.obstruction * rim + 0.5f);

        if (coverage <= 0.f) {
            return 0.f;
        }
    }

    const float rho = std::min(1.f, d / std::max(rim, 1e-3f));
    float profile = 1.f;

    if (edge > 0.f) {
        // Over-corrected: light piles up at the rim (soap bubble at 1).
        const float r2 = rho * rho;
        const float r8 = r2 * r2 * r2 * r2;
        profile = (1.f - 0.5f * edge) + 3.5f * edge * r8;
    } else if (edge < 0.f) {
        // Under-corrected or apodised: the disc fades toward its edge.
        profile = std::pow(std::max(0.f, 1.f - rho * rho), -2.5f * edge) + 0.02f;
    }

    return coverage * profile;
}

// The disc of one layer at one place in the frame. (hx, hy) points from the
// frame centre to that place, length 1 at the corner; `back` is behind focus.
// `fringeGain` (0..1) scales the colour fringe: see compositeLayer.
std::vector<LensTap> lensKernel(float radius, const lenscharacter::Traits &t, bool back, float hx, float hy,
                                float fringeGain)
{
    std::vector<LensTap> taps;

    if (radius < 0.5f) {
        taps.push_back({0, 0, 1.f, 1.f});
        return taps;
    }

    const float edge = back ? t.edge : t.frontEdge;
    const float shift = 0.9f * t.catEye * radius;
    const float shiftX = shift * hx;
    const float shiftY = shift * hy;
    // Longitudinal colour: behind focus green focuses longer, so its disc is
    // the larger and rims the highlight green; in front it is the smaller.
    //
    // Red and blue are not one wavelength each: their discs are a spread of
    // sizes from green's own to twice the mean difference. Two hard discs
    // of different size leave a hard ring of pure green around every bright
    // edge; the spread gives the graded tint a lens does.
    const float colourShift = 0.07f * t.fringe * fringeGain * (back ? -1.f : 1.f);
    constexpr int kSpread = 5;
    // Equal-area polygons reach beyond the circular radius. Cover
    // their vertices too, including the widest colour channel.
    float outer = radius;
    if (t.blades >= 3 && t.roundness < .999f) {
        const float n = t.blades;
        const float vertex = radius * std::sqrt(2.f*RT_PI_F / (n*std::sin(2.f*RT_PI_F/n)));
        outer += (vertex-radius) * (1.f-std::max(0.f,t.roundness));
    }
    const float reach = outer * std::max(1.f, 1.f + 2.f * colourShift)
                        + 0.5f * std::sqrt(shiftX * shiftX + shiftY * shiftY);
    const int extent = static_cast<int>(std::ceil(reach + 1.f));
    const bool fringed = std::fabs(colourShift) > 1e-4f;
    double total = 0.0;
    double totalColour = 0.0;

    for (int dy = -extent; dy <= extent; ++dy) {
        for (int dx = -extent; dx <= extent; ++dx) {
            const float w = apertureWeight(dx, dy, radius, t, edge, shiftX, shiftY);
            float wc = w;

            if (fringed) {
                wc = 0.f;

                for (int k = 0; k < kSpread; ++k) {
                    const float scale = 1.f + colourShift * (2.f * (k + 0.5f) / kSpread);
                    // The same light over a disc of another size.
                    wc += apertureWeight(dx / scale, dy / scale, radius, t, edge, shiftX, shiftY) / (scale * scale);
                }

                wc /= kSpread;
            }

            if (w > 0.f || wc > 0.f) {
                taps.push_back({dx, dy, w, wc});
                total += w;
                totalColour += wc;
            }
        }
    }

    if (taps.empty() || total <= 0.0) {
        taps.clear();
        taps.push_back({0, 0, 1.f, 1.f});
        return taps;
    }

    if (fringed && totalColour > 0.0) {
        const float norm = static_cast<float>(total / totalColour);

        for (LensTap &tap : taps) {
            tap.wc *= norm;
        }
    }

    return taps;
}

struct BlurLayer {
    float centre;   // signed blur radius, buffer pixels: > 0 behind focus
    float below;    // the neighbouring layers' centres, for the membership ramps
    float above;
    bool first;     // nothing nearer / farther: membership does not ramp off
    bool last;
};

// Behind focus a nearer occluder is drawn with a smaller disc than the
// layer it occludes. Resolve that inner edge with closer radius samples.
std::vector<float> layerRadii(float limit, float ratio)
{
    std::vector<float> radii;

    for (float r = 1.f; ; r = r < 3.f ? r + 1.f : r * ratio) {
        if (r >= limit) {
            if (limit >= 0.5f) {
                radii.push_back(limit);
            }

            break;
        }

        radii.push_back(r);
    }

    return radii;
}

// Only allocated for interactive depth previews. A reduced pixel spanning
// a depth step carries two radiances and two signed radii, never a fictitious
// in-focus average. The main image holds the farther component.
struct NearSample {
    float r, g, b, coc, fraction;
};

// Conservative occupancy in strips of source rows. Skip empty layers
// before building any zoned lens kernels. Each gather band includes its
// aperture margin and extra interpolation row when querying the strips.
class RadiusSupport
{
public:
    static constexpr int rows = 32;

    RadiusSupport(const std::vector<float>& coc, const NearSample* second, int w, int h,
                  float nearest, float farthest)
        : origin(nearest), density(std::min(4.f, 4095.f / std::max(1.f, farthest-nearest))),
          bins(1 + int((farthest-nearest)*density)), strips((h+rows-1)/rows),
          occupied(size_t(strips)*bins, 0)
    {
#ifdef _OPENMP
        #pragma omp parallel for schedule(static)
#endif
        for (int y = 0; y < h; y += rows) {
            auto* p = occupied.data() + size_t(y/rows)*bins;
            const size_t end = size_t(std::min(y+rows,h))*w;
            for (size_t i = size_t(y)*w; i < end; ++i) {
                p[bin(coc[i])] = 1;
                if (second && second[i].fraction > 0.f) {
                    p[bin(second[i].coc)] = 1;
                }
            }
        }
    }

    std::vector<int> prefix(const BlurLayer& layer) const
    {
        const int lo = layer.first ? 0 : bin(layer.below);
        const int hi = layer.last ? bins : bin(layer.above)+1;
        std::vector<int> sums(strips+1, 0);
        for (int y = 0; y < strips; ++y) {
            const auto* p = occupied.data() + size_t(y)*bins;
            sums[y+1] = sums[y] + (std::find(p+lo, p+hi, 1) != p+hi);
        }
        return sums;
    }

private:
    int bin(float c) const
    {
        return std::min(bins-1, std::max(0, int((c-origin)*density)));
    }
    float origin, density;
    int bins, strips;
    std::vector<unsigned char> occupied;
};

struct LayerFrame {
    const Imagefloat *src; // working-space linear RGB
    const float *coc;      // signed blur radius per pixel
    float *out;            // RGB, interleaved
    float white;           // the level that will come out white
    int W;
    int H;
    double fullW;
    double fullH;
    int originX;
    int originY;
    double scale;
    float boost;
    const lenscharacter::Traits *traits;
    // Optional premultiplied foreground for the reduced interactive pass.
    float *front = nullptr;
    float backScale = 0.f;
    const NearSample *nearSamples = nullptr;
    const RadiusSupport* support = nullptr;
};

// Blurs one layer and lays it over what is in `out`. `whole`: the layer is
// the entire picture (the under-painting), whatever its depth.
void compositeLayer(const LayerFrame &f, const BlurLayer &layer, bool whole)
{
    const int W = f.W;
    const int H = f.H;
    const float radius = std::fabs(layer.centre);
    std::vector<int> active;
    if (!whole && f.support) {
        active = f.support->prefix(layer);
        if (!active.back()) {
            return;
        }
    }
    const bool back = layer.centre >= 0.f;
    // Cells across the disc's radius. The rim of a disc is as soft as one
    // cell, so a large disc on a fixed seven cells shows a blocky, woolly
    // outline at full size. The work per layer goes with cells^4 / radius^2:
    // letting the cells grow with the root of the radius keeps it level
    // while a large disc gets a crisp edge.
    //
    // A reduced preview (fit zoom) shows each of its pixels smaller than a
    // screen pixel's worth of the photo: it gets by on coarser cells, which
    // is what keeps a drag of the blur's own sliders moving. At 1:1 and in
    // export the full count is used.
    const bool reduced = f.scale >= 1.99;
    const float gather = whole ? kLayerGatherRadius
        : reduced ? std::max(4.5f, std::min(12.f, 1.6f * std::sqrt(radius)))
        : std::max(kLayerGatherRadius, std::min(kLayerGatherMax, 2.25f * std::sqrt(radius)));
    const int factor = std::max(1, static_cast<int>(std::ceil(radius / gather)));
    const int sw = (W + factor - 1) / factor;
    const int sh = (H + factor - 1) / factor;
    const float smallRadius = radius / factor;

    // The colour fringe is a difference in disc size of a few percent. On a
    // disc so small that this is under a pixel of the photograph there is
    // no fringe to see, only single pixels of the layer tinted green or
    // magenta along every depth edge: it comes in between half a pixel and
    // a pixel and a half. In pixels of the full frame, so a reduced preview
    // and the export agree on which discs have one.
    const float fringeGain = whole ? 0.f
        : rtengine::LIM01(static_cast<float>(0.07 * f.traits->fringe * radius * f.scale) - 0.5f);

    // One kernel per zone of the frame when the disc changes with position.
    const bool zoned = !whole && f.traits->catEye > 0.02f && smallRadius >= 1.5f;
    const int zonesX = zoned ? kZonesX : 1;
    const int zonesY = zoned ? kZonesY : 1;
    std::vector<std::vector<LensTap>> kernels(static_cast<size_t>(zonesX) * zonesY);
    // The same, laid out for the gather: the weights of a cell's first four
    // channels tap by tap, and where each tap's cell is.
    std::vector<std::vector<float>> weights(kernels.size());
    std::vector<std::vector<std::ptrdiff_t>> offsets(kernels.size());
    const double halfDiagonal = 0.5 * std::sqrt(f.fullW * f.fullW + f.fullH * f.fullH);
    const lenscharacter::Traits plain;
    int extent = 0;

    // Drawing the kernels is real work with a cat eye (one per zone, each a
    // few thousand aperture evaluations): spread over the threads.
#ifdef _OPENMP
    #pragma omp parallel for collapse(2) schedule(dynamic, 1) if (zoned)
#endif
    for (int zy = 0; zy < zonesY; ++zy) {
        for (int zx = 0; zx < zonesX; ++zx) {
            const float hx = zoned ? static_cast<float>(((zx + 0.5) / zonesX - 0.5) * f.fullW / halfDiagonal) : 0.f;
            const float hy = zoned ? static_cast<float>(((zy + 0.5) / zonesY - 0.5) * f.fullH / halfDiagonal) : 0.f;
            kernels[static_cast<size_t>(zy) * zonesX + zx] = lensKernel(smallRadius, whole ? plain : *f.traits, back, hx, hy,
                                                                        fringeGain);
        }
    }

    for (int zy = 0; zy < zonesY; ++zy) {
        for (int zx = 0; zx < zonesX; ++zx) {
            for (const auto &t : kernels[static_cast<size_t>(zy) * zonesX + zx]) {
                extent = std::max(extent, std::max(std::abs(t.dx), std::abs(t.dy)));
            }
        }
    }

    // Eight values a cell: weighted RGB, photometric weight, pupil coverage,
    // membership and 1 for a cell of the picture. The rest is an empty margin
    // as wide as the disc, which keeps the gather free of bounds: outside the
    // buffer contributes nothing, and the means renormalise over what is there.
    constexpr int kCell = 8;
    const std::ptrdiff_t gridStride = (static_cast<std::ptrdiff_t>(sw) + 2 * extent) * kCell;

    for (size_t zone = 0; zone < kernels.size(); ++zone) {
        offsets[zone].reserve(kernels[zone].size());
        weights[zone].reserve(kernels[zone].size() * 4);

        for (const auto &t : kernels[zone]) {
            offsets[zone].push_back(t.dy * gridStride + t.dx * kCell);
            weights[zone].insert(weights[zone].end(), {t.wc, t.w, t.wc, t.w});
        }
    }

    // Each cell blends the kernels of the two nearest zones along each axis.
    // A cell takes one zone's disc and its neighbour the next zone's: the
    // two differ by a fraction of a cell in where the cat eye clips them,
    // which on a large bright disc reads as a hard line across it at every
    // zone boundary. Blending across the middle half of each zone makes the
    // change continuous; the middle of a zone keeps a single kernel.
    struct ZoneBlend {
        int z0 = 0;
        int z1 = 0;
        float t = 0.f;   // weight of z1
    };
    const auto zoneBlend = [](double pos, double full, int zones) -> ZoneBlend {
        constexpr double kBlendWidth = 0.5; // of a zone, centred on the boundary
        ZoneBlend b;
        const double zc = pos / full * zones - 0.5;   // 0 at the first zone's centre

        if (zc <= 0.0) {
            return b;
        }

        if (zc >= zones - 1) {
            b.z0 = b.z1 = zones - 1;
            return b;
        }

        b.z0 = static_cast<int>(zc);
        b.z1 = b.z0 + 1;
        b.t = static_cast<float>(std::max(0.0, std::min(1.0, (zc - b.z0 - 0.5) / kBlendWidth + 0.5)));
        return b;
    };
    std::vector<ZoneBlend> zoneOfColumn(sw);
    std::vector<ZoneBlend> zoneOfRow(sh);

    if (zoned) {
        for (int gx = 0; gx < sw; ++gx) {
            zoneOfColumn[gx] = zoneBlend(f.originX + (gx + 0.5) * factor * f.scale, f.fullW, zonesX);
        }

        for (int gy = 0; gy < sh; ++gy) {
            zoneOfRow[gy] = zoneBlend(f.originY + (gy + 0.5) * factor * f.scale, f.fullH, zonesY);
        }
    }

    // Where each column of the picture reads the reduced grid.
    struct Between {
        int c0;
        int c1;
        float t;
    };
    std::vector<Between> gridColumn(factor > 1 ? W : 0);
    for (int x = 0; x < static_cast<int>(gridColumn.size()); ++x) {
        const float u = std::max(0.f, std::min(static_cast<float>(sw - 1), (x + 0.5f) * (1.f / factor) - 0.5f));
        const int c0 = static_cast<int>(u);
        gridColumn[x] = {c0 * 4, std::min(c0 + 1, sw - 1) * 4, u - c0};
    }

    const float invGap = 1.f / std::max(6.f, radius);
    const float rampBelow = layer.first ? 0.f : 1.f / std::max(1e-6f, layer.centre - layer.below);
    const float rampAbove = layer.last ? 0.f : 1.f / std::max(1e-6f, layer.above - layer.centre);
    // Two bands or more per thread. A wide layer's reduced grid is short
    // (a 1558-row preview at factor 8 is 195 rows): at 64 rows a band it
    // made 4 bands for 16 threads. Each band rebuilds its gather margin, so
    // they stay at least 16 rows. Rows are independent: same output.
#ifdef _OPENMP
    const int threads = std::max(1, omp_get_max_threads());
#else
    const int threads = 1;
#endif
    const int bandRows = rtengine::LIM((sh + 2 * threads - 1) / (2 * threads), 16, kBandRows);
    const int bands = (sh + bandRows - 1) / bandRows;

    // First full-resolution row whose upper source row on the reduced grid
    // is `row` or later.
    const auto firstRowOf = [factor, H](int row) -> int {
        if (row <= 0) {
            return 0;
        }

        return std::min(H, static_cast<int>(std::ceil((row + 0.5f) * factor - 0.5f)));
    };

#ifdef _OPENMP
    #pragma omp parallel
#endif
    {
        std::vector<float> grid;
        std::vector<float> blurred;
        std::vector<char> filled;

#ifdef _OPENMP
        #pragma omp for schedule(dynamic, 1)
#endif
        for (int band = 0; band < bands; ++band) {
            const int b0 = band * bandRows;
            const int b1 = std::min(sh, b0 + bandRows);
            const int gatherEnd = std::min(sh, b1 + 1);   // one more row for the upsampling
            const int g0 = std::max(0, b0 - extent);
            const int g1 = std::min(sh, gatherEnd + extent);

            if (!active.empty()) {
                const int begin = g0 * factor / RadiusSupport::rows;
                const int end = (std::min(H, g1 * factor) - 1) / RadiusSupport::rows + 1;
                if (active[begin] == active[end]) {
                    continue;
                }
            }

            // The cells, from row b0 - extent.
            const int gridTop = b0 - extent;
            grid.assign((static_cast<size_t>(gatherEnd - b0) + 2 * extent) * gridStride, 0.f);
            const auto cellAt = [&grid, gridTop, gridStride, extent](int gy, int gx) {
                return &grid[(gy - gridTop) * gridStride + static_cast<std::ptrdiff_t>(gx + extent) * kCell];
            };
            bool any = false;

            for (int gy = g0; gy < g1; ++gy) {
                const int y0 = gy * factor;
                const int y1 = std::min(H, y0 + factor);

                for (int gx = 0; gx < sw; ++gx) {
                    const int x0 = gx * factor;
                    const int x1 = std::min(W, x0 + factor);
                    float sx = 0.f, sy = 0.f, sz = 0.f, wsum = 0.f, cover = 0.f, members = 0.f;

                    for (int y = y0; y < y1; ++y) {
                        const float *cocRow = f.coc + static_cast<size_t>(y) * W;
                        const float *rRow = f.src->r(y);
                        const float *gRow = f.src->g(y);
                        const float *bRow = f.src->b(y);

                        const auto add = [&](float c, float R, float G, float B, float fraction) {
                            float member = 1.f;
                            float covers = 1.f;

                            if (!whole) {
                                if (c <= layer.centre) {
                                    member = layer.first ? 1.f : rtengine::LIM01((c - layer.below) * rampBelow);
                                } else {
                                    member = layer.last ? 1.f : rtengine::LIM01(1.f - (c - layer.centre) * rampAbove);
                                    covers = member;
                                }

                                if (covers <= 0.f) {
                                    return;
                                }
                            }

                            // Adjacent radius bins can share one surface.
                            // A much nearer occluder leaves the smaller disc
                            // with too few rays to infer a whole hidden layer.
                            if (!whole && !back && c < layer.below) {
                                const float gap = rtengine::LIM01((layer.below-c)*invGap);
                                covers -= .125f*gap*gap*(3.f-2.f*gap);
                            }
                            cover += covers * fraction;

                            if (member <= 0.f) {
                                return;
                            }

                            member *= fraction;
                            members += member;
                            if (whole && f.backScale > 0.f) {
                                // A blurred nearer object reveals hidden background even
                                // when both objects are in front of focus. Bias the fallback
                                // towards the farther surface, over a full foreground disc.
                                // A smooth power avoids a depth threshold or an extra pass.
                                const float t = 1.f + std::max(-.75f, std::min(0.f, c * f.backScale));
                                const float t2 = t*t;
                                const float t4 = t2*t2;
                                member *= t4*t4;
                            }
                            // Boost: what is within a stop of white weighs
                            // more in every disc it falls into. A clipped
                            // light was brighter than the file could say;
                            // this gives some of that back, so it opens into
                            // the aperture shape instead of averaging away.
                            const float lum = (0.25f * R + 0.5f * G + 0.25f * B) / f.white;
                            const float h = std::min(8.f, std::max(0.f, (lum - 0.5f) * 2.f));
                            const float w = member * (1.f + f.boost * h * h);
                            sx += w * R;
                            sy += w * G;
                            sz += w * B;
                            wsum += w;
                        };
                        const auto *nearRow = f.nearSamples ? f.nearSamples + size_t(y) * W : nullptr;
                        for (int x = x0; x < x1; ++x) {
                            const float fraction = nearRow ? nearRow[x].fraction : 0.f;
                            if (fraction > 0.f) {
                                const auto& a = nearRow[x];
                                add(a.coc, a.r, a.g, a.b, fraction);
                            }
                            add(cocRow[x], rRow[x], gRow[x], bRow[x], 1.f - fraction);
                        }
                    }

                    float *cell = cellAt(gy, gx);
                    cell[6] = 1.f;

                    if (cover > 0.f) {
                        const float invArea = 1.f / ((y1 - y0) * (x1 - x0));
                        cell[0] = sx * invArea;
                        cell[1] = sy * invArea;
                        cell[2] = sz * invArea;
                        cell[3] = wsum * invArea;
                        cell[4] = cover * invArea;
                        cell[5] = members * invArea;
                        any = any || wsum > 0.f;
                    }
                }
            }

            if (!any) {
                continue;
            }

            // Gather: premultiplied R, G, B and the cover.
            blurred.assign(static_cast<size_t>(gatherEnd - b0) * sw * 4, 0.f);

            filled.assign(gatherEnd - b0, 0);

            for (int gy = b0; gy < gatherEnd; ++gy) {
                const ZoneBlend &zr = zoneOfRow[gy];

                for (int gx = 0; gx < sw; ++gx) {
                    const ZoneBlend &zc = zoneOfColumn[gx];
                    const float *const centre = cellAt(gy, gx);
                    Float4 light;    // R, G, B and weight
                    Float4 presence; // coverage, membership and the kernel's own weight

                    const auto gatherZone = [&](int zoneY, int zoneX, float weight) {
                        if (weight <= 0.f) {
                            return;
                        }

                        const size_t zone = static_cast<size_t>(zoneY) * zonesX + zoneX;
                        const std::ptrdiff_t *const offs = offsets[zone].data();
                        const float *const w = weights[zone].data();
                        const size_t count = offsets[zone].size();
                        // Four running sums, so that no addition waits for
                        // the one before it.
                        Float4 sum[4];
                        Float4 seen[4];
                        size_t i = 0;

                        for (; i + 4 <= count; i += 4) {
                            for (int k = 0; k < 4; ++k) {
                                const float *const p = centre + offs[i + k];
                                const Float4 tap = Float4::load(w + (i + k) * 4);
                                sum[k] = sum[k] + tap * Float4::load(p);
                                seen[k] = seen[k] + tap.spread<1>() * Float4::load(p + 4);
                            }
                        }

                        for (; i < count; ++i) {
                            const float *const p = centre + offs[i];
                            const Float4 tap = Float4::load(w + i * 4);
                            sum[0] = sum[0] + tap * Float4::load(p);
                            seen[0] = seen[0] + tap.spread<1>() * Float4::load(p + 4);
                        }

                        light = light + Float4(weight) * ((sum[0] + sum[1]) + (sum[2] + sum[3]));
                        presence = presence + Float4(weight) * ((seen[0] + seen[1]) + (seen[2] + seen[3]));
                    };

                    gatherZone(zr.z0, zc.z0, (1.f - zr.t) * (1.f - zc.t));
                    gatherZone(zr.z0, zc.z1, (1.f - zr.t) * zc.t);
                    gatherZone(zr.z1, zc.z0, zr.t * (1.f - zc.t));
                    gatherZone(zr.z1, zc.z1, zr.t * zc.t);

                    float a[4];
                    float seen[4];
                    light.store(a);
                    presence.store(seen);
                    const float aw = a[3];
                    const float am = seen[0];
                    const float visible = seen[1];
                    const float tw = seen[2];

                    // No pixel of the layer within reach: nothing to show
                    // here, whatever the layer would cover.
                    if (tw <= 0.f || aw <= 1e-9f * tw) {
                        continue;
                    }

                    // All three over green's weight: where red and blue
                    // reach less of a light than green does they are that
                    // much darker, not full strength or absent.
                    // Integrate the fraction of the remaining pupil occupied by
                    // this layer. The nearer samples in am are composited later.
                    // Counting them as opaque here double-counts a surface split
                    // across two blur radii. Keep highlight gain out of opacity.
                    const float measured = std::min(tw, visible);
                    const float remaining = measured + std::max(0.f, tw - am);
                    const float opacity = measured / std::max(1e-12f, remaining);
                    // Fade extrapolation alone as the last rays disappear.
                    const float support = std::min(1.f, 512.f * measured / tw);
                    const float cover = measured / tw + (opacity - measured / tw)
                        * support * support * (3.f - 2.f * support);
                    float *o = &blurred[(static_cast<size_t>(gy - b0) * sw + gx) * 4];
                    o[0] = cover * a[0] / aw;
                    o[1] = cover * a[1] / aw;
                    o[2] = cover * a[2] / aw;
                    o[3] = cover;
                    filled[gy - b0] = 1;
                }
            }

            // Over what is there, at full resolution.
            const int yBegin = firstRowOf(b0);
            const int yEnd = b1 >= sh ? H : firstRowOf(b1);
            const float invFactor = 1.f / factor;

            for (int y = yBegin; y < yEnd; ++y) {
                const float v = std::max(0.f, std::min(static_cast<float>(sh - 1), (y + 0.5f) * invFactor - 0.5f));
                const int r0 = std::max(b0, std::min(gatherEnd - 1, static_cast<int>(v)));
                const int r1 = std::min(r0 + 1, gatherEnd - 1);
                const float fv = rtengine::LIM01(v - r0);

                if (!filled[r0 - b0] && !filled[r1 - b0]) {
                    continue;
                }

                const float *row0 = &blurred[static_cast<size_t>(r0 - b0) * sw * 4];
                const float *row1 = &blurred[static_cast<size_t>(r1 - b0) * sw * 4];
                const Float4 down(fv);
                float *o = f.out + static_cast<size_t>(y) * W * 3;

                for (int x = 0; x < W; ++x, o += 3) {
                    Float4 value;

                    if (factor == 1) {
                        value = Float4::load(row0 + static_cast<size_t>(x) * 4);
                    } else {
                        const Between &c = gridColumn[x];
                        const Float4 along(c.t);
                        value = Float4::mix(Float4::mix(Float4::load(row0 + c.c0), Float4::load(row0 + c.c1), along),
                                            Float4::mix(Float4::load(row1 + c.c0), Float4::load(row1 + c.c1), along), down);
                    }

                    float px[4];
                    value.store(px);

                    if (px[3] <= 1e-5f) {
                        continue;
                    }

                    const float keep = 1.f - std::min(1.f, px[3]);
                    o[0] = o[0] * keep + px[0];
                    o[1] = o[1] * keep + px[1];
                    o[2] = o[2] * keep + px[2];
                    if (f.front && !whole && !back) {
                        float *front = f.front + (size_t(y) * W + x) * 4;
                        (Float4::load(front) * Float4(keep) + value).store(front);
                    }
                }
            }
        }
    }
}

// Inverse distance at the focus point: the median of a small patch of the
// map around it, so a click on a hair's breadth of background next to the
// subject does not send the focus to the horizon.
bool focusAtPoint(const PartnerDepth &depth, double fx, double fy, float &uFocus)
{
    const float stepX = static_cast<float>(depth.fullWidth) / std::max(1, depth.width);
    const float stepY = static_cast<float>(depth.fullHeight) / std::max(1, depth.height);
    std::vector<float> samples;

    for (int j = -2; j <= 2; ++j) {
        for (int i = -2; i <= 2; ++i) {
            const float d = depth.sample(static_cast<float>(fx) + i * stepX, static_cast<float>(fy) + j * stepY);

            if (d >= 0.f) {
                samples.push_back(d);
            }
        }
    }

    if (samples.empty()) {
        return false;
    }

    std::nth_element(samples.begin(), samples.begin() + samples.size() / 2, samples.end());
    uFocus = lenscharacter::inverseDistance(samples[samples.size() / 2], depth.farRatio);
    return true;
}

// The depth map against the picture.
//
// The map is about a thousand pixels across; stretched over a full-size
// frame its edges are ramps several pixels wide that sit near the picture's
// edges, not on them, and every pixel on a ramp gets a blur between the
// subject's and the background's: a halo of half-sharp background around the
// subject. Joint bilateral upsampling puts the edges back: a pixel takes its
// depth from the map cells around it *that look like it*, so the depth step
// lands on the colour step. Only where the map has a step nearby; elsewhere
// the plain interpolation is already right, and cheaper.
class DepthReader
{
public:
    DepthReader(const PartnerDepth &depth, const Imagefloat &src, double fullW, double fullH,
                int originX, int originY, double scale, float white, bool refine, float nearLimit, float farLimit)
        : depth_(depth), src_(src), originX_(originX), originY_(originY), scale_(scale),
          toCellX_(depth.width / std::max(1.0, fullW)), toCellY_(depth.height / std::max(1.0, fullH)),
          invWhite_(1.f / std::max(1e-6f, white)), nearLimit_(nearLimit), farLimit_(farLimit)
    {
        // Buffer pixels per map cell: below this the map is as fine as the
        // buffer and there is nothing to put back.
        const double cell = 1.0 / std::max(1e-9, toCellX_ * scale);
        checkEdges_ = refine;
        refine_ = refine && cell >= 1.5;

        if (!refine_) {
            return;
        }

        const int dw = depth.width;
        const int dh = depth.height;
        const int W = src.getWidth();
        const int H = src.getHeight();

        // The picture at the map's resolution: mean of the buffer pixels in
        // each cell, in the encoding the comparison is made in. A buffer
        // that covers part of the frame (a detail window) fills part of it.
        guide_.assign(static_cast<size_t>(dw) * dh * 3, 0.f);
        std::vector<float> count(static_cast<size_t>(dw) * dh, 0.f);

        for (int y = 0; y < H; ++y) {
            const int cy = cellOf((originY + (y + 0.5) * scale) * toCellY_, dh);
            const float *r = src.r(y);
            const float *g = src.g(y);
            const float *b = src.b(y);

            for (int x = 0; x < W; ++x) {
                const int cx = cellOf((originX + (x + 0.5) * scale) * toCellX_, dw);
                const size_t i = static_cast<size_t>(cy) * dw + cx;
                guide_[i * 3] += r[x];
                guide_[i * 3 + 1] += g[x];
                guide_[i * 3 + 2] += b[x];
                count[i] += 1.f;
            }
        }

        covered_.assign(static_cast<size_t>(dw) * dh, 0);
        stepped_.assign(static_cast<size_t>(dw) * dh, 0);

#ifdef _OPENMP
        #pragma omp parallel for schedule(static)
#endif
        for (int cy = 0; cy < dh; ++cy) {
            for (int cx = 0; cx < dw; ++cx) {
                const size_t i = static_cast<size_t>(cy) * dw + cx;

                if (count[i] > 0.f) {
                    for (int c = 0; c < 3; ++c) {
                        guide_[i * 3 + c] = encode(guide_[i * 3 + c] / count[i]);
                    }

                    covered_[i] = 1;
                }

                // A step in the map within reach of this cell?
                float lo = 2.f;
                float hi = -1.f;

                for (int j = std::max(0, cy - kReach - 1); j <= std::min(dh - 1, cy + kReach + 1); ++j) {
                    const float *row = depth.depth[j];

                    for (int k = std::max(0, cx - kReach - 1); k <= std::min(dw - 1, cx + kReach + 1); ++k) {
                        if (row[k] >= 0.f) {
                            lo = std::min(lo, row[k]);
                            hi = std::max(hi, row[k]);
                        }
                    }
                }

                if (hi - lo > kStep) {
                    // A defocused foreground needs the two-surface solution
                    // below. A near-focus silhouette also needs a bound on
                    // how far the distant colours can move its outline.
                    stepped_[i] = lo < nearLimit_ - .10f ? 1 : 2;
                }
            }
        }
    }

    // Depth (0 near .. 1 far, negative = unknown) of buffer pixel (x, y)
    // whose colour is (r, g, b).
    float at(int x, int y, float r, float g, float b) const
    {
        // PartnerDepth::sample subtracts half a map cell. Use the same
        // pixel centres as the guide, or a one-pixel wire acquires a
        // fictitious depth halfway between the wire and its background.
        const float fx = static_cast<float>(originX_ + (x + .5) * scale_);
        const float fy = static_cast<float>(originY_ + (y + .5) * scale_);

        if (!refine_) {
            const float d = depth_.sample(fx, fy);
            if (!checkEdges_) {
                return d;
            }
            const int i = cellOf(fx * toCellX_, depth_.width);
            const int j = cellOf(fy * toCellY_, depth_.height);
            const auto row = depth_.depth[j];
            if (d < 0.f) {
                // A missing bilinear corner can invalidate even a sample
                // centred on a known cell. Keep that cell's own distance.
                return row[i] >= 0.f ? row[i] : resolveStep(i, j, r, g, b, d);
            }
            if ((i == 0 || std::fabs(row[i-1] - d) < kStep)
                && (i+1 == depth_.width || std::fabs(row[i+1] - d) < kStep)
                && (j == 0 || std::fabs(depth_.depth[j-1][i] - d) < kStep)
                && (j+1 == depth_.height || std::fabs(depth_.depth[j+1][i] - d) < kStep)) {
                return d;
            }
            return resolveStep(i, j, r, g, b, d);
        }

        const int dw = depth_.width;
        const int dh = depth_.height;
        // Position on the cell grid, as PartnerDepth::sample reads it.
        const float tu = fx * static_cast<float>(toCellX_) - 0.5f;
        const float tv = fy * static_cast<float>(toCellY_) - 0.5f;
        const int cx = std::max(0, std::min(dw - 1, static_cast<int>(std::lround(tu))));
        const int cy = std::max(0, std::min(dh - 1, static_cast<int>(std::lround(tv))));

        const auto edge = stepped_[static_cast<size_t>(cy) * dw + cx];
        if (!edge) {
            return depth_.sample(fx, fy);
        }

        const float er = encode(r);
        const float eg = encode(g);
        const float eb = encode(b);
        float sum = 0.f;
        float weight = 0.f;

        for (int j = std::max(0, cy - kReach); j <= std::min(dh - 1, cy + kReach); ++j) {
            const float *row = depth_.depth[j];
            const float dy = j - tv;

            for (int k = std::max(0, cx - kReach); k <= std::min(dw - 1, cx + kReach); ++k) {
                const size_t i = static_cast<size_t>(j) * dw + k;
                const float d = row[k];

                if (d < 0.f || !covered_[i]) {
                    continue;
                }

                const float dx = k - tu;
                const float *gp = &guide_[i * 3];
                const float dr = gp[0] - er;
                const float dg = gp[1] - eg;
                const float db = gp[2] - eb;
                const float colour = (dr * dr + dg * dg + db * db) * kInvColour2;
                const float space = (dx * dx + dy * dy) * kInvSpace2;
                // Falls off like a Gaussian without its cost.
                const float t = 1.f + colour + space;
                const float w = 1.f / (t * t * t * t);
                sum += w * d;
                weight += w;
            }
        }

        const float d = weight > 1e-12f ? sum / weight : depth_.sample(fx, fy);
        if (d < 0.f) return d;
        bool crossing = false;
        const float resolved = resolveStep(cx, cy, r, g, b, d, &crossing);
        if (crossing || edge == 1) return resolved;
        const float native = depth_.sample(fx, fy);
        if (native < 0.f || std::fabs(resolved-native) < .005f) return resolved;

        // A distant colour match must not turn a gradual transition into
        // a cut-out. Trust edge snapping where the grid itself supports a
        // sharp step. Across a soft ramp retain the continuous local depth.
        const float left = depth_.sample(fx - 1.f/toCellX_, fy);
        const float right = depth_.sample(fx + 1.f/toCellX_, fy);
        const float top = depth_.sample(fx, fy - 1.f/toCellY_);
        const float bottom = depth_.sample(fx, fy + 1.f/toCellY_);
        const float step = std::max(std::fabs(left-right), std::fabs(top-bottom));
        const float lo = std::min({left,right,top,bottom,native});
        const float supported = rtengine::LIM01(1.f - (lo-resolved-.02f)/.12f);
        const float local = depth_.depth[cy][cx];
        if (std::fabs(resolved-local) < kStep && step > .65f) {
            // Preserve a measured colour edge on its own depth plateau,
            // even if bilinear sampling has already crossed the step.
            return resolved;
        }
        const float trust = rtengine::LIM01((step-.64f) / .26f) * supported;
        return native + trust*trust*(3.f-2.f*trust)*(resolved-native);
    }

private:
    // Snap depth to matching image edges, then check for unsupported
    // intermediate depths at overlaps. Both paths work in normalised
    // depth so the cached field is reusable across aperture changes.
    float resolveStep(int cx, int cy, float r, float g, float b, float d, bool* crossing = nullptr) const
    {
        const float resolved = matchColour(cx, cy, r, g, b, d);
        const float native = depth_.depth[cy][cx];
        if (resolved < 0.f || native < 0.f || nearLimit_ <= .04f || farLimit_ >= .96f
            || std::max(native,resolved) < nearLimit_ - .22f
            || std::min(native,resolved) > farLimit_ + .22f) {
            return resolved;
        }

        // A wire or glint can have neither surface's colour. Check the
        // depth evidence independently before treating it as sharp. A
        // steep ramp between two defocused plateaus has no focus plane
        // of its own. A true intermediate plateau keeps its detail.
        float strongest = 0.f, result = resolved;
        for (int axis = 0; axis < 2; ++axis) {
            const int dx = axis == 0, dy = axis == 1;
            const int pos = dx ? cx : cy;
            const int last = (dx ? depth_.width : depth_.height) - 1;
            if (pos < 3 || last - pos < 3) continue;
            const auto z = [&](int i) { return depth_.depth[cy+dy*i][cx+dx*i]; };
            if (z(-1) < 0.f || z(1) < 0.f) continue;
            const float slope = z(2) - z(-2);
            if (std::fabs(slope) < .10f || std::fabs(slope) <= strongest
                || std::fabs(z(1)-z(-1)) < .035f || (z(1)-z(-1))*slope <= 0.f) continue;
            const auto plateau = [&](int sign, int room) {
                // A single pair may coincide in a noisy ramp. Check that
                // the next cell agrees before accepting the surface.
                for (int i = 2; i <= std::min(10, room-2); ++i) {
                    const float a = z(sign*i), b = z(sign*(i+1)), c = z(sign*(i+2));
                    const float low = std::min({a,b,c}), high = std::max({a,b,c});
                    if (low < 0.f) break;
                    if (high - low < .045f) return a + b + c - low - high;
                }
                return -1.f;
            };
            const float left = plateau(-1, pos), right = plateau(1, last-pos);
            const float lo = std::min(left,right), hi = std::max(left,right);
            if (lo < 0.f || lo > nearLimit_ - .06f || hi < farLimit_ + .06f
                || (right-left)*slope <= 0.f || std::fabs(slope) < .18f*(hi-lo)) continue;
            if (crossing) *crossing = true;
            strongest = std::fabs(slope);
            // Use the guided estimate here. A glint can match the
            // opposite surface when compared to just two colours.
            result = d < .5f*(lo+hi) ? lo : hi;
        }
        return result;
    }

    float matchColour(int cx, int cy, float r, float g, float b, float d) const
    {
        struct Colour {
            float r, g, b;
            float distance2(const Colour& p) const {
                return (r-p.r)*(r-p.r) + (g-p.g)*(g-p.g) + (b-p.b)*(b-p.b);
            }
        };
        const Colour pixel{r, g, b};
        float best = 0.f, target = d;
        for (int axis = 0; axis < 2; ++axis) {
            const int dx = axis == 0, dy = axis == 1;
            const int pos = axis == 0 ? cx : cy;
            const int last = (axis == 0 ? depth_.width : depth_.height) - 1;
            const auto z = [&](int t) { return depth_.depth[cy+dy*t][cx+dx*t]; };
            if (pos < 2 || pos + 2 > last || z(-2) < 0.f || z(2) < 0.f) {
                continue;
            }
            // Average neighbouring colours to avoid classifying single
            // noise samples as a different surface.
            const auto colour = [&](int t, Colour& out) {
                const int x = int(std::floor(((cx+dx*t+.5)/toCellX_-originX_)/scale_));
                const int y = int(std::floor(((cy+dy*t+.5)/toCellY_-originY_)/scale_));
                if (x < 0 || y < 0 || x >= src_.getWidth() || y >= src_.getHeight()) return false;
                const int sign = t < 0 ? -1 : 1;
                const int x2 = std::max(0, std::min(src_.getWidth()-1, x + dx*sign));
                const int y2 = std::max(0, std::min(src_.getHeight()-1, y + dy*sign));
                out = { .5f * (src_.r(y)[x] + src_.r(y2)[x2]),
                        .5f * (src_.g(y)[x] + src_.g(y2)[x2]),
                        .5f * (src_.b(y)[x] + src_.b(y2)[x2]) };
                return true;
            };

            // A narrow foreground ridge can peak between two map cells.
            // Intersect its flanks only when their slopes agree. A genuine
            // flat surface or an isolated sample has no second rising flank.
            const auto surface = [&](int t) {
                const float v = z(t);
                if (!refine_ || pos+t < 2 || pos+t+2 > last) return v;
                const float l = z(t-1) - v, h = z(t+1) - v;
                if (l < 0.f || h < 0.f) return v;
                const float rise = std::max(l,h), offset = std::min(l,h);
                if (rise < .045f || rise > .35f) return v;
                const float opposite = z(t + (l < h ? -2 : 2)) - v - offset;
                if (opposite < .7f*rise || opposite > 1.3f*rise) return v;
                return std::max(0.f, v - .5f*(rise-offset));
            };
            if (refine_ && std::fabs(d-z(0)) < .06f && z(0) < nearLimit_) {
                const float peak = surface(0);
                if (peak < z(0)) return peak;
            }
            const float step = z(2) - z(-2);
            if (std::fabs(step) < .045f) {
                // A one- or two-cell dropout can expose the sharp original
                // through an otherwise blurred surface. Require matching
                // plateaus on both sides, including colour, to retain wires.
                const float middle = .5f * (z(-2) + z(2));
                if (std::fabs(z(0)-middle) > .12f && pos >= 3 && pos+3 <= last
                    && std::fabs(z(-3)-middle) < .03f && std::fabs(z(3)-middle) < .03f
                    && (std::fabs(z(-1)-middle) < .03f || std::fabs(z(1)-middle) < .03f)) {
                    Colour p, q;
                    if (colour(-2, p) && colour(2, q)) {
                        const float energy = p.distance2({}) + q.distance2({});
                        if (p.distance2(q) < .02f * energy
                            && std::max(pixel.distance2(p), pixel.distance2(q)) < .085f * energy) {
                            return middle;
                        }
                    }
                }
                continue;
            }
            if (d < 0.f || best >= 1.f) continue;

            // Find each end independently. A symmetric search can jump
            // right across a twig before reaching the other plateau. Stop
            // at a turning point if the two sides of a narrow object meet.
            const auto endpoint = [&](int sign, int room) {
                const int limit = std::min(room - 1, 10);
                for (int i = 1; i <= limit; ++i) {
                    const int t = sign*i;
                    const float a = z(t), next = z(t+sign);
                    if (a < 0.f || next < 0.f) return 0;
                    if ((next-a)*sign*step < 0.f) return t;
                    if (std::fabs(a-next) < .022f) {
                        // Prefer the settled side of a fractional final step.
                        return t + sign;
                    }
                }
                return 0;
            };
            const int left = endpoint(-1, pos), right = endpoint(1, last-pos);
            if (!left || !right) continue;
            const float a = surface(left), c = surface(right);
            const float range = std::fabs(a-c);
            if (range < .10f || (c-a)*step <= 0.f || std::fabs(step) < .18f*range
                || d < std::min(a,c)-.025f || d > std::max(a,c)+.025f) {
                continue;
            }

            Colour p, q;
            if (!colour(left, p) || !colour(right, q)) continue;
            const float da = pixel.distance2(p), dc = pixel.distance2(q);
            const float close = std::min(da,dc), far = std::max(da,dc);
            if (far*invWhite_*invWhite_ < .00001f) continue;

            // A pixel on an antialiased silhouette can be a mixture of
            // both endpoint colours. Interpolating their depths invents
            // a third surface that can land exactly on the focus plane.
            // Test the residual perpendicular to the segment in linear RGB.
            const float span = p.distance2(q);
            // A soft optical edge can extend into the first flat depth
            // cells of the background. Check the two-cell slope and
            // require the colour on both sides of this pixel to progress
            // towards the opposite surface, so a thin detail survives.
            bool shoulder = false;
            if (refine_ && std::min(a,c) < nearLimit_-.15f && std::max(a,c) >= nearLimit_
                && std::fabs(step) > .25f && z(0) > .5f*(a+c)) {
                Colour l, h;
                if (colour(-1,l) && colour(1,h)) {
                    const float progress = l.distance2(q) - h.distance2(q);
                    shoulder = progress > .05f*span && l.distance2(p) <= da+.05f*span
                        && h.distance2(q) <= dc+.05f*span;
                }
            }
            if (span * invWhite_ * invWhite_ > .0001f && range > .15f
                && (shoulder || ((z(0)-z(-1))*step > 0.f && (z(1)-z(0))*step > 0.f))) {
                const float t = .5f * (span + da - dc) / span;
                if (t > 0.f && t < 1.f && da - t*t*span < .025f * span) {
                    // A mixed pixel still contains foreground light. If it
                    // seeds the sharp background, its original outline is
                    // visible again underneath the blurred foreground.
                    const float foreground = a < c ? 1.f - t : t;
                    const float threshold = std::min(a,c) < nearLimit_ ? .08f : .5f;
                    return foreground > threshold ? std::min(a,c) : std::max(a,c);
                }
            }
            const float confidence = rtengine::LIM01(1.35f - 5.f * close / far)
                * rtengine::LIM01((range-.10f)*5.f);
            if (confidence > best) {
                best = confidence;
                target = da < dc ? a : c;
            }
        }
        return d + best * (target-d);
    }

    static constexpr int kReach = 2;              // cells either side
    static constexpr float kStep = 0.01f;         // depth range that counts as a step
    static constexpr float kInvColour2 = 1.f / (0.045f * 0.045f);
    static constexpr float kInvSpace2 = 1.f / (1.6f * 1.6f);

    static int cellOf(double position, int size)
    {
        return std::max(0, std::min(size - 1, static_cast<int>(position)));
    }

    // Roughly even steps of lightness (cube root), so the same difference
    // counts the same in shadow and in light.
    float encode(float v) const
    {
        return std::cbrt(std::max(0.f, v) * invWhite_);
    }

    const PartnerDepth &depth_;
    const Imagefloat &src_;
    int originX_;
    int originY_;
    double scale_;
    double toCellX_;
    double toCellY_;
    float invWhite_;
    float nearLimit_;   // normalised depth of the near edge of the focus range
    float farLimit_;
    bool checkEdges_ = false;
    bool refine_ = false;
    std::vector<float> guide_;
    std::vector<unsigned char> covered_;
    std::vector<unsigned char> stepped_;
};

constexpr int DepthReader::kReach;
constexpr float DepthReader::kStep;
constexpr float DepthReader::kInvColour2;
constexpr float DepthReader::kInvSpace2;

// Focus glow: spherical aberration wide open lays a faint, wide copy of the
// picture over the sharp one. On scene light, so it only shows around what
// is bright, as it does on film.
void focusGlow(Imagefloat *img, float glow, double diagonal)
{
    const float mix = 0.35f * std::min(1.f, glow);
    const double sigma = 0.004 * diagonal;

    if (mix < 0.004f || sigma < 0.6) {
        return;
    }

    const int W = img->getWidth();
    const int H = img->getHeight();
    array2D<float> veil(W, H);
    float **const channels[3] = {img->r.ptrs, img->g.ptrs, img->b.ptrs};

    for (float **channel : channels) {
        gaussianBlur(channel, veil, W, H, sigma);

#ifdef _OPENMP
        #pragma omp parallel for schedule(static)
#endif
        for (int y = 0; y < H; ++y) {
            float *row = channel[y];
            const float *v = veil[y];

            for (int x = 0; x < W; ++x) {
                row[x] += mix * (v[x] - row[x]);
            }
        }
    }
}

// `depth` may be null when the focus is a tilted plane.
// Nearest source pixel within `reach` of every pixel, as its index, or -1:
// an exact distance transform, one pass along the columns and one along
// the rows.
template<class Source>
std::vector<int> nearestSource(int W, int H, int reach, Source source)
{
    const int none = reach + 1;
    std::vector<int> away(size_t(W) * H);   // signed rows to the nearest source of the column
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int x0 = 0; x0 < W; x0 += 64) {
        const int x1 = std::min(W, x0 + 64);
        for (int y = 0; y < H; ++y) {
            for (int x = x0; x < x1; ++x) {
                const size_t i = size_t(y) * W + x;
                away[i] = source(i) ? 0 : (y ? std::max(-none, away[i-W] - 1) : -none);
            }
        }
        for (int y = H - 2; y >= 0; --y) {
            for (int x = x0; x < x1; ++x) {
                const size_t i = size_t(y) * W + x;
                const int below = away[i+W];
                // Rows downwards are positive; an unreached column stays at -none.
                if (below >= 0 && below + 1 < -away[i]) away[i] = below + 1;
            }
        }
    }
    std::vector<int> found(size_t(W) * H, -1);
#ifdef _OPENMP
    #pragma omp parallel
#endif
    {
        std::vector<int> site(W);
        std::vector<float> from(W + 1);
#ifdef _OPENMP
        #pragma omp for schedule(dynamic, 16)
#endif
        for (int y = 0; y < H; ++y) {
            const int* row = &away[size_t(y) * W];
            int n = 0;
            const auto height = [&](int x) { return float(row[x]) * row[x] + float(x) * x; };
            for (int x = 0; x < W; ++x) {
                if (std::abs(row[x]) > reach) continue;
                float start = -1.f;
                while (n > 0) {
                    const int last = site[n-1];
                    start = (height(x) - height(last)) / (2.f * (x - last));
                    if (start > from[n-1]) break;
                    --n;
                }
                site[n] = x;
                from[n] = n ? start : -1.f;
                ++n;
            }
            for (int x = 0, k = 0; n && x < W; ++x) {
                while (k + 1 < n && from[k+1] < x) ++k;
                const int dx = site[k] - x, dy = row[site[k]];
                if (dx*dx + dy*dy <= reach*reach) {
                    found[size_t(y) * W + x] = (y + dy) * W + site[k];
                }
            }
        }
    }
    return found;
}

// A defocused foreground reveals rays from behind its silhouette. The
// photograph has no samples there. Extend the already rendered far layers
// under it with normalized, progressively wider gathers. Never sample
// foreground colour to fill that hole. One grid sample per 4x4 block.
//
// That fill is smooth, and next to a sharp street it draws the original
// outline again: detail stops dead where the subject used to be, and a
// plain grey rim runs around the blur. So up to a disc's radius inside the
// outline the background carries on as its own mirror image, which meets it
// without a seam, and fades into the smooth fill. The mirror image softens
// with depth: kept sharp, signs and windows came back as curls that hugged
// the outline at an even width all the way round.
void extendBackground(const LayerFrame& f, float radius)
{
    struct Sample {
        float r = 0, g = 0, b = 0, w = 0;
        void add(const Sample& a, float t) {
            r += t * a.r; g += t * a.g; b += t * a.b; w += t * a.w;
        }
    };
    struct Level {
        int w, h;
        std::vector<Sample> cells;
        Level(int x, int y) : w(x), h(y), cells(size_t(w) * h) {}
        Sample& at(int x, int y) { return cells[size_t(y) * w + x]; }
        Sample sample(float x, float y) const {
            x = std::max(0.f, std::min(float(w - 1), x));
            y = std::max(0.f, std::min(float(h - 1), y));
            const int i = int(x), j = int(y);
            const int ii = std::min(i + 1, w - 1), jj = std::min(j + 1, h - 1);
            const float a = x - i, b = y - j;
            Sample s;
            s.add(cells[size_t(j) * w + i], (1-a)*(1-b));
            s.add(cells[size_t(j) * w + ii], a*(1-b));
            s.add(cells[size_t(jj) * w + i], (1-a)*b);
            s.add(cells[size_t(jj) * w + ii], a*b);
            return s;
        }
    };
    const int W = f.W, H = f.H;
    // The pixels right along the outline hold some of the foreground's own
    // light, and often a sharpening rim. They are not background either.
    constexpr float kSolid = -3.f;
    const int rim = rtengine::LIM(int(std::lround(.003 * std::hypot(f.fullW, f.fullH) / f.scale)),
                                  1, std::max(1, int(.2f * radius)));
    std::vector<unsigned char> hidden(size_t(W) * H);   // 1: under the foreground, 2: along its outline
    {
        const auto solid = nearestSource(W, H, rim, [&](size_t i) { return f.coc[i] < kSolid; });
#ifdef _OPENMP
        #pragma omp parallel for schedule(static)
#endif
        for (int y = 0; y < H; ++y) {
            for (size_t i = size_t(y) * W; i < size_t(y+1) * W; ++i) {
                hidden[i] = f.coc[i] < kSolid ? 1 : solid[i] >= 0 ? 2 : f.coc[i] < -.5f ? 1 : 0;
            }
        }
    }
    const int reach = int(std::ceil(radius)) + rim;
    const auto open = nearestSource(W, H, reach + 1, [&](size_t i) { return !hidden[i]; });

    // The way out of the outline, averaged over a neighbourhood on a coarse
    // grid. The outline is jagged from pixel to pixel; mirrored straight
    // across it, the picture would break up into fans.
    struct Way { float x = 0.f, y = 0.f, n = 0.f; };
    const int pitch = rtengine::LIM(int(radius / 10.f), 1, 8);
    const int ww = (W + pitch - 1) / pitch, wh = (H + pitch - 1) / pitch;
    std::vector<Way> ways(size_t(ww) * wh);
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int j = 0; j < wh; ++j) {
        for (int i = 0; i < ww; ++i) {
            const int x = std::min(W-1, i*pitch + pitch/2), y = std::min(H-1, j*pitch + pitch/2);
            const int q = open[size_t(y)*W+x];
            const float dx = q % W - x, dy = q / W - y, d = std::sqrt(dx*dx + dy*dy);
            if (q >= 0 && d > 0.f) ways[size_t(j)*ww+i] = {dx/d, dy/d, 1.f};
        }
    }
    {
        const int r = std::max(1, int(std::lround(.3f * radius / pitch)));
        std::vector<Way> pass(ways.size());
        for (int round = 0; round < 2; ++round) {
            const auto smooth = [&](const std::vector<Way>& from, std::vector<Way>& to, int n, int m, int along, int across) {
#ifdef _OPENMP
                #pragma omp parallel for schedule(static)
#endif
                for (int j = 0; j < m; ++j) {
                    Way sum;
                    const auto add = [&](int i, float s) {
                        if (i < 0 || i >= n) return;
                        const auto& a = from[size_t(j)*across + size_t(i)*along];
                        sum.x += s*a.x; sum.y += s*a.y; sum.n += s*a.n;
                    };
                    for (int i = 0; i < r; ++i) add(i, 1.f);
                    for (int i = 0; i < n; ++i) {
                        add(i + r, 1.f);
                        to[size_t(j)*across + size_t(i)*along] = sum;
                        add(i - r, -1.f);
                    }
                }
            };
            smooth(ways, pass, ww, wh, 1, ww);
            smooth(pass, ways, wh, ww, ww, 1);
        }
    }
    std::vector<Level> pyramid;
    pyramid.emplace_back((W+3)/4, (H+3)/4);
    auto& base = pyramid.front();
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int y = 0; y < H; y += 4) {
        for (int j = y; j < std::min(y+4, H); ++j) {
            for (int x = 0; x < W; ++x) {
                const size_t i = size_t(j) * W + x;
                if (hidden[i]) continue;
                const float* colour = f.out + 3*i;
                auto& a = base.at(x/4, y/4);
                a.r += colour[0]; a.g += colour[1]; a.b += colour[2]; a.w += 1.f;
            }
        }
    }
    // Pulling the next coarser level down also expands its support on
    // each side. A level wider than the pupil can carry bright sky deep
    // inside an opaque foreground, exposing seams between radius layers.
    for (int pitch = 4; 2 * pitch <= radius; pitch *= 2) {
        const auto& prev = pyramid.back();
        if (prev.w == 1 && prev.h == 1) break;
        Level next((prev.w+1)/2, (prev.h+1)/2);
        for (int y = 0; y < prev.h; ++y)
            for (int x = 0; x < prev.w; ++x)
                next.at(x/2, y/2).add(prev.cells[size_t(y)*prev.w+x], .25f);
        pyramid.push_back(std::move(next));
    }
    // Pull reliable background colour down to the finer grid. Confidence
    // rolls off continuously as visible background support disappears.
    for (size_t level = pyramid.size() - 1; level > 0; --level) {
        const auto& coarse = pyramid[level];
        auto& fine = pyramid[level-1];
        for (int y = 0; y < fine.h; ++y) {
            for (int x = 0; x < fine.w; ++x) {
                auto& cell = fine.at(x, y);
                if (cell.w < 4.f) cell.add(coarse.sample(x*.5f-.25f, y*.5f-.25f), 1.f-cell.w*.25f);
            }
        }
    }
    const auto& filled = pyramid.front();
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const size_t i = size_t(y)*W+x;
            if (!hidden[i]) continue;
            const auto a = filled.sample(x*.25f-.375f, y*.25f-.375f);
            if (a.w <= 0.f) continue;
            float fill[3] = {a.r/a.w, a.g/a.w, a.b/a.w};
            const int q = open[i];
            const float gx = std::max(0.f, std::min(ww - 1.f, (x + .5f) / pitch - .5f));
            const float gy = std::max(0.f, std::min(wh - 1.f, (y + .5f) / pitch - .5f));
            const int gi = int(gx), gj = int(gy), gi1 = std::min(gi + 1, ww - 1), gj1 = std::min(gj + 1, wh - 1);
            Way way;
            const auto lean = [&](int u, int v, float t) {
                const auto& a = ways[size_t(v)*ww+u];
                way.x += t*a.x; way.y += t*a.y; way.n += t*a.n;
            };
            lean(gi, gj, (1-gx+gi)*(1-gy+gj)); lean(gi1, gj, (gx-gi)*(1-gy+gj));
            lean(gi, gj1, (1-gx+gi)*(gy-gj)); lean(gi1, gj1, (gx-gi)*(gy-gj));
            const float length = std::sqrt(way.x*way.x + way.y*way.y);
            // Opposite ways out cancel along the middle of a thin subject.
            const float agree = way.n > 0.f ? rtengine::LIM01(3.f * length / way.n - .5f) : 0.f;
            if (q >= 0 && agree > 0.f) {
                const float dx = q % W - x, dy = q / W - y;
                const float inside = std::sqrt(dx*dx + dy*dy);
                const float mx = x + 2.f*inside*way.x/length, my = y + 2.f*inside*way.y/length;
                if (mx >= 0.f && my >= 0.f && mx < W-1 && my < H-1) {
                    const int u = int(mx), v = int(my);
                    const float s = mx - u, t = my - v;
                    const float part[4] = {(1-s)*(1-t), s*(1-t), (1-s)*t, s*t};
                    const size_t at = size_t(v)*W+u;
                    const size_t cell[4] = {at, at+1, at+W, at+W+1};
                    float m[3] = {}, seen = 0.f;
                    for (int k = 0; k < 4; ++k) {
                        // Only pixels this pass leaves alone.
                        if (hidden[cell[k]]) continue;
                        for (int c = 0; c < 3; ++c) m[c] += part[k] * f.out[3*cell[k]+c];
                        seen += part[k];
                    }
                    if (seen > 0.f) {
                        for (int c = 0; c < 3; ++c) m[c] /= seen;
                        // As wide as the way in: 1 pixel is the picture
                        // itself, 4 the pyramid's first level, then doubling.
                        const float width = std::log2(std::max(1.f, inside));
                        const float level = std::min(width - 2.f, pyramid.size() - 1.f);
                        const auto soft = [&](int n) {
                            const float unit = 1.f / float(4 << n);
                            return pyramid[n].sample((mx+.5f)*unit - .5f, (my+.5f)*unit - .5f);
                        };
                        if (width > 0.f) {
                            const int n = std::max(0, int(level));
                            Sample b = soft(n);
                            if (level > n) {
                                const auto wider = soft(n + 1);
                                const float t = level - n;
                                // Colours first: the levels carry different weights.
                                if (b.w > 0.f && wider.w > 0.f) {
                                    Sample both;
                                    both.add(b, (1.f-t)/b.w);
                                    both.add(wider, t/wider.w);
                                    b = both;
                                }
                            }
                            if (b.w > 0.f) {
                                const float mix = std::min(1.f, .5f * width);
                                m[0] += mix*(b.r/b.w - m[0]);
                                m[1] += mix*(b.g/b.w - m[1]);
                                m[2] += mix*(b.b/b.w - m[2]);
                            }
                        }
                        const float fade = rtengine::LIM01((reach - inside) / (.4f * reach));
                        const float keep = agree * std::min(1.f, 2.f*seen) * fade*fade*(3.f-2.f*fade);
                        for (int c = 0; c < 3; ++c) fill[c] += keep * (m[c] - fill[c]);
                    }
                }
            }
            // A base cell represents 16 pixels. One stray background
            // sample must not supply a whole patch under the foreground.
            const float blend = (hidden[i] == 2 ? 1.f : std::min(1.f, -f.coc[i]-.5f)) * std::min(1.f, .25f*a.w);
            float* out = f.out + i*3;
            for (int c = 0; c < 3; ++c) out[c] += blend * (fill[c]-out[c]);
        }
    }
}

// A sloping foreground can cross two radius layers in one pupil.
// Neither layer is opaque at the crossing, even when every ray hits
// the same surface. For small discs, a 4x4 background grid cannot tell
// that case from a silhouette. Look for exposed background at the
// actual pixel spacing. Only continue the foreground where it hides
// the entire background, including the rim of the aperture.
void resolveNearRamp(const LayerFrame& f)
{
    constexpr int limit = 6;
    float distances[limit+1][limit+1];
    for (int v = 0; v <= limit; ++v) {
        for (int u = 0; u <= limit; ++u) {
            distances[v][u] = std::sqrt(float(u*u+v*v));
        }
    }
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int y = 0; y < f.H; ++y) {
        for (int x = 0; x < f.W; ++x) {
            const size_t i = size_t(y)*f.W+x;
            const float radius = -f.coc[i];
            if (radius <= .5f || radius >= limit) continue;
            const int reach = int(radius+1.f);
            float back[3] = {}, front[3] = {}, support = 0.f, samples = 0.f;
            for (int v = std::max(0,y-reach); v <= std::min(f.H-1,y+reach); ++v) {
                for (int u = std::max(0,x-reach); u <= std::min(f.W-1,x+reach); ++u) {
                    const float d = distances[std::abs(v-y)][std::abs(u-x)];
                    if (d >= radius+1.f) continue;
                    const size_t j = size_t(v)*f.W+u;
                    if (f.coc[j] >= -.5f) {
                        // Read only pixels left untouched by this pass.
                        const float t = radius+1.f-d;
                        for (int k = 0; k < 3; ++k) back[k] += t*t*f.out[3*j+k];
                        support += t*t;
                    } else {
                        const float t = rtengine::LIM01(radius+.5f-d);
                        front[0] += t*f.src->r(v)[u];
                        front[1] += t*f.src->g(v)[u];
                        front[2] += t*f.src->b(v)[u];
                        samples += t;
                    }
                }
            }
            const float mix = rtengine::LIM01((radius-.5f)*2.f)*rtengine::LIM01((limit-radius)*.5f);
            // The centre always contributes to samples. A quarter of
            // one background sample suffices for a full continuation.
            const float fill = rtengine::LIM01(1.f-4.f*support)/samples;
            const float norm = 1.f/std::max(.25f,support);
            for (int k = 0; k < 3; ++k) {
                float& out = f.out[3*i+k];
                out += mix*(front[k]*fill + back[k]*norm - out);
            }
        }
    }
}

// A rapidly changing radius can leave a narrow band with almost no
// samples in its layer. A 1-2px aperture must not show light gathered
// tens of pixels away by the fallback. Reconstruct these small discs
// locally before the foreground is composited over them.
void resolveFocalRamp(const LayerFrame& f)
{
    const int w = f.W;
    constexpr int maxDisc = 8;
    float distances[maxDisc+1][maxDisc+1];
    for (int dy = 0; dy <= maxDisc; ++dy) {
        for (int dx = 0; dx <= maxDisc; ++dx) {
            distances[dy][dx] = std::sqrt(float(dx*dx+dy*dy));
        }
    }
    // A steep full-resolution depth edge can grow by several pixels
    // of radius per sample. Scale the handoff with image size.
    const float limit = rtengine::LIM(float(.004 * std::hypot(f.fullW, f.fullH) / f.scale), 9.f, 26.f);
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int y = 1; y < f.H-1; ++y) {
        for (int x = 1; x < w-1; ++x) {
            const size_t i = size_t(y)*w+x;
            const float radius = f.coc[i];
            if (radius <= 0.f || radius >= limit) continue;
            // The interpolated depth is continuous, but its derivative can
            // jump at a cell boundary. Average the blend with a tent filter
            // along each axis, so one steep sample cannot switch the
            // entire reconstruction on or off and draw a one-pixel line.
            const float* p = &f.coc[i];
            const auto support = [&](int stride, int half) {
                float sum = 0.f;
                for (int j = -half; j <= half; ++j) {
                    const float d = std::fabs(p[(j+1)*stride]-p[(j-1)*stride]);
                    sum += (half+1-std::abs(j))*rtengine::LIM01((d-.5f)/1.5f);
                }
                return sum / ((half+1)*(half+1));
            };
            const float blend = std::max(support(1, std::min({4, x-1, w-2-x})),
                                         support(w, std::min({4, y-1, f.H-2-y})));
            if (blend <= 0.f) continue;
            const float fade = rtengine::LIM01((limit-radius)/(limit-2.f));
            const float weight = blend * fade*fade*(3.f-2.f*fade);
            // Keep widening the local disc through the transition. A
            // fixed four-pixel sample can leave dark detail on a radius
            // that has already grown to ten pixels or more.
            // Ease into wider support so that a steep change across the
            // first few pixels does not pull in the distant layer at once.
            const float disc = std::min(radius, rtengine::LIM(radius*(2.f/3.f), 4.f, float(maxDisc)));
            const int reach = int(disc+.5f);
            float r = 0.f, g = 0.f, b = 0.f, sum = 0.f;
            for (int v = std::max(y-reach,0); v <= std::min(y+reach,f.H-1); ++v) {
                for (int u = std::max(x-reach,0); u <= std::min(x+reach,w-1); ++u) {
                    if (f.coc[size_t(v)*w+u] <= 0.f) continue;
                    const float d = distances[std::abs(v-y)][std::abs(u-x)];
                    const float t = rtengine::LIM01(disc+.5f-d);
                    r += t*f.src->r(v)[u];
                    g += t*f.src->g(v)[u];
                    b += t*f.src->b(v)[u];
                    sum += t;
                }
            }
            float* out = f.out + 3*i;
            out[0] += weight * (r/sum - out[0]);
            out[1] += weight * (g/sum - out[1]);
            out[2] += weight * (b/sum - out[2]);
        }
    }
}

// A sharp subject can cover part of a background pixel even before
// applying the lens. Keep its light while replacing the background
// contribution with light from the same surface beyond the depth ramp.
struct EdgeRGB {
    float r, g, b;

    EdgeRGB operator+(const EdgeRGB& p) const { return {r+p.r, g+p.g, b+p.b}; }
    EdgeRGB operator*(float k) const { return {r*k, g*k, b*k}; }
    float luma() const { return .25f*(r+2.f*g+b); }
    EdgeRGB operator-(const EdgeRGB& p) const { return {r-p.r, g-p.g, b-p.b}; }
    float dot(const EdgeRGB& p) const { return r*p.r + g*p.g + b*p.b; }
    float norm2() const { return dot(*this); }
};

// One record per scanline crossing, including the fractional coverage
// only within one depth cell either side of the detected colour edge.
struct FocusContour {
    static constexpr int maxCell = 12;
    int x, y, dx, dy, edge;
    float confidence;
    EdgeRGB foreground, background;
    float coverage[2*maxCell];
    float behind[3];
};

struct FocusRamp {
    int x, dx, dy;
    float slope, strength, inset, antialias, spread;
    bool normalX;
};

struct FocusContours {
    std::vector<std::vector<FocusRamp>> ramps;
    int cell = 0;
    std::vector<std::vector<FocusContour>> rows;
};

// Follow each smooth depth ramp out of focus once, along the dominant
// axis of the step. Estimate coverage from the actual picture, in linear
// light. A wire, a continuous plane or a blurred foreground does not
// have the two sustained surfaces needed here.
void alignFocusContours(const Imagefloat& src, const std::vector<float>& coc, float maxRadius,
                        float cellSize, FocusContours& contours)
{
    const int w = src.getWidth(), h = src.getHeight();
    const int cell = std::min(int(FocusContour::maxCell), int(cellSize + .5f));
    const int margin = 6*cell + 2;
    if (cell < 2 || w <= 2*margin || h <= 2*margin) return;

    contours.cell = cell;
    contours.rows.resize(h);
    contours.ramps.resize(h);
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int y = margin; y < h-margin; ++y) {
        for (int x = margin; x < w-margin; ++x) {
            const float* p = &coc[size_t(y)*w+x];
            if (*p > 0.f || *p < -.045f*maxRadius || (p[1] <= 0.f && p[-1] <= 0.f && p[w] <= 0.f && p[-w] <= 0.f)) continue;

            const int n = 2*cell;
            // At an inside corner both scan directions can enter the
            // background. Keep both footprints, otherwise a wedge between
            // their endpoints gets no feathering when the normal turns.
            const float gx = p[cell] - p[-cell], gy = p[cell*w] - p[-cell*w];
            const int sx = gx > 0.f ? 1 : -1, sy = gy > 0.f ? 1 : -1;
            const bool normalX = std::fabs(gx) >= std::fabs(gy);
            const auto addRamp = [&](int dx, int dy) {
                const int stride = dx + dy*w;
                const auto z = [&](int t) { return p[t*stride]; };
                // A single near sample can interrupt the last focused
                // pixels of a sloping surface. Follow the tangent through
                // that gap, but never label it as a sharp colour boundary.
                if (*p < 0.f && z(-1) != 0.f) return false;
                if (z(1) <= 0.f || z(1) > .12f*maxRadius || z(-cell) > 0.f || z(-n) > 0.f
                    || std::min(z(-cell),z(-n)) < -.045f*maxRadius) return false;
                // A ramp may start gradually, then steepen in the next
                // depth cell. Fade the strip in across shallow starts so
                // adjacent scanlines do not leave gaps in a curved rim.
                const float rise = std::min(z(cell)/.018f, z(n)/.055f) / maxRadius;
                const float onset = rtengine::LIM01((rise-.35f)*3.f);
                if (onset <= 0.f) return false;
                const float far = std::min(z(4*cell), z(5*cell));
                if (z(6*cell) < .8f*far || far < std::max(4.f, .15f*maxRadius)
                    || far < .8f*z(n) || z(3*cell) < .8f*z(n)) return false;
                // Use the same tangent for both footprints. Changing the
                // tangent with the scan axis creates a sawtooth at bends.
                const float slope = normalX ? -gy/gx : -gx/gy;
                // A focus band can be an interpolation between two
                // out-of-focus surfaces. Continue the near pupil only
                // when at least two interior cells support its radius.
                const float a = -z(-cell), b = -z(-n), c = -z(-3*cell);
                const float pupil = std::max(std::min(a,b), std::min(std::max(a,b),c));
                const float spread = rtengine::LIM(pupil, 0.f, std::min(4.f,.75f*cell));
                const float inset = (.5f + .5f*rtengine::LIM01(a)) * (1.f-rtengine::LIM01(.5f*spread));
                const float antialias = .25f*rtengine::LIM01((z(cell)/maxRadius-.10f)*5.f);
                contours.ramps[y].push_back({x,dx,dy,slope,onset*rtengine::LIM01((far-4.f)/3.f),
                                            inset,antialias,spread,normalX});
                return *p == 0.f && z(cell) >= .025f*maxRadius && z(n) >= .10f*maxRadius;
            };
            // Only the stronger crossing can set the foreground coverage.
            const bool acrossX = addRamp(sx,0);
            const bool acrossY = addRamp(0,sy);
            if (!acrossX && !acrossY) continue;
            const bool horizontal = acrossX && (!acrossY || normalX);
            const int dx = horizontal ? sx : 0, dy = horizontal ? 0 : sy;
            const auto rgb = [&](int t, int side = 0) -> EdgeRGB {
                const int i = x+t*dx+side*dy, j = y+t*dy+side*dx;
                return {src.r(j)[i], src.g(j)[i], src.b(j)[i]};
            };
            // Find the strongest coherent colour step within the ramp.
            // Reject texture at either end and prefer the closest match.
            float best = 0.f;
            int edge = 0;
            for (int t = -cell; t <= n; ++t) {
                const auto a = rgb(t-cell), b = rgb(t+cell);
                const auto delta = b-a;
                const float contrast = delta.norm2();
                if (contrast < .4f*(a.norm2()+b.norm2()) + 1e-5f*65535.f*65535.f) continue;
                const float noise = (a-rgb(t-cell-2)).norm2() + (b-rgb(t+cell+2)).norm2();
                if (noise > .09f*contrast) continue;
                const int half = std::max(1,cell/2);
                const float slope = (rgb(t+half)-rgb(t-half)).dot(delta);
                if (slope < .25f*contrast) continue;
                const float score = (slope - 2.f*noise) / (1.f + float(t*t)/(n*n));
                if (score > best) {
                    best = score;
                    edge = t;
                }
            }
            if (best <= 0.f) continue;
            const auto a = rgb(edge-cell), b = rgb(edge+cell);
            const auto delta = b-a;
            const float inv = 1.f / delta.norm2();

            // Check neighbouring profiles along the contour. Isolated
            // glints, colour reversals and texture lack this support.
            float support = 0.f;
            const int side = std::max(2, cell/2);
            for (int j = -side; j <= side; ++j) {
                const float error = ((rgb(edge-cell,j)-a).norm2() + (rgb(edge+cell,j)-b).norm2())*inv;
                support += rtengine::LIM01(1.f-4.f*error);
            }
            float confidence = rtengine::LIM01((support/(2*side+1)-.3f)*4.f);
            // A bright rim followed by a different background is a third
            // surface. Never extend the colour of that rim across the ramp.
            for (int t = edge+cell; t <= 5*cell && confidence > 0.f; t += std::max(1,cell/2)) {
                confidence = std::min(confidence, rtengine::LIM01(1.2f-12.f*(rgb(t)-b).norm2()*inv));
            }
            // Weak edges are ambiguous. Fade out instead of moving a
            // continuous light gradient onto a guessed silhouette.
            confidence *= rtengine::LIM01((delta.norm2()/(a.norm2()+b.norm2())-.4f)*3.f);
            FocusContour run{x,y,dx,dy,edge,0.f,a,b,{},{}};
            float last = 0.f;
            for (int t = edge-cell; t < edge+cell && confidence > 0.f; ++t) {
                const auto colour = rgb(t)-a;
                const float u = rtengine::LIM01(colour.dot(delta)*inv);
                const float residual = (colour-EdgeRGB{u*delta.r,u*delta.g,u*delta.b}).norm2()*inv;
                confidence = std::min(confidence, rtengine::LIM01(1.2f-12.f*residual));
                confidence = std::min(confidence, rtengine::LIM01(1.4f-6.f*(last-u)));
                last = std::max(last,u);
                run.coverage[t-edge+cell] = u;
            }
            if (confidence > 0.f) {
                run.confidence = confidence;
                contours.rows[y].push_back(run);
            }
        }
    }
}

// When the background is textured or changes brightness, there may be
// no reliable luminance step. A mixture of the two surfaces still has
// a green/luminance ratio between their ratios. Correct only a small
// excursion outside that interval, preserving luminance and red-blue
// contrast. Strongly coloured details have their own chromaticity.
void limitRampTint(const EdgeRGB& front, const EdgeRGB& back, float* strip, int length)
{
    if (std::min(front.luma(), back.luma()) <= 0.f) return;
    const EdgeRGB a = front*(1.f/front.luma()), b = back*(1.f/back.luma());
    const float low = std::min(a.g, b.g), high = std::max(a.g, b.g);
    const float neutral = rtengine::LIM01((.09f-std::max(1.f-low, high-1.f))*30.f);
    if (neutral <= 0.f) return;

    // If the surfaces differ in warmth, the unaffected red-blue
    // contrast estimates their mixture even across a brightness reversal.
    const float warmth = a.r-a.b;
    const float span = b.r-b.b-warmth;
    const float slope = (b.g-a.g)*span / (span*span + .01f);
    for (int i = 0; i < length; ++i) {
        float* v = strip+3*i;
        const EdgeRGB p{v[0],v[1],v[2]};
        const float y = p.luma();
        if (y <= 0.f) continue;
        const float excess = p.g - rtengine::LIM(p.g, low*y, high*y);
        if (excess == 0.f) continue;
        const float deviation = std::fabs(excess)/y;
        const float amount = neutral * rtengine::LIM01(60.f*deviation)
            * rtengine::LIM01((.14f-deviation)*20.f)
            * rtengine::LIM01((.6f-std::fabs(p.r-p.b)/y)*5.f);
        const float target = rtengine::LIM(a.g*y + slope*(p.r-p.b-warmth*y), low*y, high*y);
        const float correction = .9f * amount * (p.g-target);
        v[0] += correction;
        v[1] -= correction;
        v[2] += correction;
    }
}

// In an antialiased transition between two nearly uniform surfaces,
// intermediate light is a mixture of the two colours. A narrow colour
// excursion outside that line can leave a coloured keyline even after
// the luminance edge is smooth. Use the two rendered surfaces to bound
// that excursion, without forcing a hue onto textured or saturated edges.
template<class Channel>
void refineRampColour(const FocusRamp& m, int y, int cell, float* strip, const Channel& channel)
{
    const auto sample = [&](int t) -> EdgeRGB {
        const int x = m.x+t*m.dx, v = y+t*m.dy;
        return {channel(x,v,0),channel(x,v,1),channel(x,v,2)};
    };
    const EdgeRGB front = sample(-2*cell), back = sample(4*cell);
    limitRampTint(front, sample(3*cell), strip, 5*cell);
    const float nearY = front.luma(), farY = back.luma();
    const float span = farY-nearY;
    if (std::min(nearY,farY) <= 0.f || std::fabs(span) <= .12f*(nearY+farY)) return;

    const float noise = (sample(-cell-cell/2)-front).norm2() + (sample(5*cell)-back).norm2();
    const float hueGap = (front*(1.f/nearY) - back*(1.f/farY)).norm2();
    const float confidence = rtengine::LIM01(1.2f-18.f*noise/(span*span))
        * rtengine::LIM01(1.3f-20.f*hueGap)
        * rtengine::LIM01((std::fabs(span)/(nearY+farY)-.12f)*6.f);
    if (confidence <= 0.f) return;

    for (int i = 0; i < 5*cell; ++i) {
        float* pixel = strip+3*i;
        const EdgeRGB p{pixel[0],pixel[1],pixel[2]};
        const float luma = p.luma();
        if (luma <= 0.f) continue;
        const float t = rtengine::LIM01((luma-nearY)/span);
        const EdgeRGB mixed = front + (back-front)*t;
        const EdgeRGB sameY = mixed*(luma/mixed.luma());
        // Preserve distinct third colours and substantial local detail.
        const float deviation = (p-sameY).norm2()/(luma*luma);
        const float amount = confidence * rtengine::LIM01(1.45f-24.f*deviation)
            * rtengine::LIM01(1.4f-3.f*std::fabs(luma-mixed.luma())/luma);
        // Retain luminance texture. Only pull a small overshoot back
        // toward the endpoint when it coincides with a colour fringe.
        const float fringe = rtengine::LIM01((deviation-.0008f)*180.f);
        const auto fixed = p + (sameY-p)*(amount*.85f) + (mixed-sameY)*(amount*.65f*fringe);
        pixel[0] = fixed.r;
        pixel[1] = fixed.g;
        pixel[2] = fixed.b;
    }
}

// A dark background line can end partway along a soft silhouette. As
// the background colour changes, individual scanlines start or stop
// matching the two-surface model. Integrate light along the silhouette
// over one depth cell to keep that decision from drawing a seam.
// Work in linear light and taper to zero on both sides of the ramp.
template<class Channel>
void featherFocusRamps(const FocusContours& contours, const Channel& channel)
{
    const int cell = contours.cell;
    const int length = 5*cell;
    const int h = int(contours.ramps.size());
    if (!cell) return;
    // Only store the narrow strips. Finish every read before writing so
    // horizontal and vertical edges never sample partially filtered pixels.
    std::vector<std::vector<float>> strips(h);
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int y = 0; y < h; ++y) {
        const auto& row = contours.ramps[y];
        if (row.empty()) continue;
        strips[y].resize(row.size()*length*3);
        float* out = strips[y].data();
        for (const auto& m : row) {
            // A triangular footprint centred on the current sample. Step
            // by whole pixels on the dominant tangent axis, interpolating
            // the other coordinate so slanted outlines retain their shape.
            const float norm = 1.f/((cell+1)*(cell+1));
            for (int j = -cell; j <= cell; ++j) {
                const float shift = j*m.slope;
                const int base = int(std::floor(shift));
                const float fraction = shift-base;
                const float weight = (cell+1-std::abs(j))*norm;
                const int x0 = m.x + (m.normalX ? base : j) - 2*cell*m.dx;
                const int y0 = y + (m.normalX ? j : base) - 2*cell*m.dy;
                for (int i = 0; i < length; ++i) {
                    const int x1 = x0+i*m.dx, y1 = y0+i*m.dy;
                    for (int c = 0; c < 3; ++c) {
                        const float a = channel(x1,y1,c);
                        const float b = channel(x1 + (m.normalX ? 1 : 0), y1 + (m.normalX ? 0 : 1), c);
                        out[3*i+c] += weight*(a + fraction*(b-a));
                    }
                }
            }
            refineRampColour(m, y, cell, out, channel);
            out += 3*length;
        }
    }
    // Fill gaps with the secondary scan first. The scan closest to
    // the normal takes precedence wherever the two footprints overlap.
    for (bool primary : {false, true}) {
        for (int y = 0; y < h; ++y) {
            const float* in = strips[y].data();
            for (const auto& m : contours.ramps[y]) {
                const bool aligned = m.normalX == (m.dx != 0);
                if (aligned != primary) {
                    in += 3*length;
                    continue;
                }
                // Project the circular pupil along this scanline. Its
                // cross-section is a semicircle with a fractional rim.
                float taps[7] = {};
                const float r = m.spread*std::sqrt(1.f+m.slope*m.slope);
                const int count = std::min(6,int(r+1.f));
                for (int j = 1; j <= count; ++j) {
                    const float t = rtengine::LIM01(1.f-j/(r+1.f));
                    taps[j] = std::sqrt(t*(2.f-t));
                }
                for (int i = 1; i < length-1; ++i) {
                    const float t = rtengine::LIM01(std::min(float(i)-m.inset*cell, .5f*(length-i))/cell);
                    const float weight = m.strength*t*t*(3.f-2.f*t);
                    const int x1 = m.x+(i-2*cell)*m.dx, y1 = y+(i-2*cell)*m.dy;
                    for (int c = 0; c < 3; ++c) {
                        float& v = channel(x1,y1,c);
                        const float* p = in+3*i+c;
                        float light = p[0] + m.antialias*((p[-3]-p[0])+(p[3]-p[0]));
                        if (m.spread > 0.f) {
                            const int reach = std::min({count,i,length-1-i});
                            float sum = p[0], area = 1.f;
                            for (int j = 1; j <= reach; ++j) {
                                sum += taps[j]*(p[-3*j]+p[3*j]);
                                area += 2.f*taps[j];
                            }
                            light += rtengine::LIM01(m.spread)*(sum/area-light);
                        }
                        v += weight*(light-v);
                    }
                }
                in += 3*length;
            }
        }
    }
}

template<class Channel>
void applyFocusContours(FocusContours& contours, const Channel& channel)
{
    const int cell = contours.cell;
    const int ref = 5*cell;
    // Read the rendered background before any corrections. Crossing
    // profiles at a corner must never feed each other.
    for (auto& row : contours.rows) {
        for (auto& m : row) {
            for (int c = 0; c < 3; ++c) {
                m.behind[c] = channel(m.x+ref*m.dx,m.y+ref*m.dy,c);
            }
            // Only borrow light from a stable blur. Leave a real gradient
            // behind the subject alone, as well as already-correct colours.
            const EdgeRGB far{m.behind[0], m.behind[1], m.behind[2]};
            const EdgeRGB outer{channel(m.x+6*cell*m.dx,m.y+6*cell*m.dy,0),
                                channel(m.x+6*cell*m.dx,m.y+6*cell*m.dy,1),
                                channel(m.x+6*cell*m.dx,m.y+6*cell*m.dy,2)};
            const float inv = 1.f/(m.background-m.foreground).norm2();
            m.confidence *= rtengine::LIM01(1.5f-35.f*(far-outer).norm2()*inv);
            m.confidence *= rtengine::LIM01(((far-m.background).norm2()*inv-.0025f)*80.f);
        }
    }
    for (const auto& row : contours.rows) {
        for (const auto& m : row) {
            if (m.confidence <= 0.f) continue;
            const float colour[] = {m.foreground.r, m.foreground.g, m.foreground.b};
            for (int t = m.edge-cell; t < ref; ++t) {
                const float bg = t < m.edge+cell ? m.coverage[t-m.edge+cell] : 1.f;
                if (bg < .015f) continue;
                const float fade = rtengine::LIM01(float(ref-t)/(3*cell));
                const float weight = m.confidence*fade*fade*(3.f-2.f*fade);
                for (int c = 0; c < 3; ++c) {
                    float& value = channel(m.x+t*m.dx,m.y+t*m.dy,c);
                    const float mixed = colour[c] + bg*(m.behind[c]-colour[c]);
                    value += weight*(mixed-value);
                }
            }
        }
    }
}

bool compositeDepth(const Imagefloat* src, Imagefloat* dst, const LensBlurParams& params,
                    const lenscharacter::Traits& traits, double fullW, double fullH,
                    int originX, int originY, double s, const std::vector<float>& coc,
                    float nearest, float farthest, const std::function<bool()>& superseded,
                    float* frontPixels = nullptr, const NearSample* nearSamples = nullptr,
                    FocusContours* contours = nullptr)
{
    const int W = src->getWidth(), H = src->getHeight();
    const double diagonal = std::sqrt(fullW * fullW + fullH * fullH);
    const float white = 65535.f;
    if (farthest < 0.5f && nearest > -0.5f) {
        if (traits.glow <= 0.01f) {
            return false;
        }

        // Nothing out of focus, but the lens still veils.
        if (dst != src) {
            for (int y = 0; y < H; ++y) {
                std::copy(src->r(y), src->r(y) + W, dst->r(y));
                std::copy(src->g(y), src->g(y) + W, dst->g(y));
                std::copy(src->b(y), src->b(y) + W, dst->b(y));
            }
        }

        focusGlow(dst, traits.glow, diagonal / s);
        return true;
    }

    // Signed centres, nearest first.
    std::vector<float> centres;
    const std::vector<float> front = layerRadii(-nearest, params.focusMode == 1 ? 1.42f : 1.26f);
    const std::vector<float> behind = layerRadii(farthest, params.focusMode == 1 ? 1.42f : 1.26f);

    for (auto it = front.rbegin(); it != front.rend(); ++it) {
        centres.push_back(-*it);
    }

    centres.push_back(0.f);
    centres.insert(centres.end(), behind.begin(), behind.end());

    std::vector<float> out(static_cast<size_t>(W) * H * 3, 0.f);
    LayerFrame frame;
    frame.src = src;
    frame.coc = coc.data();
    frame.out = out.data();
    frame.white = white;
    frame.W = W;
    frame.H = H;
    frame.fullW = fullW;
    frame.fullH = fullH;
    frame.originX = originX;
    frame.originY = originY;
    frame.scale = s;
    frame.boost = static_cast<float>(params.bokeh / 100.0) * 24.f;
    frame.traits = &traits;
    frame.front = frontPixels;
    frame.nearSamples = nearSamples;
    const RadiusSupport support(coc, nearSamples, W, H, nearest, farthest);
    frame.support = &support;

    // Under-painting: the whole picture, well blurred. It only shows where a
    // blurred foreground thins out over something the layers behind it had
    // no colour for, in place of that foreground's own sharp pixels.
    {
        BlurLayer under;
        under.centre = 0.5f * std::max(farthest, -nearest);
        if (params.focusMode != 1 && nearest < -3.f) {
            frame.backScale = .75f / -nearest;
            under.centre = std::max(under.centre, -nearest * 1.12f);
        }
        under.below = under.above = under.centre;
        under.first = under.last = true;
        compositeLayer(frame, under, true);
    }

    const int count = static_cast<int>(centres.size());

    for (int k = count - 1; k >= 0; --k) {
        if (superseded && superseded()) {
            return false;
        }
        BlurLayer layer;
        layer.centre = centres[k];
        layer.first = k == 0;
        layer.last = k == count - 1;
        layer.below = layer.first ? layer.centre : centres[k - 1];
        layer.above = layer.last ? layer.centre : centres[k + 1];
        compositeLayer(frame, layer, false);
        if (layer.centre == 0.f && farthest > 8.f && !nearSamples && params.focusMode != 1) {
            resolveFocalRamp(frame);
        }
        if (layer.centre == 0.f && contours && nearest <= -.5f) {
            applyFocusContours(*contours, [&](int x, int y, int c) -> float& {
                return out[3*(size_t(y)*W+x)+c];
            });
        }
        if (layer.centre == 0.f && nearest < -.5f && params.focusMode != 1) {
            if (nearest < -4.f && farthest >= -.5f) {
                extendBackground(frame, -nearest);
            }
            resolveNearRamp(frame);
        }
    }

    // With nothing blurred in front of the focus plane, a pixel in focus is
    // its own colour laid over everything behind it: it keeps its exact
    // value.
    const bool keepSharp = nearest > -0.5f;

#ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 16)
#endif
    for (int y = 0; y < H; ++y) {
        const float *o = &out[static_cast<size_t>(y) * W * 3];
        const float *cocRow = &coc[static_cast<size_t>(y) * W];
        const float *sr = src->r(y);
        const float *sg = src->g(y);
        const float *sb = src->b(y);
        float *dr = dst->r(y);
        float *dg = dst->g(y);
        float *db = dst->b(y);

        for (int x = 0; x < W; ++x, o += 3) {
            if (keepSharp && cocRow[x] == 0.f) {
                dr[x] = sr[x];
                dg[x] = sg[x];
                db[x] = sb[x];
            } else {
                dr[x] = o[0];
                dg[x] = o[1];
                db[x] = o[2];
            }
        }
    }

    if (contours) {
        const auto channel = [&](int x, int y, int c) -> float& {
            return c == 0 ? dst->r(y)[x] : (c == 1 ? dst->g(y)[x] : dst->b(y)[x]);
        };
        if (keepSharp) applyFocusContours(*contours, channel);
        // The tangent can cross back onto the foreground. Wait until
        // it covers the underpainting before sampling along the edge.
        featherFocusRamps(*contours, channel);
    }
    focusGlow(dst, traits.glow, diagonal / s);
    return true;
}

// The sensor's noise, which a real defocused background keeps: the lens blurs
// the light, the noise comes after it. Averaging it away with the picture
// leaves a background of plastic behind a subject with grain.
class SensorNoise
{
public:
    // Measures it on the flattest parts of the picture, stop by stop, as
    // brightness and two colour differences: demosaicing and denoising leave
    // far less of the colour part. What is clean measures as nothing.
    explicit SensorNoise(const Imagefloat &src)
    {
        const int W = src.getWidth();
        const int H = src.getHeight();
        constexpr int block = 8;
        const int stride = std::max(block, static_cast<int>(std::sqrt(static_cast<double>(W) * H / 40000.0)));
        const int rows = (H - 2 - block) / stride + 1;
        const int columns = (W - 2 - block) / stride + 1;

        // The probe judges the blur without it.
        static const bool off = std::getenv("STEEP_LENSBLUR_NO_NOISE") != nullptr;
        if (off || W < 64 || H < 64) {
            return;
        }

        struct Sample {
            float level;
            float noise[3];
        };
        std::vector<Sample> samples(static_cast<size_t>(rows) * columns);
#ifdef _OPENMP
        #pragma omp parallel for schedule(static)
#endif
        for (int j = 0; j < rows; ++j) {
            for (int i = 0; i < columns; ++i) {
                Sample &sample = samples[static_cast<size_t>(j) * columns + i];
                float sum = 0.f;
                float energy[3] = {};
                for (int y = 1 + j * stride; y < 1 + j * stride + block; ++y) {
                    for (int x = 1 + i * stride; x < 1 + i * stride + block; ++x) {
                        const auto detail = [x, y](const auto &plane) {
                            return plane(y)[x] - 0.25f * (plane(y)[x - 1] + plane(y)[x + 1] + plane(y - 1)[x] + plane(y + 1)[x]);
                        };
                        const float r = detail([&](int at) { return src.r(at); });
                        const float g = detail([&](int at) { return src.g(at); });
                        const float b = detail([&](int at) { return src.b(at); });
                        sum += 0.25f * src.r(y)[x] + 0.5f * src.g(y)[x] + 0.25f * src.b(y)[x];
                        // Three axes that noise alike in every colour leaves independent.
                        energy[0] += rtengine::SQR((r + g + b) / 3.f);
                        energy[1] += rtengine::SQR(r - b);
                        energy[2] += rtengine::SQR(g - 0.5f * (r + b));
                    }
                }
                for (int c = 0; c < 3; ++c) {
                    sample.noise[c] = std::sqrt(energy[c] / (block * block));
                }
                sample.level = stopOf(sum / (block * block));
            }
        }

        std::array<std::vector<float>, STOPS> bins[3];
        for (const Sample &sample : samples) {
            for (int c = 0; c < 3; ++c) {
                bins[c][static_cast<int>(sample.level + 0.5f)].push_back(sample.noise[c]);
            }
        }
        for (int c = 0; c < 3; ++c) {
            constexpr float unknown = std::numeric_limits<float>::max();
            float *const sigma = sigma_[c];
            std::fill(sigma, sigma + STOPS, unknown);
            // Not where the picture is clipped, at either end.
            for (int k = 1; k <= 13; ++k) {
                auto &bin = bins[c][k];
                if (bin.size() >= 20) {
                    const auto low = bin.begin() + bin.size() / 7;
                    std::nth_element(bin.begin(), low, bin.end());
                    sigma[k] = *low / tile().detail;
                    any_[c] = true;
                }
            }
            if (!any_[c]) {
                std::fill(sigma, sigma + STOPS, 0.f);
                continue;
            }
            // Noise grows with light, by no more than its root. What breaks
            // that is texture: foliage has no flat parts to measure.
            for (int k = STOPS - 2; k >= 0; --k) {
                sigma[k] = std::min(sigma[k], sigma[k + 1]);
            }
            for (int k = 1; k < STOPS; ++k) {
                sigma[k] = std::min(sigma[k], sigma[k - 1] * 1.41421356f);
            }
        }
    }

    // Gives it back where the blur took it.
    void apply(Imagefloat &image, const std::vector<float> &coc, int originX, int originY) const
    {
        if (!any_[0] && !any_[1] && !any_[2]) {
            return;
        }
        const int W = image.getWidth();
        const int H = image.getHeight();
        const std::vector<float> &grain = tile().value;
#ifdef _OPENMP
        #pragma omp parallel for schedule(static)
#endif
        for (int y = 0; y < H; ++y) {
            float *const rows[3] = {image.r(y), image.g(y), image.b(y)};
            const float *const radius = &coc[static_cast<size_t>(y) * W];
            for (int x = 0; x < W; ++x) {
                const float lost = rtengine::LIM01((std::fabs(radius[x]) - 0.5f) / 1.5f);
                if (lost <= 0.f) {
                    continue;
                }
                const float level = stopOf(0.25f * rows[0][x] + 0.5f * rows[1][x] + 0.25f * rows[2][x]);
                const int k = std::min(static_cast<int>(level), STOPS - 2);
                const float t = level - k;
                float noise[3];
                for (int c = 0; c < 3; ++c) {
                    const float sigma = sigma_[c][k] + t * (sigma_[c][k + 1] - sigma_[c][k]);
                    // Each reads the tile from a place of its own.
                    const int u = (originX + x + c * 191) & (TILE - 1);
                    const int v = (originY + y + c * 317) & (TILE - 1);
                    noise[c] = lost * sigma * grain[static_cast<size_t>(v) * TILE + u];
                }
                const float even = noise[0] - noise[2] / 3.f;
                const float delta[3] = {even + 0.5f * noise[1], even + noise[2], even - 0.5f * noise[1]};
                for (int c = 0; c < 3; ++c) {
                    // Never through black, which would lift the average.
                    rows[c][x] += std::max(delta[c], -0.5f * std::max(rows[c][x], 0.f));
                }
            }
        }
    }

private:
    static constexpr int STOPS = 18;
    static constexpr int TILE = 512;

    // Stops above 2^-14 of white.
    static float stopOf(float level)
    {
        return rtengine::LIM(1.4426950f * xlogf(std::max(level, 1.f)) - 2.f, 0.f, STOPS - 1.f);
    }

    // Unit noise as fine as a demosaiced picture's, wrapping at the edges.
    struct Tile {
        std::vector<float> value;
        float detail; // what the measurement above reads on it
    };
    static const Tile &tile()
    {
        static const Tile result = [] {
            constexpr int mask = TILE - 1;
            std::vector<float> white(TILE * TILE);
            std::mt19937 random(20261221);
            for (float &w : white) {
                // Close to a normal distribution, and the same on every platform.
                float sum = 0.f;
                for (int i = 0; i < 6; ++i) {
                    sum += static_cast<float>(random() >> 8) / 16777216.f;
                }
                w = sum - 3.f;
            }
            const auto smooth = [](const std::vector<float> &from, int across, int down) {
                std::vector<float> to(from.size());
                for (int y = 0; y < TILE; ++y) {
                    for (int x = 0; x < TILE; ++x) {
                        to[y * TILE + x] = from[y * TILE + x]
                            + 0.15f * (from[((y - down) & mask) * TILE + ((x - across) & mask)]
                                      + from[((y + down) & mask) * TILE + ((x + across) & mask)]);
                    }
                }
                return to;
            };
            Tile t;
            t.value = smooth(smooth(white, 1, 0), 0, 1);
            double energy = 0.0;
            for (float v : t.value) {
                energy += static_cast<double>(v) * v;
            }
            const float scale = static_cast<float>(1.0 / std::sqrt(energy / t.value.size()));
            for (float &v : t.value) {
                v *= scale;
            }
            energy = 0.0;
            for (int y = 0; y < TILE; ++y) {
                for (int x = 0; x < TILE; ++x) {
                    const auto at = [&](int dx, int dy) { return t.value[((y + dy) & mask) * TILE + ((x + dx) & mask)]; };
                    const double detail = at(0, 0) - 0.25f * (at(-1, 0) + at(1, 0) + at(0, -1) + at(0, 1));
                    energy += detail * detail;
                }
            }
            t.detail = static_cast<float>(std::sqrt(energy / t.value.size()));
            return t;
        }();
        return result;
    }

    float sigma_[3][STOPS] = {};
    bool any_[3] = {};
};

// Where the outline of something solid is near: a rail or a branch narrower
// than its own blur is all outline, and is better left as the depth map has it.
std::vector<int> solidShapes(const std::vector<float>& coc, int W, int H, float maxRadius, int reach)
{
    const float solid = -std::max(2.f, .15f * maxRadius);
    const int thick = std::max(3, int(std::ceil(.45f * maxRadius)));
    const auto clear = nearestSource(W, H, thick, [&](size_t i) { return coc[i] >= solid; });
    return nearestSource(W, H, reach + 2 * thick, [&](size_t i) { return coc[i] < solid && clear[i] < 0; });
}

// The depth map is coarser than the picture, so what lies just outside a
// near subject reads a little nearer than it is. Next to a sharp street that
// is enough to count a strip of it, tens of pixels wide, as foreground: signs
// the photo shows were blurred and redrawn from a guess, and the subject got
// a milky band of even width. Such pixels take the depth found further out.
void releaseBackground(std::vector<float>& coc, const std::vector<int>& shapes, int W, int H, float maxRadius, float mapPixel)
{
    const float solid = -std::max(2.f, .15f * maxRadius);
    const int reach = rtengine::LIM(int(std::lround(10.f * mapPixel)), 2, 160);
    const auto front = nearestSource(W, H, reach, [&](size_t i) { return coc[i] < solid; });
    const auto clear = nearestSource(W, H, 2 * reach, [&](size_t i) { return front[i] < 0; });
    const auto distance = [W](int x, int y, int q) {
        return std::hypot(float(q % W - x), float(q / W - y));
    };
    std::vector<float> lifted(coc);
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const size_t i = size_t(y) * W + x;
            const int q = front[i], b = clear[i];
            // Only beside a real step: a floor running into focus crosses
            // the threshold gently and keeps its slope.
            if (q < 0 || b < 0 || shapes[i] < 0 || coc[i] < solid || coc[b] <= coc[i]) {
                continue;
            }
            const float d = std::max(1.f, distance(x, y, q));
            const int ix = rtengine::LIM(int(std::lround(q % W + (q % W - x) * 3.f / d)), 0, W - 1);
            const int iy = rtengine::LIM(int(std::lround(q / W + (q / W - y) * 3.f / d)), 0, H - 1);
            if (std::min(coc[q], coc[size_t(iy) * W + ix]) > 1.5f * solid) {
                continue;
            }
            const float t = rtengine::LIM01((reach - d) / (.4f * reach));
            lifted[i] += t * t * (3.f - 2.f * t) * (coc[b] - coc[i]);
        }
    }
    coc.swap(lifted);
}

// Moves the outline of a near subject to where the picture shows it. Left
// some pixels inside the subject, its edge stays behind as background: a thin
// dark line that is neither blurred with the subject nor part of the street,
// and that the blur behind it spreads further. Each pixel beside the outline
// goes to the side its colour belongs to, working away from the outline, so
// that a dark sign further off is never taken for the subject.
void snapOutline(const Imagefloat& src, std::vector<float>& coc, const std::vector<int>& shapes, int W, int H, float maxRadius, float diagonal)
{
    const float solid = -std::max(2.f, .15f * maxRadius);
    const int band = std::min(rtengine::LIM(int(std::lround(.0035f * diagonal)), 2, 40),
                              std::max(2, int(.3f * maxRadius)));
    const auto near = nearestSource(W, H, 3 * band, [&](size_t i) { return coc[i] < solid; });
    const auto clear = nearestSource(W, H, 3 * band, [&](size_t i) { return coc[i] >= solid; });
    const auto distance = [W](size_t i, int q) {
        const float dx = int(i % W) - q % W, dy = int(i / W) - q / W;
        return std::sqrt(dx * dx + dy * dy);
    };

    // The two sides' own colours, from a little way off the outline.
    struct Side { EdgeRGB sum[2]; float n[2], square; };
    const int pitch = std::max(2, band / 2);
    const int gw = (W + pitch - 1) / pitch, gh = (H + pitch - 1) / pitch;
    std::vector<Side> grid(size_t(gw) * gh, Side{});
#ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 4)
#endif
    for (int j = 0; j < gh; ++j) {
        for (int y = j * pitch; y < std::min(H, (j + 1) * pitch); ++y) {
            for (int x = 0; x < W; ++x) {
                const size_t i = size_t(y) * W + x;
                const bool front = coc[i] < solid;
                const int q = front ? clear[i] : near[i];
                if (q < 0 || distance(i, q) <= band) continue;
                Side& cell = grid[size_t(j) * gw + x / pitch];
                EdgeRGB& sum = cell.sum[front];
                sum = {sum.r + src.r(y)[x], sum.g + src.g(y)[x], sum.b + src.b(y)[x]};
                ++cell.n[front];
                if (!front) cell.square += EdgeRGB{src.r(y)[x], src.g(y)[x], src.b(y)[x]}.norm2();
            }
        }
    }
    {
        std::vector<Side> pass(grid.size());
        const auto spread = [&](const std::vector<Side>& from, std::vector<Side>& to, int di, int dj) {
#ifdef _OPENMP
            #pragma omp parallel for schedule(static)
#endif
            for (int j = 0; j < gh; ++j) {
                for (int i = 0; i < gw; ++i) {
                    Side total{};
                    for (int t = -5; t <= 5; ++t) {
                        const int u = i + t * di, v = j + t * dj;
                        if (u < 0 || v < 0 || u >= gw || v >= gh) continue;
                        const Side& cell = from[size_t(v) * gw + u];
                        for (int k = 0; k < 2; ++k) {
                            total.sum[k] = {total.sum[k].r + cell.sum[k].r, total.sum[k].g + cell.sum[k].g, total.sum[k].b + cell.sum[k].b};
                            total.n[k] += cell.n[k];
                        }
                        total.square += cell.square;
                    }
                    to[size_t(j) * gw + i] = total;
                }
            }
        };
        spread(grid, pass, 1, 0);
        spread(pass, grid, 0, 1);
    }

    // Pixels beside the outline whose colour says they are on the wrong side.
    std::vector<unsigned char> front(size_t(W) * H);
    std::vector<std::vector<int>> rows(H);
#ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 16)
#endif
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const size_t i = size_t(y) * W + x;
            front[i] = coc[i] < solid;
            const int q = front[i] ? clear[i] : near[i];
            if (q < 0 || shapes[i] < 0 || distance(i, q) > band) continue;
            const Side& cell = grid[size_t(y / pitch) * gw + x / pitch];
            if (cell.n[0] < 4.f || cell.n[1] < 4.f) continue;
            const EdgeRGB back{cell.sum[0].r / cell.n[0], cell.sum[0].g / cell.n[0], cell.sum[0].b / cell.n[0]};
            const EdgeRGB own{cell.sum[1].r / cell.n[1], cell.sum[1].g / cell.n[1], cell.sum[1].b / cell.n[1]};
            const auto delta = own - back;
            const float contrast = delta.norm2();
            // Signs, windows and leaves have the subject's colour in places.
            // Beside those the depth map knows better.
            const float varied = cell.square / cell.n[0] - back.norm2();
            if (contrast < .4f * (own.norm2() + back.norm2()) || varied > .08f * contrast) continue;
            const auto colour = EdgeRGB{src.r(y)[x], src.g(y)[x], src.b(y)[x]} - back;
            const float cover = colour.dot(delta) / contrast;
            const auto off = colour - EdgeRGB{cover * delta.r, cover * delta.g, cover * delta.b};
            if (off.norm2() > .1f * contrast) continue;
            if (front[i] ? cover < .3f : cover >= .3f) rows[y].push_back(int(i));
        }
    }
    std::vector<int> waiting;
    for (const auto& row : rows) waiting.insert(waiting.end(), row.begin(), row.end());

    std::vector<int> moved, left;
    for (int step = 0; step < band && !waiting.empty(); ++step) {
        moved.clear();
        left.clear();
        for (const int i : waiting) {
            const int x = i % W, y = i / W;
            const bool touches = (x > 0 && front[i-1] != front[i]) || (x < W-1 && front[i+1] != front[i])
                || (y > 0 && front[i-W] != front[i]) || (y < H-1 && front[i+W] != front[i]);
            (touches ? moved : left).push_back(i);
        }
        if (moved.empty()) break;
        for (const int i : moved) front[i] = !front[i];
        waiting.swap(left);
    }
    // Lone pixels of either side along the outline would each blur on their own.
    const int around = std::max(1, band / 4);
    const std::vector<unsigned char> labels(front);
#ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 16)
#endif
    for (int y = around; y < H - around; ++y) {
        for (int x = around; x < W - around; ++x) {
            const size_t i = size_t(y) * W + x;
            const int q = coc[i] < solid ? clear[i] : near[i];
            if (q < 0 || shapes[i] < 0 || distance(i, q) > band) continue;
            int count = 0;
            for (int v = -around; v <= around; ++v) {
                for (int u = -around; u <= around; ++u) count += labels[i + v * W + u];
            }
            front[i] = 2 * count > (2 * around + 1) * (2 * around + 1);
        }
    }
    std::vector<float> snapped(coc);
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int y = 0; y < H; ++y) {
        for (size_t i = size_t(y) * W; i < size_t(y + 1) * W; ++i) {
            const bool was = coc[i] < solid;
            if (bool(front[i]) != was) snapped[i] = coc[was ? clear[i] : near[i]];
        }
    }
    coc.swap(snapped);
}

bool depthLensBlur(const Imagefloat *src, Imagefloat *dst, const LensBlurParams &params, double expcomp,
                   int fw, int fh, int originX, int originY, double scale, const PartnerDepth *depth,
                   bool& provisional, const std::function<bool()>& superseded,
                   std::vector<float>* field)
{
    const int W = src->getWidth();
    const int H = src->getHeight();
    const double s = std::max(scale, 1e-3);
    const double fullW = fw > 0 ? fw : W * s;
    const double fullH = fh > 0 ? fh : H * s;

    const lenscharacter::Character *lens = lenscharacter::find(params.lens.raw());
    const auto shape = lenscharacter::shapeName(params.shape.raw());
    lenscharacter::Traits traits = lens
        ? lenscharacter::traitsOf(*lens, params.aperture)
        : lenscharacter::genericTraits(bladeCount(shape), params.cateye / 100.0, params.aperture,
                                       params.glow / 100.0);
    if (lens && lenscharacter::overridesIris(params.shape.raw())) {
        // The focal length, cat eye, edge profile and other lens traits
        // still belong to the preset, including for an explicit circle.
        traits.blades = bladeCount(shape);
        traits.roundness = traits.blades ? 0.f : 1.f;
    }
    const bool plane = params.focusMode == 1;
    const double diagonal = std::sqrt(fullW * fullW + fullH * fullH);

    // Radius of a point at infinity with focus on the nearest thing, in
    // pixels of this buffer.
    const float maxRadius = static_cast<float>(params.amount / 100.0 * lenscharacter::kMaxRadiusOverDiagonal
                                               * std::sqrt(fullW * fullW + fullH * fullH) * traits.discScale / s);

    if (maxRadius < 0.5f) {
        return false;
    }

    if (!plane && (!depth || !depth->valid())) {
        return false;
    }

    const bool pointed = params.focusX >= 0.0 && params.focusY >= 0.0;
    float uFocus = 0.f;

    if (!plane) {
        uFocus = lenscharacter::inverseDistance(params.depth / 100.f, depth->farRatio);

        if (pointed) {
            focusAtPoint(*depth, params.focusX * fullW, params.focusY * fullH, uFocus);
        } else if (params.focusSubject && depth->subjectDepth >= 0.f) {
            // No point placed: the subject is what a photographer focuses on.
            uFocus = lenscharacter::inverseDistance(depth->subjectDepth, depth->farRatio);
        }
    }

    // Tilted plane: the line of focus runs through the focus point, or the
    // middle of the frame.
    const double lineX = (pointed ? params.focusX : 0.5) * fullW;
    const double lineY = (pointed ? params.focusY : 0.5) * fullH;
    // lenscharacter::planeOffset, with its trigonometry taken out of the loop.
    const double planeSin = std::sin(params.planeAngle * RT_PI / 180.0);
    const double planeCos = std::cos(params.planeAngle * RT_PI / 180.0);
    const double planeScale = 1.0 / std::max(1.0, 0.5 * diagonal);

    // White is where the data clips, whatever exposure compensation does to
    // it afterwards: the highlight boost is for light the file could not
    // hold. Nothing here depends on the tone settings, so an exposure drag
    // reuses the blurred image instead of drawing it again.
    (void)expcomp;
    const float white = 65535.f;
    static const bool noRefine = []() {
        // Verification switch: STEEP_LENSBLUR_NO_REFINE=1 reads the depth
        // map by plain interpolation, as before the edge refinement.
        const char *const value = std::getenv("STEEP_LENSBLUR_NO_REFINE");
        return value != nullptr && value[0] != '\0' && value[0] != '0';
    }();
    std::unique_ptr<DepthReader> reader;

    const bool reuse = field && field->size() == size_t(W) * H;
    if (field && !reuse) {
        field->resize(size_t(W) * H);
    }
    const float tolerance = lenscharacter::toleranceAt(params.range, traits.fNumber);
    if (!plane && !reuse) {
        const float span = std::max(1e-6f, 1.f - depth->farRatio);
        // The band at full aperture: the field is kept while the aperture changes.
        const float band = lenscharacter::toleranceOf(params.range);
        reader.reset(new DepthReader(*depth, *src, fullW, fullH, originX, originY, s, white, !noRefine,
                                     (1.f - uFocus - band) / span, (1.f - uFocus + band) / span));
    }

    std::vector<float> coc(static_cast<size_t>(W) * H);
    float nearest = 0.f;
    float farthest = 0.f;

#ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 16) reduction(min:nearest) reduction(max:farthest)
#endif
    for (int y = 0; y < H; ++y) {
        float *row = &coc[static_cast<size_t>(y) * W];
        const float *r = src->r(y);
        const float *g = src->g(y);
        const float *b = src->b(y);

        for (int x = 0; x < W; ++x) {
            float c;

            if (plane) {
                // The far side of the line is behind focus.
                const float offset = static_cast<float>(
                    ((originX + x * s - lineX) * planeSin - (originY + y * s - lineY) * planeCos) * planeScale);
                c = maxRadius * lenscharacter::signedBlur(-offset, 0.f, tolerance);
            } else if (reuse) {
                c = maxRadius * lenscharacter::signedBlur(0.f, (*field)[size_t(y) * W + x], tolerance);
            } else {
                const float d = reader->at(x, y, r[x], g[x], b[x]);
                // What the estimator could not see stays as it is.
                const float offset = d < 0.f ? 0.f : uFocus - lenscharacter::inverseDistance(d, depth->farRatio);
                if (field) {
                    (*field)[size_t(y) * W + x] = offset;
                }
                c = maxRadius * lenscharacter::signedBlur(0.f, offset, tolerance);
            }

            row[x] = c;
            nearest = std::min(nearest, c);
            farthest = std::max(farthest, c);
        }
    }

    if (!plane && !noRefine && nearest < -std::max(3.f, .22f * maxRadius)) {
        const auto shapes = solidShapes(coc, W, H, maxRadius, 40);
        if (superseded && superseded()) return false;
        releaseBackground(coc, shapes, W, H, maxRadius, float(fullW / (s * depth->width)));
        if (superseded && superseded()) return false;
        snapOutline(*src, coc, shapes, W, H, maxRadius, float(std::hypot(fullW, fullH) / s));
        if (superseded && superseded()) return false;
    }

    // Geometry is independent of amount. Keep the cached field intact
    // and estimate coverage only for contours visible at this aperture.
    FocusContours contours;
    if (!plane && !noRefine && farthest > 4.f) {
        if (superseded && superseded()) return false;
        alignFocusContours(*src, coc, maxRadius, float(fullW / (s * depth->width)), contours);
        if (superseded && superseded()) return false;
    }

    // Keep the signed focus field at crop resolution. Bound only the
    // multi-layer compositor, in scene-linear light, during fit-view edits.
    const SensorNoise noise(*src); // before `dst`, which may be the same picture, is written
    const int noiseX = static_cast<int>(originX / s);
    const int noiseY = static_cast<int>(originY / s);
    const int step = provisional ? std::min(6, int(std::ceil(std::sqrt(double(W) * H / 320000.0)))) : 1;
    provisional = step > 1;
    if (!provisional) {
        if (!compositeDepth(src, dst, params, traits, fullW, fullH, originX, originY, s,
                            coc, nearest, farthest, superseded, nullptr, nullptr, &contours)) {
            return false;
        }
        noise.apply(*dst, coc, noiseX, noiseY);
        return true;
    }
    const int w = (W + step - 1) / step, h = (H + step - 1) / step;
    Imagefloat small(w, h), blurred(w, h);
    std::vector<float> radii(size_t(w) * h);
    std::vector<NearSample> nearSamples;
    if (!plane && farthest - nearest > 1.5f * step) {
        nearSamples.resize(size_t(w) * h);
    }
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float r = 0, g = 0, b = 0, c = 0;
            float lo = farthest, hi = nearest;
            const int endY = std::min(H, (y + 1) * step), endX = std::min(W, (x + 1) * step);
            for (int v = y * step; v < endY; ++v) {
                for (int u = x * step; u < endX; ++u) {
                    r += src->r(v)[u];
                    g += src->g(v)[u];
                    b += src->b(v)[u];
                    const float z = coc[size_t(v) * W + u];
                    c += z;
                    lo = std::min(lo, z);
                    hi = std::max(hi, z);
                }
            }
            int count = (endY - y * step) * (endX - x * step);
            if (!nearSamples.empty() && hi - lo > 1.5f * step) {
                // Only visit mixed cells twice. Each surface receives its
                // actual fraction of the cell, including at partial borders.
                NearSample a{};
                int n = 0;
                for (int v = y * step; v < endY; ++v) {
                    for (int u = x * step; u < endX; ++u) {
                        const float z = coc[size_t(v) * W + u];
                        if (z < .5f * (lo + hi)) {
                            a.r += src->r(v)[u];
                            a.g += src->g(v)[u];
                            a.b += src->b(v)[u];
                            a.coc += z;
                            ++n;
                        }
                    }
                }
                r -= a.r;
                g -= a.g;
                b -= a.b;
                c -= a.coc;
                nearSamples[size_t(y) * w + x] = {a.r/n, a.g/n, a.b/n, a.coc/(step*n), float(n)/count};
                count -= n;
            }
            const float inv = 1.f / count;
            small.r(y)[x] = r * inv;
            small.g(y)[x] = g * inv;
            small.b(y)[x] = b * inv;
            radii[size_t(y) * w + x] = c * inv / step;
        }
    }
    // A sharp background pixel can still receive light from a defocused
    // foreground. Keep that contribution separate for guided upsampling.
    std::vector<float> front;
    if (!plane && nearest < -.5f * step && farthest >= -.5f)
        front.resize(size_t(w) * h * 4, 0.f);
    if (!compositeDepth(&small, &blurred, params, traits, fullW, fullH, originX, originY,
                        s * step, radii, nearest / step, farthest / step, superseded,
                        front.empty() ? nullptr : front.data(), nearSamples.empty() ? nullptr : nearSamples.data())) {
        return false;
    }
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int y = 0; y < H; ++y) {
        const float v = std::max(0.f, (y + 0.5f) / step - 0.5f);
        const int y0 = int(v), y1 = std::min(y0 + 1, h - 1);
        for (int x = 0; x < W; ++x) {
            const float u = std::max(0.f, (x + 0.5f) / step - 0.5f);
            const int x0 = int(u), x1 = std::min(x0 + 1, w - 1);
            const float mix = std::min(1.f, std::abs(coc[size_t(y) * W + x]) / step);
            float spill[4] = {};
            if (!front.empty() && mix < 1.f) {
                const auto cell = [&](int i, int j) { return &front[(size_t(j)*w+i)*4]; };
                for (int k = 0; k < 4; ++k) {
                    const float top = cell(x0,y0)[k] + (u-x0)*(cell(x1,y0)[k]-cell(x0,y0)[k]);
                    const float bottom = cell(x0,y1)[k] + (u-x0)*(cell(x1,y1)[k]-cell(x0,y1)[k]);
                    spill[k] = top + (v-y0)*(bottom-top);
                }
            }
            const auto sample = [&](float sharp, const float* a, const float* b, int channel) {
                sharp += spill[channel] - sharp * spill[3];
                const float top = a[x0] + (u - x0) * (a[x1] - a[x0]);
                const float bottom = b[x0] + (u - x0) * (b[x1] - b[x0]);
                return sharp + mix * (top + (v - y0) * (bottom - top) - sharp);
            };
            dst->r(y)[x] = sample(src->r(y)[x], blurred.r(y0), blurred.r(y1), 0);
            dst->g(y)[x] = sample(src->g(y)[x], blurred.g(y0), blurred.g(y1), 1);
            dst->b(y)[x] = sample(src->b(y)[x], blurred.b(y0), blurred.b(y1), 2);
        }
    }
    const auto channel = [&](int x, int y, int c) -> float& {
        return c == 0 ? dst->r(y)[x] : (c == 1 ? dst->g(y)[x] : dst->b(y)[x]);
    };
    applyFocusContours(contours, channel);
    featherFocusRamps(contours, channel);
    noise.apply(*dst, coc, noiseX, noiseY);
    return true;
}

// STEEP_LENSBLUR_DEPTH=<binary PGM>: a depth map to use in place of the
// estimated one (0 near .. maxval far, stretched over the frame), with
// STEEP_LENSBLUR_FAR its farRatio. For tools/lensblur_probe.py, which needs
// a scene whose distances it knows.
std::shared_ptr<const PartnerDepth> probeDepth(int fullW, int fullH)
{
    static std::mutex mutex;
    static std::shared_ptr<PartnerDepth> loaded;
    static bool tried = false;

    const char *path = std::getenv("STEEP_LENSBLUR_DEPTH");

    if (!path || !*path) {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(mutex);

    if (!tried) {
        tried = true;
        std::FILE *file = std::fopen(path, "rb");

        if (file) {
            int w = 0, h = 0, maxval = 0;
            char magic[3] = {0, 0, 0};

            if (std::fscanf(file, "%2s %d %d %d", magic, &w, &h, &maxval) == 4 && magic[0] == 'P' && magic[1] == '5'
                    && w > 0 && h > 0 && w <= 16384 && h <= 16384 && maxval > 0 && maxval < 65536) {
                std::fgetc(file);   // the single whitespace after maxval
                const size_t bytes = maxval > 255 ? 2 : 1;
                std::vector<unsigned char> data(static_cast<size_t>(w) * h * bytes);

                if (std::fread(data.data(), 1, data.size(), file) == data.size()) {
                    auto depth = std::make_shared<PartnerDepth>();
                    depth->width = w;
                    depth->height = h;
                    depth->depth(w, h);

                    for (int y = 0; y < h; ++y) {
                        for (int x = 0; x < w; ++x) {
                            const size_t i = (static_cast<size_t>(y) * w + x) * bytes;
                            const int v = bytes == 2 ? (data[i] << 8 | data[i + 1]) : data[i];
                            depth->depth[y][x] = static_cast<float>(v) / maxval;
                        }
                    }

                    const char *farRatio = std::getenv("STEEP_LENSBLUR_FAR");
                    depth->farRatio = farRatio ? static_cast<float>(std::atof(farRatio)) : 0.f;
                    loaded = depth;
                }
            }

            std::fclose(file);
        }

        if (!loaded) {
            std::fprintf(stderr, "Lens Blur: could not read STEEP_LENSBLUR_DEPTH=%s\n", path);
        }
    }

    if (!loaded) {
        return nullptr;
    }

    // The map covers whatever frame asks for it (one photo per probe run).
    loaded->fullWidth = fullW;
    loaded->fullHeight = fullH;
    return loaded;
}

} // namespace

void ImProcFunctions::lensBlur(LabImage *lab, const LensBlurParams &params, int fw, int fh,
                               int originX, int originY, double scale, const PartnerDepth *depth)
{
    // The depth model works on the scene-linear image (lensBlurScene).
    if (!params.enabled || params.amount <= 0.0 || params.model >= 2) {
        return;
    }

    legacyLensBlur(lab, params, fw, fh, originX, originY, scale, depth);
}

bool ImProcFunctions::lensBlurSceneActive(const LensBlurParams &params)
{
    return params.enabled && params.amount > 0.0 && params.model >= 2;
}

bool ImProcFunctions::lensBlurSceneNeedsDepth(const LensBlurParams &params)
{
    return lensBlurSceneActive(params) && params.focusMode != 1;
}

bool ImProcFunctions::lensBlurSceneNeedsSubject(const LensBlurParams &params)
{
    return lensBlurSceneNeedsDepth(params) && params.focusSubject && (params.focusX < 0.0 || params.focusY < 0.0);
}

std::string ImProcFunctions::lensBlurSceneKey(const LensBlurParams &params, double expcomp)
{
    char numbers[256];
    // Exposure compensation is not part of it: see depthLensBlur's white.
    (void)expcomp;
    std::snprintf(numbers, sizeof(numbers), "%d|%.4f|%.4f|%.4f|%d|%d|%.4f|%.6f|%.6f|%d|%.4f|%.4f|%d|", params.model,
                  params.amount, params.cateye, params.bokeh, params.depth, params.range, params.aperture,
                  params.focusX, params.focusY, params.focusMode, params.planeAngle, params.glow,
                  params.focusSubject ? 1 : 0);
    return std::string(numbers) + params.shape.raw() + "|" + params.lens.raw();
}

bool ImProcFunctions::lensBlurScene(const Imagefloat *src, Imagefloat *dst, const LensBlurParams &params,
                                    double expcomp, int fw, int fh, int originX, int originY, double scale,
                                    const PartnerDepth *depth)
{
    bool provisional = false;
    return renderLensPreview(src, dst, params, expcomp, fw, fh, originX, originY, scale, depth, provisional, {});
}

bool rtengine::renderLensPreview(const Imagefloat* src, Imagefloat* dst, const LensBlurParams& params,
                                 double expcomp, int fw, int fh, int originX, int originY, double scale,
                                 const PartnerDepth* depth, bool& provisional, const std::function<bool()>& superseded,
                                 std::vector<float>* field)
{
    if (!src || !dst || !ImProcFunctions::lensBlurSceneActive(params)
            || src->getWidth() != dst->getWidth() || src->getHeight() != dst->getHeight()) {
        return false;
    }

    const double s = std::max(scale, 1e-3);
    const int fullW = fw > 0 ? fw : static_cast<int>(src->getWidth() * s);
    const int fullH = fh > 0 ? fh : static_cast<int>(src->getHeight() * s);
    const std::shared_ptr<const PartnerDepth> probe = probeDepth(fullW, fullH);

    if (probe) {
        depth = probe.get();
        // Allow the CLI probe to exercise the same reduced pass as a drag.
        const char* preview = std::getenv("STEEP_LENSBLUR_PROBE_PREVIEW");
        provisional = provisional || (preview && preview[0] == '1');
    }

    // No map (yet): the picture is left alone. Brightness is not distance.
    // A tilted plane needs none.
    if (ImProcFunctions::lensBlurSceneNeedsDepth(params) && (!depth || !depth->valid())) {
        return false;
    }

    return depthLensBlur(src, dst, params, expcomp, fw, fh, originX, originY, scale, depth, provisional, superseded, field);
}
