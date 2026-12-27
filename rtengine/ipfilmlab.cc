/*
 *  This file is part of RawTherapee.
 *
 *  RawTherapee is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

#include "array2D.h"
#include "boxblur.h"
#include "filmhalation.h"
#include "float4.h"
#include "filmremap.h"
#include "memguard.h"
#include "filmlaboptics.h"
#include "filmspectrum.h"
#include "filmlikeclip.h"

#include <cstdio>
#include <cstdlib>
#include "gauss.h"
#include "graincharacter.h"
#include "color.h"
#include "curves.h"
#include "iccstore.h"
#include "imagefloat.h"
#include "improcfun.h"
#include "edittrace.h"
#include "labimage.h"
#include "localpreview.h"
#include "procparams.h"
#include "rt_math.h"

namespace rtengine
{

namespace
{

enum class StockClass {
    Custom,
    ColorNegative,
    Reversal,
    MotionNegative,
    Monochrome,
    Creative
};

struct FilmLabStock {
    const char* id;
    StockClass stockClass;
    float speed;
    float contrast;
    float toe;
    float shoulder;
    float saturation;
    float warmth;
    float tint;
    float redBias;
    float greenBias;
    float blueBias;
    float grain;
    float halation;
    float acutance;
};

// These are compact sensitometric descriptions, not baked creative grades.
// Stock, processing, output medium, and user grading remain independent below.
constexpr FilmLabStock STOCKS[] = {
    {"custom",           StockClass::Custom,         100.f, 1.00f, 0.00f, 0.00f, 1.00f,  0.00f,  0.00f,  0.00f,  0.00f,  0.00f, 0.00f, 0.00f, 0.00f},
    {"heritage_gold",    StockClass::ColorNegative,  200.f, 1.13f, 0.22f, 0.36f, 1.21f,  0.17f, -0.02f,  0.08f,  0.02f, -0.08f, 0.24f, 0.07f, 0.19f},
    {"porcelain_400",    StockClass::ColorNegative,  400.f, 0.92f, 0.29f, 0.67f, 0.97f,  0.11f,  0.08f,  0.05f,  0.00f, -0.05f, 0.22f, 0.04f, 0.10f},
    {"vivid_chrome",     StockClass::Reversal,         50.f, 1.32f, 0.07f, 0.10f, 1.46f, -0.01f, -0.05f,  0.00f,  0.02f, -0.01f, 0.10f, 0.01f, 0.31f},
    {"arctic",           StockClass::Reversal,        100.f, 1.19f, 0.09f, 0.15f, 1.22f, -0.16f, -0.02f, -0.08f,  0.01f,  0.10f, 0.14f, 0.01f, 0.24f},
    {"sovereign",        StockClass::ColorNegative,  160.f, 1.09f, 0.19f, 0.33f, 1.09f,  0.03f,  0.00f,  0.02f,  0.01f, -0.02f, 0.18f, 0.03f, 0.19f},
    {"golden_hour",      StockClass::ColorNegative,  200.f, 0.98f, 0.26f, 0.48f, 1.05f,  0.29f, -0.08f,  0.12f,  0.04f, -0.12f, 0.22f, 0.09f, 0.10f},
    {"twilight_160",     StockClass::MotionNegative, 160.f, 0.99f, 0.21f, 0.56f, 1.00f,  0.20f,  0.05f,  0.07f,  0.01f, -0.07f, 0.20f, 0.06f, 0.12f},
    {"nostalgia_200",    StockClass::ColorNegative,  200.f, 0.92f, 0.33f, 0.50f, 0.70f,  0.07f, -0.16f,  0.03f,  0.07f, -0.04f, 0.34f, 0.05f, 0.06f},
    {"desert_chrome",    StockClass::Reversal,         64.f, 1.22f, 0.11f, 0.14f, 1.34f,  0.20f, -0.04f,  0.10f,  0.05f, -0.11f, 0.12f, 0.02f, 0.26f},
    {"street_800",       StockClass::ColorNegative,  800.f, 1.19f, 0.31f, 0.42f, 0.76f, -0.01f,  0.04f, -0.01f,  0.01f,  0.01f, 0.60f, 0.05f, 0.28f},
    {"cinematic_500t",   StockClass::MotionNegative, 500.f, 0.92f, 0.26f, 0.64f, 0.79f, -0.16f, -0.10f, -0.08f,  0.02f,  0.11f, 0.30f, 0.30f, 0.08f},
    {"fade_bloom",       StockClass::Creative,        200.f, 0.79f, 0.49f, 0.63f, 0.52f,  0.03f,  0.22f,  0.03f, -0.03f,  0.00f, 0.39f, 0.24f, 0.03f},
    {"ember",            StockClass::Creative,        400.f, 1.19f, 0.21f, 0.35f, 1.21f,  0.28f,  0.13f,  0.12f,  0.00f, -0.11f, 0.30f, 0.14f, 0.17f},
    {"silver_gelatin",   StockClass::Monochrome,      400.f, 1.24f, 0.26f, 0.27f, 0.00f,  0.00f,  0.00f,  0.02f,  0.04f, -0.06f, 0.50f, 0.00f, 0.34f},
    {"analog_dream",     StockClass::Creative,        200.f, 0.84f, 0.48f, 0.72f, 0.66f,  0.13f,  0.02f,  0.06f, -0.01f, -0.05f, 0.43f, 0.42f, 0.02f},
    {"cinema_reveal_35", StockClass::MotionNegative, 250.f, 0.99f, 0.23f, 0.71f, 0.98f,  0.00f,  0.00f,  0.00f,  0.01f,  0.00f, 0.24f, 0.08f, 0.14f}
};

// The spatial frequency, in cycles/mm, each layer holds at 50% modulation:
// red-, green- and blue-sensitive. Light reaches the red-sensitive layer last,
// through everything above it, so it is the softest; faster emulsions have
// larger crystals and thicker layers and scatter more. These are figures for
// the class of stock at ISO 100, in the range manufacturers publish, scaled
// with speed - not measurements of any one film.
inline void layerResolution(const FilmLabStock& stock, float f50[3])
{
    float base[3];
    switch (stock.stockClass) {
        case StockClass::MotionNegative:
            base[0] = 50.f; base[1] = 68.f; base[2] = 75.f;
            break;
        case StockClass::Reversal:
            base[0] = 42.f; base[1] = 50.f; base[2] = 55.f;
            break;
        case StockClass::Monochrome:
            base[0] = base[1] = base[2] = 95.f;
            break;
        case StockClass::Creative:
            base[0] = 36.f; base[1] = 46.f; base[2] = 52.f;
            break;
        default:
            base[0] = 48.f; base[1] = 62.f; base[2] = 70.f;
            break;
    }
    const float speed = std::pow(LIM(stock.speed, 25.f, 3200.f) / 100.f, -0.25f);
    for (int k = 0; k < 3; ++k) {
        f50[k] = base[k] * speed;
    }
}

// One half (centre outwards) of a Gaussian made for the pixel grid: the
// taps whose frequency response IS exp(-2 pi^2 sigma^2 f^2) up to the grid's
// limit. Sampling the bell curve itself is far off below one pixel of sigma,
// which is where an emulsion's few microns land, and the library blur skips
// such widths altogether.
inline std::vector<float> bandLimitedGaussian(float sigma)
{
    const int radius = static_cast<int>(std::ceil(3.f * sigma)) + 3;
    std::vector<float> taps(radius + 1);
    constexpr int steps = 256;
    constexpr double pi = 3.14159265358979323846;
    double sum = 0.0;
    for (int n = 0; n <= radius; ++n) {
        double acc = 0.0;
        for (int i = 0; i < steps; ++i) {
            const double f = (i + 0.5) / steps * 0.5; // cycles per pixel
            acc += std::exp(-2.0 * pi * pi * sigma * sigma * f * f) * std::cos(2.0 * pi * f * n);
        }
        taps[n] = static_cast<float>(acc / steps);
        sum += n == 0 ? taps[n] : 2.0 * taps[n];
    }
    for (float& tap : taps) {
        tap = static_cast<float>(tap / sum);
    }
    return taps;
}

inline void convolveRows(float** src, float** dst, int width, int height, const std::vector<float>& taps, bool multiThread)
{
    const int radius = static_cast<int>(taps.size()) - 1;
#ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 16) if (multiThread)
#endif
    for (int row = 0; row < height; ++row) {
        const float* const in = src[row];
        float* const out = dst[row];
        for (int col = 0; col < width; ++col) {
            float value = taps[0] * in[col];
            if (col >= radius && col + radius < width) {
                for (int n = 1; n <= radius; ++n) {
                    value += taps[n] * (in[col - n] + in[col + n]);
                }
            } else {
                for (int n = 1; n <= radius; ++n) {
                    value += taps[n] * (in[std::max(col - n, 0)] + in[std::min(col + n, width - 1)]);
                }
            }
            out[col] = value;
        }
    }
}

inline float smoothStep(float edge0, float edge1, float value)
{
    const float t = LIM((value - edge0) / (edge1 - edge0), 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}

inline float luminance(float r, float g, float b)
{
    // ACES AP1 luminance coefficients.
    return 0.272229f * r + 0.674082f * g + 0.053689f * b;
}

inline const FilmLabStock& findStock(const Glib::ustring& id)
{
    for (const auto& stock : STOCKS) {
        if (id == stock.id) {
            return stock;
        }
    }

    return STOCKS[0];
}

inline Glib::ustring defaultProcess(StockClass stockClass)
{
    switch (stockClass) {
        case StockClass::Reversal:
            return "e6";
        case StockClass::MotionNegative:
            return "ecn2";
        case StockClass::Monochrome:
            return "bw";
        default:
            return "c41";
    }
}

inline float filmResponse(float value, float exposureBias, float contrast, float toe, float shoulder)
{
    value = std::max(value * std::exp2(exposureBias), 1e-7f);
    float stops = std::log2(value / 0.18f);

    if (stops < 0.f) {
        stops /= 1.f + toe * (-stops) * 0.18f;
    } else {
        stops /= 1.f + shoulder * stops * 0.20f;
    }

    return LIM(0.18f * std::exp2(stops * contrast), 0.f, 4.f);
}

inline float normalizedFilmResponse(
    float value,
    float exposureBias,
    float contrast,
    float toe,
    float shoulder,
    float blackResponse,
    float middleResponse)
{
    const float response = filmResponse(value, exposureBias, contrast, toe, shoulder);
    const float scale = 0.18f / std::max(middleResponse - blackResponse, 1e-6f);
    return LIM((response - blackResponse) * scale, 0.f, 4.f);
}

inline float filmCharacterScale(float strength)
{
    return 0.75f + 0.50f * LIM(strength, 0.f, 1.f);
}

// V2's highlight source, kept bit-for-bit because saved edits still render
// through it. Its threshold is in stops above middle grey; see the note on the
// V3 version below for why that could never fire.
inline float halationHighlightSourceV2(float luminanceValue, float peakValue, float thresholdStops)
{
    const float highlight = std::max(luminanceValue, peakValue * 0.62f);
    const float stops = std::log2(std::max(highlight, 1e-6f) / 0.18f);
    const float excess = std::max(stops - thresholdStops, 0.f);
    const float onset = smoothStep(thresholdStops, thresholdStops + 2.5f, stops);
    return onset * (1.f - std::exp2(-excess * 0.55f));
}

// Halation is light that made it through the emulsion, bounced off the film
// base and re-exposed the neighbouring grains, so what drives it is how far a
// highlight is past the point where the emulsion had anything left to record.
//
// This stage runs on a display-referred signal: rgbProc's filmlike_clip has
// already folded the scene into 0..1 (measured peak: exactly 1.0000), and the
// tone curve LUT is a second ceiling behind it, so the scene's real specular
// magnitude is gone before we are called. Keying the onset two stops ABOVE
// diffuse white - where this used to sit - left the source term at 0.026 for
// the brightest pixel the pipeline can deliver, which is why halation was
// invisible at every slider position and every stock. Key it to the top of the
// range we actually receive, and read intensity from how completely the pixel
// is blown instead of from a magnitude we no longer have.
inline float halationHighlightSource(float luminanceValue, float peakValue, float onset)
{
    const float highlight = std::max(luminanceValue, peakValue * 0.82f);
    const float blown = smoothStep(onset, 1.f, highlight);

    // Weight fully clipped pixels well above merely bright ones: those are the
    // ones that were many stops over in the scene, so a light source halates
    // and a white shirt barely does.
    return blown * blown * (0.35f + 0.65f * smoothStep(0.90f, 1.f, highlight));
}


// Three successive box blurs approximate a Gaussian of the same sigma. One box
// leaves square halos, and a halo around a point highlight is the single place
// that shows most plainly.
inline void halationBlur(
    array2D<float>& source,
    array2D<float>& destination,
    array2D<float>& scratch,
    int radius,
    int width,
    int height,
    bool multiThread)
{
    const int pass = std::max(1, static_cast<int>(radius * 0.577f + 0.5f));
    boxblur(static_cast<float**>(source), static_cast<float**>(destination), pass, width, height, multiThread);
    boxblur(static_cast<float**>(destination), static_cast<float**>(scratch), pass, width, height, multiThread);
    boxblur(static_cast<float**>(scratch), static_cast<float**>(destination), pass, width, height, multiThread);
}

inline void applySaturation(float& r, float& g, float& b, float saturation)
{
    const float y = luminance(r, g, b);
    r = y + (r - y) * saturation;
    g = y + (g - y) * saturation;
    b = y + (b - y) * saturation;
}

inline void applyVibrance(float& r, float& g, float& b, float vibrance)
{
    if (std::fabs(vibrance) < 0.001f) {
        return;
    }

    const float y = std::max(luminance(r, g, b), 0.f);
    const float range = std::max(r, std::max(g, b)) - std::min(r, std::min(g, b));
    const float chroma = LIM(range / (y + 0.12f), 0.f, 1.f);
    const float protection = 1.f - chroma * 0.72f;
    applySaturation(r, g, b, LIM(1.f + vibrance * protection * 0.55f, 0.35f, 1.65f));
}

inline void applyDyeCoupling(float& r, float& g, float& b, StockClass stockClass)
{
    float rr;
    float gg;
    float bb;

    switch (stockClass) {
        case StockClass::Reversal:
            rr = 1.035f * r - 0.020f * g - 0.015f * b;
            gg = -0.010f * r + 1.025f * g - 0.015f * b;
            bb = -0.010f * r - 0.018f * g + 1.028f * b;
            break;
        case StockClass::MotionNegative:
            rr = 0.970f * r + 0.026f * g + 0.004f * b;
            gg = 0.010f * r + 0.982f * g + 0.008f * b;
            bb = 0.006f * r + 0.026f * g + 0.968f * b;
            break;
        default:
            rr = 0.990f * r + 0.015f * g - 0.005f * b;
            gg = 0.008f * r + 0.986f * g + 0.006f * b;
            bb = -0.004f * r + 0.020f * g + 0.984f * b;
            break;
    }

    r = rr;
    g = gg;
    b = bb;
}





inline void hueVector(float hue, float& r, float& g, float& b)
{
    const float angle = hue * static_cast<float>(RT_PI) / 180.f;
    r = std::cos(angle);
    g = std::cos(angle - 2.f * static_cast<float>(RT_PI) / 3.f);
    b = std::cos(angle + 2.f * static_cast<float>(RT_PI) / 3.f);
}

inline void toCanonical(const LabImage* lab, int row, int col, const float inverse[3][3], float& r, float& g, float& b)
{
    float x;
    float y;
    float z;
    Color::Lab2XYZ(lab->L[row][col], lab->a[row][col], lab->b[row][col], x, y, z);
    Color::xyz2rgb(x, y, z, r, g, b, inverse);
    r = std::max(r / MAXVALF, 0.f);
    g = std::max(g / MAXVALF, 0.f);
    b = std::max(b / MAXVALF, 0.f);
}

constexpr int V3_DENSITY_LUT_SIZE = 8192;
constexpr int V3_OUTPUT_LUT_SIZE = 4096;
constexpr float V3_MAX_INPUT = 8.f;

// V4 samples the emulsion in log exposure. A linear grid spends nearly all
// of its entries above middle grey; scene-referred input reaches five stops
// past diffuse white, and film's toe lives eight stops under middle grey, so
// the axis that matters is stops. 8192 entries over 22 stops is 0.0027
// stops per entry.
constexpr float V4_STOPS_MIN = -14.f;
constexpr float V4_STOPS_MAX = 8.f;

// Diffuse white, in stops above middle grey.
constexpr float V3_WHITE_STOPS = 2.4739312f;

// The print is calibrated against one reference negative: a fixed density per
// stop, which is what the printer's own contrast is set for. A stock that is
// contrastier than this reference prints contrastier. Calibrating against each
// stock's *own* gamma cancelled the stock out exactly, which is why every
// stock used to measure the same contrast. 0.18 density/stop is C-41's ~0.60
// gamma per log10 exposure; the absolute value only decides where the emulsion
// sits inside [baseFog, maxDensity].
constexpr float V3_REFERENCE_GAMMA = 0.18f;

// Toe length the print's shadow expansion is tuned against. The expansion is
// there to undo the emulsion's toe, so it scales with how much toe there was.
constexpr float V3_REFERENCE_TOE = 0.26f;

// Stops below middle grey over which the print's shadow expansion ramps in.
constexpr float V3_PRINT_TOE_STOPS = 4.f;

// Where middle grey sits on Custom's straight line, in stops above base fog.
// Large enough that diffuse white and three stops of specular clear D-max,
// small enough that scene black reaches fog instead of floating above it.
constexpr float V3_CUSTOM_STRAIGHT_OFFSET = 9.5f;

// A negative's own gamma spans 0.84-1.22 across this table, but the medium it
// is printed onto compensates: Portra on RA-4 and Velvia projected land at
// similar system gammas, and what separates them is toe and shoulder shape and
// colour, not global contrast. Passing the stock's gamma through at full
// weight makes the soft stocks flatter than the source, which is the wash.
constexpr float V3_STOCK_CONTRAST_WEIGHT = 0.70f;


// V4, scene mode only: the input still carries real highlight magnitude, so
// the source term is the radiant energy past the onset - the light the
// emulsion could not absorb, which is what actually reaches the base and
// comes back. A streetlight five stops over exposes the halo many times
// harder than a white wall half a stop over; the "how blown is it" guesswork
// in halationHighlightSource exists only because the V2/V3 signal is clipped
// to 1.0 before the stage runs.
// Overall fraction of the excess radiance the V4 halo may deposit. Real
// anti-halation undercoats absorb the large majority of what reaches the
// base; the visible effect is a bright local fringe precisely BECAUSE the
// energy is small and concentrated at the contour.
constexpr float V4_HALATION_ENERGY = 1.25f;

inline float halationHighlightSourceV4(float luminanceValue, float peakValue, float onsetStops)
{
    const float highlight = std::max(luminanceValue, peakValue * 0.82f);
    const float onset = 0.18f * std::exp2(V3_WHITE_STOPS + onsetStops);
    const float excess = highlight / onset - 1.f;

    if (excess <= 0.f) {
        return 0.f;
    }

    // Three stops over the onset reads as nominal full strength; beyond that
    // the term keeps growing gently so the halo brightness still ranks light
    // sources, but a single blown streetlamp cannot swamp the blur pyramid.
    const float normalized = excess * (1.f / 7.f);
    return normalized / (1.f + 0.25f * normalized);
}

struct FilmLabV3Profile {
    std::array<float, 3> layerSpeed;
    std::array<float, 3> layerGamma;
    std::array<float, 3> layerToe;
    std::array<float, 3> layerShoulder;
    std::array<float, 9> spectral;
    std::array<float, 3> halationColor;
    float baseFog;
    float maxDensity;
    float coupling;
    float grainMidpoint;
    float grainWidth;
    float grainColor;
    float grainClumping;
    float halationInner;
    float halationOuter;
    float bloom;
    float acutance;
};

struct FilmLabV3Process {
    float speed;
    float gamma;
    float toe;
    float shoulder;
    float saturation;
    float grain;
    float fog;
};

struct FilmLabV3Output {
    float gamma;        // system gamma of negative plus print
    float toe;          // print's deep-shadow expansion
    float saturation;
    float warmth;
    std::array<float, 9> matrix;
    float softness;
};

struct FilmLabV3CurveBank {
    std::array<std::array<float, V3_DENSITY_LUT_SIZE + 1>, 3> density;
    std::array<std::array<float, V3_OUTPUT_LUT_SIZE + 1>, 3> output;
    std::array<float, 3> referenceDensity;
    float baseFog;
    float maxDensity;
    float outputIndexScale;
    bool stopsIndexed = false; // V4: density grid runs over log2 exposure

    float sampleDensity(int channel, float value) const
    {
        if (stopsIndexed) {
            const float stops = std::log2(std::max(value, 1e-7f) / 0.18f);
            const float coordinate = LIM(
                (stops - V4_STOPS_MIN) * (static_cast<float>(V3_DENSITY_LUT_SIZE) / (V4_STOPS_MAX - V4_STOPS_MIN)),
                0.f,
                static_cast<float>(V3_DENSITY_LUT_SIZE));
            const int index = std::min(static_cast<int>(coordinate), V3_DENSITY_LUT_SIZE - 1);
            return intp(coordinate - index, density[channel][index + 1], density[channel][index]);
        }

        const float coordinate = LIM(value, 0.f, V3_MAX_INPUT)
            * (static_cast<float>(V3_DENSITY_LUT_SIZE) / V3_MAX_INPUT);
        const int index = std::min(static_cast<int>(coordinate), V3_DENSITY_LUT_SIZE - 1);
        return intp(coordinate - index, density[channel][index + 1], density[channel][index]);
    }

    float sampleOutput(int channel, float value) const
    {
        const float coordinate = LIM((value - baseFog) * outputIndexScale, 0.f, static_cast<float>(V3_OUTPUT_LUT_SIZE));
        const int index = std::min(static_cast<int>(coordinate), V3_OUTPUT_LUT_SIZE - 1);
        return intp(coordinate - index, output[channel][index + 1], output[channel][index]);
    }

    // The same for the three layers at once. The spare lane reads the green
    // layer's density curve (the adjacency signal's); of the output curves
    // it reads none.
    Float4 sampleDensity(Float4 value) const
    {
        Float4 coordinate;
        if (stopsIndexed) {
            coordinate = (Float4::log2(max(Float4(1e-7f), value) * Float4(1.f / 0.18f)) - Float4(V4_STOPS_MIN))
                * Float4(static_cast<float>(V3_DENSITY_LUT_SIZE) / (V4_STOPS_MAX - V4_STOPS_MIN));
        } else {
            coordinate = value * Float4(static_cast<float>(V3_DENSITY_LUT_SIZE) / V3_MAX_INPUT);
        }
        int i[4];
        Float4 fraction;
        Float4::split(coordinate, V3_DENSITY_LUT_SIZE, i, fraction);
        return Float4::mix(Float4(density[0][i[0]], density[1][i[1]], density[2][i[2]], density[1][i[3]]),
                           Float4(density[0][i[0] + 1], density[1][i[1] + 1], density[2][i[2] + 1], density[1][i[3] + 1]),
                           fraction);
    }

    Float4 sampleOutput(Float4 value) const
    {
        int i[4];
        Float4 fraction;
        Float4::split((value - Float4(baseFog)) * Float4(outputIndexScale), V3_OUTPUT_LUT_SIZE, i, fraction);
        return Float4::mix(Float4(output[0][i[0]], output[1][i[1]], output[2][i[2]], 0.f),
                           Float4(output[0][i[0] + 1], output[1][i[1] + 1], output[2][i[2] + 1], 0.f), fraction);
    }
};

inline float softplus(float value, float softness)
{
    const float scaled = value / std::max(softness, 0.02f);
    if (scaled > 12.f) {
        return value;
    }
    if (scaled < -12.f) {
        return 0.f;
    }
    return softness * std::log1p(std::exp(scaled));
}

FilmLabV3Profile makeV3Profile(const FilmLabStock& stock)
{
    FilmLabV3Profile profile;
    profile.layerSpeed = {{stock.redBias, stock.greenBias, stock.blueBias}};
    profile.layerGamma = {{
        stock.contrast * 1.012f,
        stock.contrast,
        stock.contrast * 0.988f
    }};
    profile.layerToe = {{stock.toe * 1.05f, stock.toe, stock.toe * 0.94f}};
    profile.layerShoulder = {{stock.shoulder * 1.08f, stock.shoulder, stock.shoulder * 0.92f}};
    profile.spectral = {{
        0.955f, 0.038f, 0.007f,
        0.025f, 0.950f, 0.025f,
        0.006f, 0.055f, 0.939f
    }};
    profile.halationColor = {{0.80f, 0.17f, 0.03f}};
    profile.baseFog = 0.055f;
    profile.maxDensity = 2.55f;
    profile.coupling = 0.16f;
    profile.grainMidpoint = 0.48f;
    profile.grainWidth = 0.31f;
    profile.grainColor = 0.16f;
    profile.grainClumping = 0.28f;
    profile.halationInner = 0.54f;
    profile.halationOuter = 0.46f;
    profile.bloom = 0.025f;
    profile.acutance = stock.acutance;

    switch (stock.stockClass) {
        case StockClass::Reversal:
            profile.spectral = {{
                0.978f, 0.018f, 0.004f,
                0.012f, 0.976f, 0.012f,
                0.003f, 0.034f, 0.963f
            }};
            profile.baseFog = 0.025f;
            profile.maxDensity = 2.85f;
            profile.coupling = 0.08f;
            profile.grainColor = 0.10f;
            profile.grainClumping = 0.18f;
            profile.halationInner = 0.68f;
            profile.halationOuter = 0.32f;
            break;
        case StockClass::MotionNegative:
            profile.spectral = {{
                0.932f, 0.058f, 0.010f,
                0.034f, 0.934f, 0.032f,
                0.008f, 0.074f, 0.918f
            }};
            profile.halationColor = {{0.86f, 0.12f, 0.02f}};
            profile.baseFog = 0.065f;
            profile.maxDensity = 2.48f;
            profile.coupling = 0.22f;
            profile.grainColor = 0.13f;
            profile.grainClumping = 0.24f;
            profile.halationInner = 0.42f;
            profile.halationOuter = 0.58f;
            profile.bloom = 0.018f;
            break;
        case StockClass::Monochrome:
            profile.spectral = {{
                0.27f, 0.66f, 0.07f,
                0.27f, 0.66f, 0.07f,
                0.27f, 0.66f, 0.07f
            }};
            profile.halationColor = {{0.34f, 0.33f, 0.33f}};
            profile.baseFog = 0.075f;
            profile.maxDensity = 2.72f;
            profile.coupling = 0.f;
            profile.grainColor = 0.f;
            profile.grainClumping = 0.40f;
            break;
        case StockClass::Creative:
            profile.maxDensity = 2.35f;
            profile.coupling = 0.20f;
            profile.grainColor = 0.20f;
            profile.grainClumping = 0.36f;
            profile.bloom = 0.055f;
            break;
        case StockClass::Custom:
            profile.spectral = {{1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f}};
            profile.halationColor = {{0.78f, 0.18f, 0.04f}};
            profile.baseFog = 0.05f;
            profile.maxDensity = 2.55f;
            profile.coupling = 0.f;
            profile.grainColor = 0.12f;
            profile.grainClumping = 0.24f;
            profile.bloom = 0.f;
            break;
        case StockClass::ColorNegative:
            break;
    }

    const float speedGrain = LIM(std::sqrt(std::max(stock.speed, 25.f) / 200.f), 0.55f, 2.25f);
    profile.grainWidth = LIM(profile.grainWidth * (0.94f + 0.07f * speedGrain), 0.20f, 0.48f);
    profile.grainClumping = LIM(profile.grainClumping + stock.grain * 0.16f, 0.08f, 0.58f);
    return profile;
}

FilmLabV3Process makeV3Process(const Glib::ustring& process)
{
    FilmLabV3Process profile = {0.f, 1.f, 0.f, 0.f, 1.f, 1.f, 0.f};
    if (process == "e6") {
        profile.gamma = 1.10f;
        profile.toe = -0.05f;
        profile.shoulder = -0.08f;
        profile.saturation = 1.09f;
        profile.grain = 0.78f;
        profile.fog = -0.012f;
    } else if (process == "ecn2") {
        profile.gamma = 0.91f;
        profile.shoulder = 0.16f;
        profile.saturation = 0.93f;
        profile.grain = 0.90f;
        profile.fog = 0.006f;
    } else if (process == "bw") {
        profile.gamma = 1.05f;
        profile.toe = 0.08f;
        profile.saturation = 0.f;
        profile.grain = 1.14f;
        profile.fog = 0.012f;
    }
    return profile;
}

// A negative is not a picture until something prints it, and the system gamma
// of negative plus print is what decides whether the result reads as a
// photograph or a flat scan. The first V3 set these to 1.00-1.12, which made
// the print undo the negative almost exactly: the stage could only ever
// subtract contrast, never add it.
FilmLabV3Output makeV3Output(const Glib::ustring& output)
{
    FilmLabV3Output profile = {
        1.24f, 0.16f, 1.f, 0.f,
        {{1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f}},
        0.f
    };
    if (output == "ra4") {
        profile.gamma = 1.36f;
        profile.toe = 0.12f;
        profile.saturation = 1.035f;
        profile.warmth = 0.018f;
        profile.matrix = {{
            1.012f, -0.006f, -0.006f,
            -0.004f, 1.010f, -0.006f,
            -0.004f, 0.012f, 0.992f
        }};
        profile.softness = 0.08f;
    } else if (output == "labscan") {
        // Minilab inversion pipelines run contrastier and a touch richer
        // than a neutral Status-M read; the spectral side of the look lives
        // in the labscan receiver chain in makeV4PrintLUT.
        profile.gamma = 1.30f;
        profile.toe = 0.14f;
        profile.saturation = 1.05f;
        profile.matrix = {{
            1.006f, -0.004f, -0.002f,
            -0.003f, 1.008f, -0.005f,
            -0.002f, 0.006f, 0.996f
        }};
        profile.softness = 0.f;
    } else if (output == "projection") {
        profile.gamma = 1.46f;
        profile.toe = 0.10f;
        profile.saturation = 1.075f;
        profile.matrix = {{
            1.018f, -0.010f, -0.008f,
            -0.006f, 1.016f, -0.010f,
            -0.005f, -0.008f, 1.013f
        }};
        profile.softness = -0.05f;
    } else if (output == "cinema") {
        profile.gamma = 1.28f;
        profile.toe = 0.14f;
        profile.saturation = 0.965f;
        profile.warmth = 0.012f;
        profile.matrix = {{
            0.986f, 0.012f, 0.002f,
            0.008f, 0.984f, 0.008f,
            0.003f, 0.020f, 0.977f
        }};
        profile.softness = 0.12f;
    }
    return profile;
}

inline float v3DensityResponse(
    float value,
    float exposure,
    float gamma,
    float toe,
    float shoulder,
    float baseFog,
    float maxDensity,
    bool straight)
{
    const float exposed = std::max(value * std::exp2(exposure), 1e-8f);
    const float stops = std::log2(exposed / 0.18f);

    if (straight) {
        // Custom is not a film stock, so it gets no toe and no shoulder at
        // all: a pure straight line, which the print inverts exactly. Nothing
        // the user has not asked for happens.
        return LIM(baseFog + gamma * (stops + V3_CUSTOM_STRAIGHT_OFFSET), baseFog, maxDensity);
    }

    // A colour negative carries roughly six stops below middle grey before the
    // toe takes over. The first V3 put the toe at -2.75, which threw the
    // shadow range away and then had to invent it back, lifting blacks by two
    // stops. Placing it where real film puts it is most of the fix.
    const float toeStart = -6.20f + toe * 1.60f;
    const float shoulderStart = 3.60f - shoulder * 0.90f;
    const float toeSoftness = 0.55f + toe * 1.10f;
    const float shoulderSoftness = 0.55f + shoulder * 0.75f;
    const float density = baseFog + gamma * (
        softplus(stops - toeStart, toeSoftness)
        - softplus(stops - shoulderStart, shoulderSoftness));
    return LIM(density, baseFog, maxDensity);
}

// shape(0) = 0 and shape(1) = 1 for every k, so diffuse white lands on paper
// white by construction and the slope at middle grey is free to be the system
// gamma. k > 0 compresses highlights into a shoulder, k < 0 expands them.
inline float printShape(float t, float k)
{
    if (std::fabs(k) < 1e-6f) {
        return t;
    }
    return (1.f - std::exp(-k * t)) / (1.f - std::exp(-k));
}

inline float printShapeSlope(float t, float k)
{
    if (std::fabs(k) < 1e-6f) {
        return 1.f;
    }
    return k * std::exp(-k * t) / (1.f - std::exp(-k));
}

// How far past paper white the V4 print may reach, in output stops. The
// print shape above was built for input capped at diffuse white; fed real
// scene radiance its solved k can be small or negative, and the soft stocks
// then EXPAND super-white input without bound (twilight_160 measured 8x
// diffuse white at 2.5x linear). A real print cannot: just past the exposure
// that prints diffuse white the paper sits on Dmin and the sheet has nothing
// left to give. A third of a stop of sparkle is what survives in practice.
// Keep in step with PRINT_OVERSHOOT_STOPS in tools/filmsim_probe.py.
constexpr float V4_PRINT_OVERSHOOT_STOPS = 0.35f;

// k such that printShape'(0) == slope.
inline float solveShoulderK(float slope)
{
    if (std::fabs(slope - 1.f) < 1e-4f) {
        return 0.f;
    }
    float lo = slope > 1.f ? 0.f : -40.f;
    float hi = slope > 1.f ? 40.f : 0.f;
    for (int i = 0; i < 60; ++i) {
        const float mid = 0.5f * (lo + hi);
        const float value = std::fabs(mid) < 1e-9f ? 1.f : mid / (1.f - std::exp(-mid));
        if (value < slope) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return 0.5f * (lo + hi);
}

// Integral of smoothstep(0, V3_PRINT_TOE_STOPS, t), so the print's shadow
// expansion is defined by its *slope* and that slope stays bounded and smooth.
// Scaling the value instead put a spike in the derivative at the knee, which
// blocked up shadows on the contrastier stocks.
inline float printToeIntegral(float t)
{
    const float u = std::min(t / V3_PRINT_TOE_STOPS, 1.f);
    const float u3 = u * u * u;
    return V3_PRINT_TOE_STOPS * (u3 - 0.5f * u3 * u) + std::max(t - V3_PRINT_TOE_STOPS, 0.f);
}

inline float printGrade(float stops, float systemGamma, float shoulderK, float whiteStops, float toe, float overshoot)
{
    if (stops >= 0.f) {
        if (overshoot > 0.f && stops > whiteStops) {
            // Paper saturation: value- and slope-continuous at diffuse
            // white, approaching paper white + overshoot asymptotically.
            const float slope = V3_WHITE_STOPS * printShapeSlope(1.f, shoulderK) / whiteStops;
            const float excess = stops - whiteStops;
            return V3_WHITE_STOPS + overshoot * (1.f - std::exp(-slope * excess / overshoot));
        }

        return V3_WHITE_STOPS * printShape(stops / whiteStops, shoulderK);
    }

    // Below middle grey the print keeps the emulsion's slope, then ramps in a
    // deep-shadow expansion that reaches full strength four stops down. That
    // is the paper's toe: normal mid tones, and blacks that land on black
    // rather than on base fog.
    return -systemGamma * (-stops + toe * printToeIntegral(-stops));
}

FilmLabV3CurveBank makeV3Curves(
    const FilmLabV3Profile& stock,
    const FilmLabV3Process& process,
    const FilmLabV3Output& output,
    const procparams::FilmPresetsParams& fp,
    bool straight,
    bool stopsIndexed)
{
    FilmLabV3CurveBank curves;
    curves.stopsIndexed = stopsIndexed;
    const float pushPull = LIM(static_cast<float>(fp.pushPull), -2.f, 3.f);
    const float exposure = LIM(static_cast<float>(fp.exposure), -4.f, 4.f) - pushPull * 0.32f;
    const float userContrast = LIM(1.f + fp.contrast / 240.f, 0.58f, 1.48f);
    const float userToe = fp.fade / 250.f;
    const float userShoulder = fp.rolloff / 210.f;
    const float channelShift[3] = {
        fp.redShift / 500.f,
        fp.greenShift / 500.f,
        fp.blueShift / 500.f
    };
    curves.baseFog = LIM(stock.baseFog + process.fog + std::max(fp.fade, 0) / 2200.f, 0.005f, 0.22f);
    curves.maxDensity = LIM(stock.maxDensity + pushPull * 0.07f - std::max(fp.fade, 0) / 900.f, 1.65f, 3.15f);
    curves.outputIndexScale = V3_OUTPUT_LUT_SIZE / std::max(curves.maxDensity - curves.baseFog, 1e-5f);

    float layerToe[3];
    float layerGamma[3];

    for (int channel = 0; channel < 3; ++channel) {
        const float gamma = LIM(
            V3_REFERENCE_GAMMA
            * std::pow(std::max(stock.layerGamma[channel] * process.gamma, 0.05f), V3_STOCK_CONTRAST_WEIGHT)
            * userContrast * (1.f + pushPull * 0.065f),
            0.06f,
            0.45f);
        const float toe = LIM(stock.layerToe[channel] + process.toe - pushPull * 0.025f + userToe, 0.f, 1.15f);
        const float shoulder = LIM(stock.layerShoulder[channel] + process.shoulder + userShoulder, 0.f, 1.45f);
        const float baselineExposure = stock.layerSpeed[channel] + process.speed;
        const float effectiveExposure = baselineExposure + exposure + channelShift[channel];
        layerToe[channel] = toe;
        layerGamma[channel] = gamma;

        for (int i = 0; i <= V3_DENSITY_LUT_SIZE; ++i) {
            const float value = stopsIndexed
                ? 0.18f * std::exp2(V4_STOPS_MIN + (V4_STOPS_MAX - V4_STOPS_MIN) * i / V3_DENSITY_LUT_SIZE)
                : V3_MAX_INPUT * i / V3_DENSITY_LUT_SIZE;
            curves.density[channel][i] = v3DensityResponse(
                value,
                effectiveExposure,
                gamma,
                toe,
                shoulder,
                curves.baseFog,
                curves.maxDensity,
                straight);
        }

        // The colour head's filtration: a per-channel offset that holds middle
        // grey neutral. It is an offset and not a slope, so per-layer gamma
        // differences survive as crossover instead of cancelling out - which
        // is what used to leave every stock rendering the same picture.
        curves.referenceDensity[channel] = v3DensityResponse(
            0.18f,
            baselineExposure,
            gamma,
            toe,
            shoulder,
            curves.baseFog,
            curves.maxDensity,
            straight);
    }

    // Where diffuse white lands after the emulsion, read off the green layer at
    // its baseline exposure so the user's own exposure is not silently undone,
    // and shared across channels so a layer's shoulder shows as highlight
    // colour rather than being balanced away.
    const float whiteDensity = v3DensityResponse(
        1.f,
        stock.layerSpeed[1] + process.speed,
        layerGamma[1],
        layerToe[1],
        LIM(stock.layerShoulder[1] + process.shoulder + userShoulder, 0.f, 1.45f),
        curves.baseFog,
        curves.maxDensity,
        straight);
    const float whiteStops = std::max(
        (whiteDensity - curves.referenceDensity[1]) / V3_REFERENCE_GAMMA,
        0.35f);
    const float systemGamma = straight ? 1.f : output.gamma;
    const float shoulderK = solveShoulderK(systemGamma * whiteStops / V3_WHITE_STOPS);

    // Paper saturation past diffuse white only exists for V4: it is the
    // print-side counterpart of scene-referred input, and Custom stays a
    // straight line by contract.
    const float overshoot = (stopsIndexed && !straight) ? V4_PRINT_OVERSHOOT_STOPS : 0.f;
    const bool finalPrintShoulder = fp.modelVersion >= 5 && !straight;
    const float whiteSlope = V3_WHITE_STOPS * printShapeSlope(1.f, shoulderK) / whiteStops;

    for (int channel = 0; channel < 3; ++channel) {
        const float printToe = straight
            ? 0.f
            : output.toe * LIM(layerToe[channel] / V3_REFERENCE_TOE, 0.15f, 2.f);

        for (int i = 0; i <= V3_OUTPUT_LUT_SIZE; ++i) {
            const float density = curves.baseFog
                + (curves.maxDensity - curves.baseFog) * i / V3_OUTPUT_LUT_SIZE;
            const float stops = (density - curves.referenceDensity[channel]) / V3_REFERENCE_GAMMA;
            // V5 reserves display headroom after color grading/print exposure.
            // Do not flatten distinct densities into V4's narrow overshoot
            // band first. This extension matches value and slope at white.
            const float printStops = finalPrintShoulder && stops > whiteStops
                ? V3_WHITE_STOPS + whiteSlope * (stops - whiteStops)
                : printGrade(stops, systemGamma, shoulderK, whiteStops, printToe, overshoot);
            curves.output[channel][i] = LIM(
                0.18f * std::exp2(printStops),
                0.f,
                V3_MAX_INPUT);
        }
    }
    return curves;
}

inline void toCanonicalV3(const LabImage* lab, int row, int col, const float inverse[3][3], float& r, float& g, float& b)
{
    float x;
    float y;
    float z;
    Color::Lab2XYZ(lab->L[row][col], lab->a[row][col], lab->b[row][col], x, y, z);
    Color::xyz2rgb(x, y, z, r, g, b, inverse);
    r /= MAXVALF;
    g /= MAXVALF;
    b /= MAXVALF;
}

// Reconstructs the V4 film exposure for one pixel. The film input is the
// unclipped rgbProc tap carried to canonical AP1, times whatever gain the
// Lab-domain tools (shadows/highlights, L curve, wavelets, ...) applied on
// top of rgbProc's output - so those edits survive as local dodges and burns
// while the tone curve and the out-of-gamut clip, which both sit between the
// tap and the snapshot, are excluded by construction. The ratio is softened
// so pixels the tone curve crushed to zero cannot explode it, and capped
// because a gain past 32x is an edit artefact, not light.
struct FilmLabV4SceneFetch {
    const Imagefloat* tap;
    const LabImage* snapshot;
    const LabImage* lab;
    const float (*labInverse)[3]; // XYZ -> AP1, shared with the V3 path
    float tapMatrix[3][3];        // working RGB -> AP1, 1/MAXVALF folded in
    bool workingClipReference = false;
    bool clampOOG = true;

    void fetch(int row, int col, float& sceneR, float& sceneG, float& sceneB,
               float& labR, float& labG, float& labB, float* displayGain = nullptr,
               float* tapPeak = nullptr) const
    {
        const float tr = tap->r(row, col);
        const float tg = tap->g(row, col);
        const float tb = tap->b(row, col);
        const float rawR = tapMatrix[0][0] * tr + tapMatrix[0][1] * tg + tapMatrix[0][2] * tb;
        const float rawG = tapMatrix[1][0] * tr + tapMatrix[1][1] * tg + tapMatrix[1][2] * tb;
        const float rawB = tapMatrix[2][0] * tr + tapMatrix[2][1] * tg + tapMatrix[2][2] * tb;
        if (tapPeak) {
            // Before the Lab tools' gains: a dodge does not un-clip a sensor.
            *tapPeak = std::max(rawR, std::max(rawG, rawB));
        }

        toCanonicalV3(lab, row, col, labInverse, labR, labG, labB);

        float snapR;
        float snapG;
        float snapB;
        toCanonicalV3(snapshot, row, col, labInverse, snapR, snapG, snapB);

        constexpr float soften = 0.004f;
        const float gainR = LIM((labR + soften) / (snapR + soften), 0.f, 32.f);
        const float gainG = LIM((labG + soften) / (snapG + soften), 0.f, 32.f);
        const float gainB = LIM((labB + soften) / (snapB + soften), 0.f, 32.f);
        sceneR = std::max(rawR * gainR, 0.f);
        sceneG = std::max(rawG * gainG, 0.f);
        sceneB = std::max(rawB * gainB, 0.f);

        // The user's display-domain grading - tone curve, contrast, RGB
        // curves, HSV, colour toning - lives between the tap and the
        // snapshot, and the film exposure rightly ignores it (that is what
        // un-clips the highlights). But ignoring it entirely left every
        // tone control DEAD in V4: an S-curve no longer deepened shadows,
        // which read as the film "washing out dark areas". So the same
        // edits are measured here as per-channel gains against the clipped
        // tap and handed back to the caller to apply to the film's OUTPUT:
        // grading the print, exactly like the darkroom would.
        if (displayGain) {
            float baseR = LIM(rawR, 0.f, 1.f);
            float baseG = LIM(rawG, 0.f, 1.f);
            float baseB = LIM(rawB, 0.f, 1.f);
            if (workingClipReference) {
                // Clipping AP1 channels is not the clipping rgbProc performed.
                // Match its working-space reference before measuring the grade,
                // or even an identity edit invents a colored band at white.
                float cr = tr, cg = tg, cb = tb;
                if (clampOOG) {
                    cr = std::max(cr, 0.f);
                    cg = std::max(cg, 0.f);
                    cb = std::max(cb, 0.f);
                    if (OOG(cr) || OOG(cg) || OOG(cb)) {
                        filmlike_clip(&cr, &cg, &cb);
                    }
                } else {
                    setUnlessOOG(cr, cg, cb, CLIP(cr), CLIP(cg), CLIP(cb));
                }
                baseR = tapMatrix[0][0] * cr + tapMatrix[0][1] * cg + tapMatrix[0][2] * cb;
                baseG = tapMatrix[1][0] * cr + tapMatrix[1][1] * cg + tapMatrix[1][2] * cb;
                baseB = tapMatrix[2][0] * cr + tapMatrix[2][1] * cg + tapMatrix[2][2] * cb;
            }
            displayGain[0] = LIM((snapR + soften) / std::max(baseR + soften, soften), 0.05f, 8.f);
            displayGain[1] = LIM((snapG + soften) / std::max(baseG + soften, soften), 0.05f, 8.f);
            displayGain[2] = LIM((snapB + soften) / std::max(baseB + soften, soften), 0.05f, 8.f);
        }
    }

    // What fetch() returns, for a whole row.
    void fetchRow(int row, struct FilmLabSceneRow& out, bool wantGain, bool wantPeak) const;
};

// One row of film input: a plane per value, so four pixels convert at a time.
struct FilmLabSceneRow {
    enum Plane { R, G, B, LAB_R, LAB_G, LAB_B, GAIN_R, GAIN_G, GAIN_B, PEAK, PLANES };

    explicit FilmLabSceneRow(int width) : stride(width), data(static_cast<size_t>(width) * PLANES, 0.f) {}
    float* operator[](int plane) { return data.data() + static_cast<size_t>(plane) * stride; }

    const int stride;
    std::vector<float> data;
};

void toCanonicalRow(const LabImage* lab, int row, const float inverse[3][3], float* r, float* g, float* b)
{
    int col = 0;
#if defined(__SSE2__) || defined(RT_SIMDE)
    vfloat matrix[3][3];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            matrix[i][j] = F2V(inverse[i][j]);
        }
    }
    const vfloat white = F2V(MAXVALF);
    for (; col < lab->W - 3; col += 4) {
        vfloat x, y, z, rv, gv, bv;
        Color::Lab2XYZ(LVFU(lab->L[row][col]), LVFU(lab->a[row][col]), LVFU(lab->b[row][col]), x, y, z);
        Color::xyz2rgb(x, y, z, rv, gv, bv, matrix);
        STVFU(r[col], rv / white);
        STVFU(g[col], gv / white);
        STVFU(b[col], bv / white);
    }
#endif
    for (; col < lab->W; ++col) {
        toCanonicalV3(lab, row, col, inverse, r[col], g[col], b[col]);
    }
}

void FilmLabV4SceneFetch::fetchRow(int row, FilmLabSceneRow& out, bool wantGain, bool wantPeak) const
{
    using Row = FilmLabSceneRow;
    int col = 0;
#if defined(__SSE2__) || defined(RT_SIMDE)
    const float* const tapR = tap->r(row);
    const float* const tapG = tap->g(row);
    const float* const tapB = tap->b(row);
    vfloat inverse[3][3];
    vfloat canonical[3][3];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            inverse[i][j] = F2V(labInverse[i][j]);
            canonical[i][j] = F2V(tapMatrix[i][j]);
        }
    }
    const vfloat white = F2V(MAXVALF);
    const vfloat soften = F2V(0.004f);
    const vfloat zero = ZEROV;
    const vfloat maxGain = F2V(32.f);
    const auto clampf = [](vfloat x, vfloat low, vfloat high) { return vmaxf(vminf(x, high), low); };
    for (; col < lab->W - 3; col += 4) {
        const vfloat t[3] = {LVFU(tapR[col]), LVFU(tapG[col]), LVFU(tapB[col])};
        vfloat raw[3];
        Color::xyz2rgb(t[0], t[1], t[2], raw[0], raw[1], raw[2], canonical);
        if (wantPeak) {
            STVFU(out[Row::PEAK][col], vmaxf(raw[0], vmaxf(raw[1], raw[2])));
        }
        const vfloat L = LVFU(lab->L[row][col]);
        const vfloat a = LVFU(lab->a[row][col]);
        const vfloat b = LVFU(lab->b[row][col]);
        const vfloat snapL = LVFU(snapshot->L[row][col]);
        const vfloat snapA = LVFU(snapshot->a[row][col]);
        const vfloat snapB = LVFU(snapshot->b[row][col]);
        vfloat x, y, z, now[3], snap[3];
        Color::Lab2XYZ(L, a, b, x, y, z);
        Color::xyz2rgb(x, y, z, now[0], now[1], now[2], inverse);
        for (int c = 0; c < 3; ++c) {
            now[c] /= white;
            STVFU(out[Row::LAB_R + c][col], now[c]);
        }
        // Most pictures reach the film unedited in Lab: the gain is then 1.
        const bool edited = _mm_movemask_ps(_mm_and_ps(_mm_cmpeq_ps(L, snapL),
                                                       _mm_and_ps(_mm_cmpeq_ps(a, snapA), _mm_cmpeq_ps(b, snapB)))) != 15;
        if (edited) {
            Color::Lab2XYZ(snapL, snapA, snapB, x, y, z);
            Color::xyz2rgb(x, y, z, snap[0], snap[1], snap[2], inverse);
            for (int c = 0; c < 3; ++c) {
                snap[c] /= white;
                const vfloat gain = clampf((now[c] + soften) / (snap[c] + soften), zero, maxGain);
                STVFU(out[c][col], vmaxf(raw[c] * gain, zero));
            }
        } else {
            for (int c = 0; c < 3; ++c) {
                snap[c] = now[c];
                STVFU(out[c][col], vmaxf(raw[c], zero));
            }
        }
        if (wantGain) {
            vfloat base[3];
            if (workingClipReference) {
                vfloat clip[3] = {t[0], t[1], t[2]};
                if (clampOOG) {
                    for (int c = 0; c < 3; ++c) {
                        clip[c] = vmaxf(clip[c], zero);
                    }
                    const int over = _mm_movemask_ps(_mm_cmpgt_ps(vmaxf(clip[0], vmaxf(clip[1], clip[2])), white));
                    if (over) {
                        float cr[4], cg[4], cb[4];
                        STVFU(cr[0], clip[0]);
                        STVFU(cg[0], clip[1]);
                        STVFU(cb[0], clip[2]);
                        for (int k = 0; k < 4; ++k) {
                            if (over & (1 << k)) {
                                filmlike_clip(cr + k, cg + k, cb + k);
                            }
                        }
                        clip[0] = LVFU(cr[0]);
                        clip[1] = LVFU(cg[0]);
                        clip[2] = LVFU(cb[0]);
                    }
                } else {
                    setUnlessOOG(clip[0], clip[1], clip[2], clampf(clip[0], zero, white),
                                 clampf(clip[1], zero, white), clampf(clip[2], zero, white));
                }
                Color::xyz2rgb(clip[0], clip[1], clip[2], base[0], base[1], base[2], canonical);
            } else {
                for (int c = 0; c < 3; ++c) {
                    base[c] = clampf(raw[c], zero, F2V(1.f));
                }
            }
            for (int c = 0; c < 3; ++c) {
                STVFU(out[Row::GAIN_R + c][col], clampf((snap[c] + soften) / vmaxf(base[c] + soften, soften), F2V(0.05f), F2V(8.f)));
            }
        }
    }
#endif
    for (; col < lab->W; ++col) {
        float gain[3];
        fetch(row, col, out[Row::R][col], out[Row::G][col], out[Row::B][col],
              out[Row::LAB_R][col], out[Row::LAB_G][col], out[Row::LAB_B][col], wantGain ? gain : nullptr, &out[Row::PEAK][col]);
        if (wantGain) {
            for (int c = 0; c < 3; ++c) {
                out[Row::GAIN_R + c][col] = gain[c];
            }
        }
    }
}

// V4 layer-exposure crosstalk, derived rather than hand-tuned: class-plausible
// spectral sensitivity lobes integrated against a partition-of-unity
// reflectance basis under a 5500K illuminant, rows normalised so grey maps to
// equal layer exposures and the tone pipeline stays untouched. Generated by
// tools/v4_spectral_gen.py - edit the shapes there, rerun, and paste; the two
// must stay in step. The V3 matrices in makeV3Profile were nearly diagonal
// (0.93-0.98), which no real emulsion achieves; the crosstalk this restores
// is what the V4 couplers below then work against, exactly as in real film.
// How much of the full physical crosstalk each layer's record carries to
// the output. A real negative-print system recovers most of the
// exposure-stage overlap later: masking couplers and the paper's spectral
// response undo unwanted absorptions at print time. Until Track B's
// spectral print stage exists there is nothing downstream to do that work,
// so each matrix row is blended toward identity - "the crosstalk that
// survives the whole system". Raised from {0.42, 0.28, 0.42} once the
// spectral print chains landed; 0.68 measurably breaks (warm colours gain
// +3-4 dL and every output chain drifts - the pairwise couplers cannot
// counterbalance more without the full per-layer spectral H&D), so this
// is the ceiling for the current architecture. The green record keeps the least: the masking couplers'
// primary job in real film is protecting the magenta image, whose layer
// has the broadest sensitivity and would otherwise wash the magenta-green
// axis (measured here: -5 to -9 dC on the magenta patch, +3 dL on blue,
// both traced to green-row off-diagonals).
// Per-stock V4 character, expressed through the PHYSICAL dials the model
// now has instead of the legacy scalar table: interimage strength, mask
// quality, dye purity, and red/blue layer crossover. The green layer is
// never touched - the tone gates in tools/filmsim_probe.py model the green
// axis, and mid-grey neutrality re-calibrates per channel anyway, so
// crossover shows as shadow/highlight colour, exactly like real stock.
// Stocks stay intentionally fictional; these are class-plausible
// characters, not measurements of any branded product.
struct FilmLabV4Character {
    float couplingMul = 1.f;
    float maskEfficiencyMul = 1.f;
    float impurityMul = 1.f;
    float redGammaMul = 1.f;
    float blueGammaMul = 1.f;
    float redToeAdd = 0.f;
    float blueToeAdd = 0.f;
};

inline FilmLabV4Character makeV4Character(const Glib::ustring& preset)
{
    FilmLabV4Character c;

    if (preset == "heritage_gold") {          // blue-purple shadows under gold
        c.couplingMul = 0.90f; c.maskEfficiencyMul = 0.95f; c.impurityMul = 1.15f;
        c.redToeAdd = 0.024f; c.redGammaMul = 1.062f;
        c.blueToeAdd = -0.011f; c.blueGammaMul = 0.955f;
    } else if (preset == "porcelain_400") {   // portrait: gentle separations
        c.couplingMul = 0.85f; c.maskEfficiencyMul = 1.01f; c.impurityMul = 0.90f;
        c.redToeAdd = 0.011f; c.redGammaMul = 1.022f;
        c.blueToeAdd = 0.008f; c.blueGammaMul = 0.990f;
    } else if (preset == "vivid_chrome") {    // the loud slide
        c.couplingMul = 1.24f; c.impurityMul = 0.74f;
        c.redToeAdd = 0.026f; c.redGammaMul = 1.070f;
        c.blueToeAdd = -0.013f; c.blueGammaMul = 0.976f;
    } else if (preset == "arctic") {          // cool, clinical slide
        // Cool at both ends, on purpose: the one stock whose point is that it
        // never warms up anywhere.
        c.couplingMul = 0.95f;
        c.redToeAdd = 0.013f; c.redGammaMul = 0.976f;
        c.blueToeAdd = -0.018f; c.blueGammaMul = 1.034f;
    } else if (preset == "sovereign") {       // the reference stock
        // Nearly parallel layers, deliberately. Sovereign is what you choose
        // when you want the photograph and not a look.
        c.redToeAdd = 0.000f; c.redGammaMul = 1.000f;
        c.blueToeAdd = 0.000f; c.blueGammaMul = 1.000f;
    } else if (preset == "golden_hour") {     // warm keeper of low sun
        c.maskEfficiencyMul = 0.97f;
        c.redToeAdd = 0.022f; c.redGammaMul = 1.066f;
        c.blueToeAdd = -0.009f; c.blueGammaMul = 0.962f;
    } else if (preset == "twilight_160") {    // soft warm consumer stock
        c.couplingMul = 0.88f; c.maskEfficiencyMul = 0.96f; c.impurityMul = 1.12f;
        c.redToeAdd = 0.021f; c.redGammaMul = 1.054f;
        c.blueToeAdd = -0.006f; c.blueGammaMul = 0.972f;
    } else if (preset == "nostalgia_200") {   // aged consumer chemistry
        // Yellow-green low down, cooler up top: the blue layer starts late and
        // then climbs hardest, which is what aged chemistry does.
        c.couplingMul = 0.72f; c.maskEfficiencyMul = 0.80f; c.impurityMul = 1.45f;
        c.redToeAdd = -0.007f; c.redGammaMul = 0.980f;
        c.blueToeAdd = 0.012f; c.blueGammaMul = 1.060f;
    } else if (preset == "desert_chrome") {   // older warm chrome chemistry
        c.couplingMul = 0.88f; c.impurityMul = 1.30f;
        c.redToeAdd = 0.025f; c.redGammaMul = 1.068f;
        c.blueToeAdd = -0.014f; c.blueGammaMul = 0.944f;
    } else if (preset == "street_800") {      // fast, punchy, blue shadows
        c.couplingMul = 1.10f; c.impurityMul = 1.10f;
        c.redToeAdd = 0.009f; c.redGammaMul = 1.000f;
        c.blueToeAdd = -0.022f; c.blueGammaMul = 1.038f;
    } else if (preset == "cinematic_500t") {  // the night stock
        // Teal shadows under warm highlights is the entire signature, and it
        // is a crossover rather than a colour balance -- which is exactly why
        // the stock could never quite reach it before.
        c.couplingMul = 1.05f; c.impurityMul = 1.10f;
        c.redToeAdd = -0.004f; c.redGammaMul = 1.030f;
        c.blueToeAdd = -0.008f; c.blueGammaMul = 0.976f;
    } else if (preset == "fade_bloom") {      // deliberately faded
        // Magenta where the dyes have gone, the green record surviving best
        // at the top.
        c.couplingMul = 0.68f; c.impurityMul = 1.50f;
        c.redToeAdd = -0.018f; c.redGammaMul = 0.956f;
        c.blueToeAdd = -0.017f; c.blueGammaMul = 0.962f;
    } else if (preset == "ember") {           // warm creative, cross-processed
        c.couplingMul = 1.05f; c.impurityMul = 1.10f;
        c.redToeAdd = 0.027f; c.redGammaMul = 1.075f;
        c.blueToeAdd = -0.025f; c.blueGammaMul = 0.960f;
    } else if (preset == "analog_dream") {    // the dreamiest
        c.couplingMul = 0.70f; c.impurityMul = 1.45f;
        c.redToeAdd = 0.017f; c.redGammaMul = 1.045f;
        c.blueToeAdd = -0.013f; c.blueGammaMul = 0.974f;
    } else if (preset == "cinema_reveal_35") { // restrained modern print
        c.redToeAdd = 0.002f; c.redGammaMul = 1.018f;
        c.blueToeAdd = -0.001f; c.blueGammaMul = 0.990f;
    }

    return c;
}

/** What a stock does to a zone, as a grade rather than as chemistry.
 *
 *  Kept out of FilmLabStock deliberately: that table describes sensitometry,
 *  and a hue pushed into the shadows is a decision about how a picture should
 *  look. Hues are degrees; tints are in the same units as the user's slider
 *  divided by 520, so 0.19 is about where that slider reaches at 100.
 */
struct FilmLabZoneGrade {
    float shadowHue = 220.f;
    float shadowTint = 0.f;
    float midHue = 35.f;
    float midTint = 0.f;
    float highlightHue = 40.f;
    float highlightTint = 0.f;
};

inline FilmLabZoneGrade makeZoneGrade(const Glib::ustring& preset)
{
    FilmLabZoneGrade g;

    if (preset == "heritage_gold") {
        // What V1 always had: blue-purple shadows under a golden highlight.
        g.shadowHue = 222.f; g.shadowTint = 0.10f;
        g.highlightHue = 36.f; g.highlightTint = 0.12f;
    } else if (preset == "porcelain_400") {
        // Nothing in the shadows -- a portrait stock that tints them is a
        // portrait stock with a colour cast on a chin. Warmth in the mids,
        // where skin actually sits.
        g.midHue = 25.f; g.midTint = 0.06f;
        g.highlightHue = 45.f; g.highlightTint = 0.07f;
    } else if (preset == "vivid_chrome") {
        g.shadowHue = 240.f; g.shadowTint = 0.06f;
        g.highlightHue = 35.f; g.highlightTint = 0.05f;
    } else if (preset == "arctic") {
        // Cool at both ends, which is the one stock where that is the point.
        g.shadowHue = 210.f; g.shadowTint = 0.09f;
        g.highlightHue = 200.f; g.highlightTint = 0.08f;
    } else if (preset == "golden_hour") {
        g.shadowHue = 215.f; g.shadowTint = 0.08f;
        g.highlightHue = 32.f; g.highlightTint = 0.16f;
    } else if (preset == "twilight_160") {
        g.shadowHue = 35.f; g.shadowTint = 0.09f;
        g.highlightHue = 48.f; g.highlightTint = 0.12f;
    } else if (preset == "nostalgia_200") {
        g.shadowHue = 140.f; g.shadowTint = 0.09f;
        g.highlightHue = 50.f; g.highlightTint = 0.06f;
    } else if (preset == "desert_chrome") {
        g.shadowHue = 200.f; g.shadowTint = 0.08f;
        g.midHue = 45.f; g.midTint = 0.08f;
        g.highlightHue = 40.f; g.highlightTint = 0.14f;
    } else if (preset == "street_800") {
        g.shadowHue = 130.f; g.shadowTint = 0.09f;
        g.highlightHue = 45.f; g.highlightTint = 0.04f;
    } else if (preset == "cinematic_500t") {
        g.shadowHue = 190.f; g.shadowTint = 0.05f;
        g.highlightHue = 30.f; g.highlightTint = 0.12f;
    } else if (preset == "fade_bloom") {
        // Expired: magenta where the dyes have gone, yellowed at the top.
        g.shadowHue = 320.f; g.shadowTint = 0.14f;
        g.midHue = 300.f; g.midTint = 0.05f;
        g.highlightHue = 60.f; g.highlightTint = 0.10f;
    } else if (preset == "ember") {
        g.shadowHue = 280.f; g.shadowTint = 0.12f;
        g.highlightHue = 45.f; g.highlightTint = 0.20f;
    } else if (preset == "silver_gelatin") {
        // A toned print: cool in the shadows, barely warm in the highlights.
        g.shadowHue = 220.f; g.shadowTint = 0.06f;
        g.highlightHue = 40.f; g.highlightTint = 0.03f;
    } else if (preset == "analog_dream") {
        g.shadowHue = 205.f; g.shadowTint = 0.09f;
        g.midHue = 30.f; g.midTint = 0.08f;
        g.highlightHue = 40.f; g.highlightTint = 0.16f;
    } else if (preset == "cinema_reveal_35") {
        g.shadowHue = 220.f; g.shadowTint = 0.04f;
        g.highlightHue = 42.f; g.highlightTint = 0.05f;
    }

    // sovereign keeps every default: it is the stock you choose when you want
    // the photograph rather than a look, and a grade would be a look.
    return g;
}

constexpr float V4_SPECTRAL_STRENGTH[3] = {0.55f, 0.37f, 0.55f};

inline std::array<float, 9> makeV4SpectralMatrix(StockClass stockClass)
{
    std::array<float, 9> full;

    switch (stockClass) {
        case StockClass::Reversal:
            full = {{
                0.8538f, 0.1359f, 0.0102f,
                0.1889f, 0.6391f, 0.1720f,
                0.0036f, 0.1058f, 0.8906f
            }};
            break;
        case StockClass::MotionNegative:
            full = {{
                0.7252f, 0.2483f, 0.0264f,
                0.3071f, 0.5491f, 0.1438f,
                0.0126f, 0.2016f, 0.7858f
            }};
            break;
        default: // ColorNegative and Creative
            full = {{
                0.7852f, 0.1968f, 0.0180f,
                0.2514f, 0.5929f, 0.1557f,
                0.0087f, 0.1761f, 0.8153f
            }};
            break;
    }

    // Rows of both endpoints sum to one, so the blend keeps grey mapping to
    // equal layer exposures without renormalising.
    for (int i = 0; i < 9; ++i) {
        const float identity = (i % 4 == 0) ? 1.f : 0.f;
        full[i] = identity + (full[i] - identity) * V4_SPECTRAL_STRENGTH[i / 3];
    }

    return full;
}

// V6 spectral response. What each layer records is the integral of the
// light's spectrum against the layer's own sensitivity, which three numbers
// per pixel cannot give. filmspectrum.h supplies the smoothest spectrum for
// every chromaticity (broad for pale colours, narrow for saturated ones), and
// the curves below are the same class-plausible sensitivities the matrices
// above were derived from (tools/v4_spectral_gen.py): not any one product.
struct SpectralLobe {
    float weight;
    float peak;
    float sigma;
};

inline float lobe(float lambda, const SpectralLobe& shape)
{
    const float d = (lambda - shape.peak) / shape.sigma;
    return shape.weight * std::exp(-0.5f * d * d);
}

inline float logistic(float x)
{
    return 1.f / (1.f + std::exp(-x));
}

// Layer 0 red-, 1 green-, 2 blue-sensitive.
inline float layerSensitivity(StockClass stockClass, int layer, float lambda)
{
    struct Shapes {
        SpectralLobe blue;
        SpectralLobe green;
        SpectralLobe greenLeak;
        SpectralLobe red;
        SpectralLobe redShoulder;
        SpectralLobe redLeak;
    };
    static constexpr Shapes negative = {{1.f, 462.f, 34.f}, {1.f, 546.f, 40.f}, {0.035f, 468.f, 25.f},
                                        {1.f, 640.f, 46.f}, {0.22f, 602.f, 30.f}, {0.02f, 468.f, 25.f}};
    static constexpr Shapes reversal = {{1.f, 452.f, 28.f}, {1.f, 540.f, 33.f}, {0.02f, 466.f, 24.f},
                                        {1.f, 645.f, 36.f}, {0.10f, 600.f, 25.f}, {0.012f, 466.f, 24.f}};
    static constexpr Shapes motion = {{1.f, 464.f, 38.f}, {1.f, 552.f, 46.f}, {0.05f, 470.f, 26.f},
                                      {1.f, 632.f, 50.f}, {0.30f, 596.f, 34.f}, {0.025f, 470.f, 26.f}};
    const Shapes& shapes = stockClass == StockClass::Reversal ? reversal
        : stockClass == StockClass::MotionNegative ? motion : negative;
    // The yellow filter layer sits above the green- and red-sensitive layers.
    const float yellowFilter = logistic((lambda - 497.f) / 8.f);
    switch (layer) {
        case 0:
            return (lobe(lambda, shapes.red) + lobe(lambda, shapes.redShoulder)) * yellowFilter + lobe(lambda, shapes.redLeak);
        case 1:
            return lobe(lambda, shapes.green) * yellowFilter + lobe(lambda, shapes.greenLeak);
        default:
            return lobe(lambda, shapes.blue);
    }
}

// A panchromatic emulsion, and what a filter on the lens (or an emulsion
// that was never sensitised to red) leaves of it.
inline float panchromatic(float lambda)
{
    return logistic((lambda - 395.f) / 8.f) * logistic(-(lambda - 665.f) / 12.f);
}

inline float monochromeFilter(const Glib::ustring& filter, float lambda)
{
    if (filter == "yellow") {
        return logistic((lambda - 495.f) / 8.f);
    }
    if (filter == "orange") {
        return logistic((lambda - 550.f) / 8.f);
    }
    if (filter == "red") {
        return logistic((lambda - 600.f) / 8.f);
    }
    if (filter == "green") {
        const float d = (lambda - 535.f) / 32.f;
        return std::exp(-0.5f * d * d);
    }
    if (filter == "blue") {
        return logistic(-(lambda - 490.f) / 10.f);
    }
    if (filter == "ortho") {
        return logistic(-(lambda - 585.f) / 10.f);
    }
    return 1.f;
}

// Per chromaticity, how each layer's exposure departs from what the matrix
// gives: added (per unit of R + G + B) for colour stocks, multiplied for
// monochrome ones.
struct FilmSpectralResponse {
    bool active = false;
    bool additive = false;
    float ratio[filmspectrum::gridSize][filmspectrum::gridSize][3];

    static void nodeSpectrum(int i, int j, float spectrum[filmspectrum::wavelengths])
    {
        const float* const c = filmspectrum::coefficients[i][j];
        for (int w = 0; w < filmspectrum::wavelengths; ++w) {
            const float x = w / static_cast<float>(filmspectrum::wavelengths - 1);
            const float y = (c[0] * x + c[1]) * x + c[2];
            spectrum[w] = 0.5f + y / (2.f * std::sqrt(1.f + y * y));
        }
    }

    static void nodeColour(int i, int j, float rgb[3])
    {
        const float last = filmspectrum::gridSize - 1;
        rgb[0] = i / last;
        rgb[1] = j / last;
        rgb[2] = std::max(1.f - rgb[0] - rgb[1], 0.f);
        const float scale = 0.5f / std::max(rgb[0], std::max(rgb[1], std::max(rgb[2], 1e-6f)));
        for (int k = 0; k < 3; ++k) {
            rgb[k] *= scale;
        }
    }

    // Colour stocks. The film stage's matrix is the part of this that is
    // linear in the colour; the table holds only what the matrix cannot say:
    // the layer's response to the smooth spectrum, minus the response a
    // linear model fitted at neutral predicts for it. Pale colours are
    // therefore exactly where the matrix put them, and the departure grows
    // with saturation. (As a difference, not a quotient: the linear model
    // passes through zero for saturated colours.) `survives` is the share of
    // the layers' overlap that reaches the output (V4_SPECTRAL_STRENGTH),
    // applied here as it is to the matrix.
    void buildColour(StockClass stockClass, const float survives[3])
    {
        constexpr int size = filmspectrum::gridSize;
        constexpr int count = filmspectrum::wavelengths;
        float weight[3][count];
        for (int k = 0; k < 3; ++k) {
            float total = 0.f;
            for (int w = 0; w < count; ++w) {
                const float lambda = filmspectrum::firstWavelength + w * filmspectrum::wavelengthStep;
                weight[k][w] = layerSensitivity(stockClass, k, lambda) * filmspectrum::white[w];
                total += weight[k][w];
            }
            for (int w = 0; w < count; ++w) {
                weight[k][w] /= total;
            }
        }
        const auto response = [&weight](int i, int j, float out[3]) {
            float spectrum[count];
            nodeSpectrum(i, j, spectrum);
            for (int k = 0; k < 3; ++k) {
                float sum = 0.f;
                for (int w = 0; w < count; ++w) {
                    sum += weight[k][w] * spectrum[w];
                }
                out[k] = sum;
            }
        };
        // Two linear models of that response, both exact at neutral: the
        // tangent there (neutral and its six neighbours), and the best single
        // matrix over every colour. The tangent is what a matrix means for
        // pale colours, but it runs below zero for saturated ones; the
        // overall fit is what a matrix can do for those. The reference
        // passes from one to the other with saturation.
        const int n = filmspectrum::neutralNode;
        const auto fitLinear = [&response, n](bool everywhere, float linear[3][3]) {
            double xx[3][3] = {};
            double fx[3][3] = {};
            for (int i = 0; i < size; ++i) {
                for (int j = 0; i + j < size; ++j) {
                    const bool near = std::abs(i - n) <= 1 && std::abs(j - n) <= 1 && std::abs(i + j - 2 * n) <= 1;
                    if (!everywhere && !near) {
                        continue;
                    }
                    float rgb[3];
                    float f[3];
                    nodeColour(i, j, rgb);
                    response(i, j, f);
                    for (int a = 0; a < 3; ++a) {
                        for (int b = 0; b < 3; ++b) {
                            xx[a][b] += double(rgb[a]) * rgb[b];
                            fx[a][b] += double(f[a]) * rgb[b];
                        }
                    }
                }
            }
            const double det = xx[0][0] * (xx[1][1] * xx[2][2] - xx[1][2] * xx[2][1])
                - xx[0][1] * (xx[1][0] * xx[2][2] - xx[1][2] * xx[2][0])
                + xx[0][2] * (xx[1][0] * xx[2][1] - xx[1][1] * xx[2][0]);
            if (std::fabs(det) < 1e-12) {
                return false;
            }
            double inv[3][3];
            for (int a = 0; a < 3; ++a) {
                for (int b = 0; b < 3; ++b) {
                    const int a1 = (a + 1) % 3, a2 = (a + 2) % 3, b1 = (b + 1) % 3, b2 = (b + 2) % 3;
                    inv[b][a] = (xx[a1][b1] * xx[a2][b2] - xx[a1][b2] * xx[a2][b1]) / det;
                }
            }
            for (int a = 0; a < 3; ++a) {
                for (int b = 0; b < 3; ++b) {
                    linear[a][b] = static_cast<float>(fx[a][0] * inv[0][b] + fx[a][1] * inv[1][b] + fx[a][2] * inv[2][b]);
                }
            }
            // Exact at neutral, so greys cannot move.
            float grey[3];
            float f[3];
            nodeColour(n, n, grey);
            response(n, n, f);
            for (int a = 0; a < 3; ++a) {
                const float miss = f[a] - (linear[a][0] * grey[0] + linear[a][1] * grey[1] + linear[a][2] * grey[2]);
                for (int b = 0; b < 3; ++b) {
                    linear[a][b] += miss * grey[b] / (grey[0] * grey[0] + grey[1] * grey[1] + grey[2] * grey[2]);
                }
            }
            return true;
        };
        float tangent[3][3];
        float overall[3][3];
        if (!fitLinear(false, tangent) || !fitLinear(true, overall)) {
            return;
        }
        for (int i = 0; i < size; ++i) {
            for (int j = 0; j < size; ++j) {
                float rgb[3];
                float f[3];
                nodeColour(i, j, rgb);
                response(i, j, f);
                const float sum = rgb[0] + rgb[1] + rgb[2];
                const float away = std::hypot(rgb[0] / sum - 1.f / 3.f, rgb[1] / sum - 1.f / 3.f);
                const float far = LIM((away - 0.08f) / 0.20f, 0.f, 1.f);
                const float blend = far * far * (3.f - 2.f * far);
                for (int k = 0; k < 3; ++k) {
                    const float predicted = (1.f - blend) * (tangent[k][0] * rgb[0] + tangent[k][1] * rgb[1] + tangent[k][2] * rgb[2])
                        + blend * (overall[k][0] * rgb[0] + overall[k][1] * rgb[1] + overall[k][2] * rgb[2]);
                    ratio[i][j][k] = survives[k] * LIM((f[k] - predicted) / sum, -0.5f, 0.5f);
                }
            }
        }
        active = true;
        additive = true;
    }

    // Monochrome stocks: the filtered response over the unfiltered one, both
    // per unit of neutral light (the exposure is compensated for the filter).
    void buildMonochrome(const Glib::ustring& filter)
    {
        if (filter.empty() || filter == "none") {
            return;
        }
        constexpr int size = filmspectrum::gridSize;
        constexpr int count = filmspectrum::wavelengths;
        float open[count];
        float filtered[count];
        float openTotal = 0.f;
        float filteredTotal = 0.f;
        for (int w = 0; w < count; ++w) {
            const float lambda = filmspectrum::firstWavelength + w * filmspectrum::wavelengthStep;
            open[w] = panchromatic(lambda) * filmspectrum::white[w];
            filtered[w] = open[w] * monochromeFilter(filter, lambda);
            openTotal += open[w];
            filteredTotal += filtered[w];
        }
        if (filteredTotal <= 0.f || filteredTotal >= openTotal * 0.9999f) {
            return; // an unknown filter name passes everything
        }
        for (int i = 0; i < size; ++i) {
            for (int j = 0; j < size; ++j) {
                float spectrum[count];
                nodeSpectrum(i, j, spectrum);
                float seenOpen = 0.f;
                float seenFiltered = 0.f;
                for (int w = 0; w < count; ++w) {
                    seenOpen += open[w] * spectrum[w];
                    seenFiltered += filtered[w] * spectrum[w];
                }
                const float value = LIM((seenFiltered / filteredTotal) / std::max(seenOpen / openTotal, 1e-4f), 0.02f, 8.f);
                ratio[i][j][0] = ratio[i][j][1] = ratio[i][j][2] = value;
            }
        }
        active = true;
    }

    // Applies the departure for the colour (r, g, b), none below zero, to its
    // layer exposures.
    Float4 apply(float r, float g, float b, Float4 exposure) const
    {
        const float sum = r + g + b;
        if (!(sum > 1e-9f)) {
            return exposure;
        }
        constexpr int last = filmspectrum::gridSize - 1;
        const float u = r / sum * last;
        const float v = g / sum * last;
        const int i = std::min(static_cast<int>(u), last - 1);
        const int j = std::min(static_cast<int>(v), last - 1);
        const auto node = [this](int a, int c) { return Float4(ratio[a][c][0], ratio[a][c][1], ratio[a][c][2], 0.f); };
        const Float4 fu(u - i);
        const Float4 value = Float4::mix(Float4::mix(node(i, j), node(i + 1, j), fu),
                                         Float4::mix(node(i, j + 1), node(i + 1, j + 1), fu), Float4(v - j));
        if (additive) {
            // Bounded to about half a stop of the layer's own exposure: the
            // spectrum is an estimate, and a steep stock (reversal) would
            // turn a large correction to a barely exposed layer into a
            // change of hue.
            const Float4 bound = Float4(0.4f) * exposure;
            return exposure + Float4::clamp(value * Float4(sum), Float4() - bound, bound);
        }
        return exposure * value;
    }
};

// DIR couplers, V4: development in one layer releases inhibitors that
// suppress development in the others. The Langmuir isotherm saturates the
// inhibitor release as density builds, and only the DIFFERENCE between
// layers acts - so neutral grey is untouched by construction (the colour
// head calibration stays valid), while any colour difference deepens:
// the interimage effect that real film uses to buy back the saturation its
// own spectral crosstalk costs. This replaces V3's zone-weighted density
// mixing, which was a static grade keyed to mean density.
constexpr float V4_COUPLER_K = 0.35f;
constexpr float V4_COUPLER_GAIN = 0.80f;

// The stock table's coupling constants were tuned for V3's desaturating
// zone-mix, where reversal wanted LESS of it. Real interimage runs the
// other way: E-6's inhibition is the strongest in the business - it is why
// slides stay saturated despite their dyes' unwanted absorptions - so the
// class factor rebalances the table for the V4 restorative couplers
// without touching V3.
inline float v4CouplerClassGain(StockClass stockClass)
{
    switch (stockClass) {
        case StockClass::Reversal:
            return 2.8f;
        case StockClass::MotionNegative:
            return 1.1f;
        default:
            return 1.0f;
    }
}

inline float v4LangmuirInhibitor(float density, float baseFog, float inverseRange)
{
    const float normalized = LIM((density - baseFog) * inverseRange, 0.f, 1.f);
    return normalized / (normalized + V4_COUPLER_K);
}

// Pairwise inter-layer inhibition weights - per-layer DIR coupler loading, a
// real emulsion-design dial. By layer (red, green, blue rows), from each
// rival: {0, 1.6, 1}, {2.4, 0, 2.4}, {1, 1.6, 0}. The green row is heaviest:
// the green layer's broad sensitivity is what washes the magenta-green axis,
// and it needs strong inhibition from BOTH neighbours to hold magenta (two
// dense rivals push together). On a blue subject the two pushes largely
// cancel, which a mean-differential formulation cannot express - it either
// starves magenta or over-drives blue.
//
// A layer denser than its rivals is pushed further up, a thinner one further
// down, by no more than a fraction of the headroom left toward fog or Dmax:
// development cannot remove silver that never formed, and a hard clamp there
// parks saturated colours in a regime where the gain stops doing anything.
//
// Works on the three layers at once; the spare lane passes through.
struct FilmLabCouplers {
    FilmLabCouplers(float amount, float fog, float densest) :
        active(amount > 0.0001f),
        baseFog(fog),
        maxDensity(densest),
        inverseRange(1.f / std::max(densest - fog, 1e-5f)),
        halfGain(amount * V4_COUPLER_GAIN * std::max(densest - fog, 1e-5f) * 0.5f)
    {
    }

    Float4 apply(Float4 density) const
    {
        const Float4 zero;
        const Float4 one(1.f);
        const Float4 normalized = Float4::clamp((density - baseFog) * inverseRange, zero, one);
        const Float4 inhibitor = normalized / (normalized + Float4(V4_COUPLER_K));
        // The weights by column. Differences, not a matrix product: on a
        // neutral they are exactly nothing.
        const Float4 differential = Float4(0.f, 2.4f, 1.f, 0.f) * (inhibitor - inhibitor.spread<0>())
            + Float4(1.6f, 0.f, 1.6f, 0.f) * (inhibitor - inhibitor.spread<1>())
            + Float4(1.f, 2.4f, 0.f, 0.f) * (inhibitor - inhibitor.spread<2>());
        const Float4 delta = halfGain * differential;
        const Float4 up = Float4(0.55f) * max(maxDensity - density, zero);
        const Float4 down = Float4(0.55f) * max(density - baseFog, zero);
        return density + Float4::clamp(delta, zero - down, up);
    }

    const bool active;

private:
    const Float4 baseFog;
    const Float4 maxDensity;
    const Float4 inverseRange;
    const Float4 halfGain;
};

// ---------------------------------------------------------------------------
// V4 spectral print-through (LUT-B v1).
//
// The developed image is three dye clouds, and dyes are not clean: cyan
// absorbs some green and blue it should pass, magenta eats a large bite of
// blue, yellow nibbles green. What an output medium reads through those
// dyes therefore couples the three records - differently for a scanner's
// narrow bands, RA-4 paper's far-red cyan channel, or a projector's broad
// view. Colour negative film corrects most of its own impurities with
// colored masking couplers: the coupler starts colored exactly like its
// dye's unwanted absorption and is consumed as dye forms, so unwanted
// absorption stays CONSTANT across exposure (that constant is the orange
// base, and the colour head's filtration eats it). Reversal has no mask,
// which is a real part of why slides render colour the way they do.
//
// Runtime shape: everything is baked into a small 3D LUT of per-channel
// ratios against the neutral axis - out_i = printLUT_i(d_i) * S_i(d) /
// S_i(d_i, d_i, d_i) - so on neutral input the ratio is exactly 1 and the
// V3-calibrated tone pipeline is preserved bit-for-bit by construction;
// only colour interactions are added. Tone gates in tools/filmsim_probe.py
// therefore need no counterpart of this; the empirical gate is the
// ColorChecker probe (tools/v4_color_probe.py).
// ---------------------------------------------------------------------------

constexpr int V4_PRINT_BINS = 36;        // 380..730nm, 10nm
constexpr int V4_PRINT_LUT_SIZE = 21;
constexpr float V4_PRINT_DYE_SCALE = 0.85f;

inline float v4SpectralGauss(float lambda, float mu, float sigma)
{
    const float d = (lambda - mu) / sigma;
    return std::exp(-0.5f * d * d);
}

struct FilmLabV4PrintLUT {
    bool active = false;
    float baseFog = 0.f;
    float indexScale = 0.f;
    std::vector<float> ratio; // SIZE^3 * 3, innermost = channel

    Float4 sample(Float4 density) const
    {
        constexpr int N = V4_PRINT_LUT_SIZE;
        int i[4];
        Float4 fraction;
        Float4::split((density - Float4(baseFog)) * Float4(indexScale), N - 1, i, fraction);
        // Three entries and the start of the next node, or the padding.
        const float* const node = &ratio[((static_cast<size_t>(i[0]) * N + i[1]) * N + i[2]) * 3];
        const Float4 fk = fraction.spread<2>();
        const auto alongK = [&fk](const float* p) { return Float4::mix(Float4::load(p), Float4::load(p + 3), fk); };
        const auto alongJ = [&](const float* p) {
            return Float4::mix(alongK(p), alongK(p + N * 3), fraction.spread<1>());
        };
        return Float4::mix(alongJ(node), alongJ(node + N * N * 3), fraction.spread<0>());
    }
};

void makeV4PrintLUT(
    FilmLabV4PrintLUT& lut,
    const FilmLabV3CurveBank& curves,
    StockClass stockClass,
    const Glib::ustring& outputName,
    bool multiThread,
    float maskEfficiencyMul = 1.f,
    float impurityMul = 1.f)
{
    constexpr int N = V4_PRINT_LUT_SIZE;

    // Dye spectral densities, normalised to unit main peak. The unwanted
    // lobes are the whole point: they are what couples the records.
    // Channel order follows the records: 0 = red record -> cyan dye,
    // 1 = green -> magenta, 2 = blue -> yellow.
    struct Lobe { float weight, mu, sigma; };
    static const std::vector<Lobe> DYES[3] = {
        {{1.00f, 655.f, 45.f}, {0.20f, 545.f, 45.f}, {0.09f, 435.f, 35.f}},
        {{1.00f, 545.f, 42.f}, {0.32f, 435.f, 32.f}, {0.06f, 640.f, 50.f}},
        {{1.00f, 442.f, 38.f}, {0.06f, 545.f, 40.f}}
    };


    // Reversal's azomethine dyes are engineered much cleaner than a
    // negative's - they have to be, there is no mask and no print stage to
    // correct them. The impurity factor scales the unwanted lobes.
    float maskEfficiency;
    float dyeImpurity = 1.f;
    switch (stockClass) {
        case StockClass::Reversal:
            maskEfficiency = 0.f;
            dyeImpurity = 0.15f;
            break;
        case StockClass::MotionNegative:
            maskEfficiency = 0.95f;
            break;
        case StockClass::Creative:
            maskEfficiency = 0.75f;
            break;
        default:
            maskEfficiency = 0.95f;
            break;
    }

    maskEfficiency = LIM(maskEfficiency * maskEfficiencyMul, 0.f, 0.99f);
    dyeImpurity = LIM(dyeImpurity * impurityMul, 0.f, 2.f);

    // Output chain type. A scanner READS the negative through its own
    // bands; RA-4 and cinema print stock EXPOSE a second emulsion through
    // an enlarger lamp and are then viewed as reflection/projection; a
    // slide is VIEWED directly through the projector lamp by the eye.
    // The ratio-to-neutral factorisation needs each channel's signal to be
    // driven mostly by its own dye (per-channel separability). Narrow bands
    // give that; a full CIE-observer integration does not - X spans
    // 500-680nm, so every channel tracks overall brightness and the
    // per-axis normalisation degenerates into a brightness comparison that
    // crushed saturated colours 4x. So even the finished print is read
    // through densitometer-style bands, and projection is a broad-band
    // positive read.
    enum class PrintChain { Receiver, Paper };
    PrintChain chainType = PrintChain::Receiver;
    const bool positiveImage = stockClass == StockClass::Reversal;
    const bool projectionView = outputName == "projection";

    // Read bands: receiver bands for scanner chains, the print stock's
    // spectral sensitivities for paper chains, broad observer-ish bands for
    // direct viewing. They double as the masking couplers' "own band".
    float readMu[3] = {645.f, 545.f, 445.f};
    float readSigma[3] = {28.f, 28.f, 28.f};
    float colorGamma = 1.f;
    float paperGamma = 2.7f;
    float paperDmax = 2.4f;
    float lampTempK = 3200.f;
    float viewTempK = 5000.f;

    if (outputName == "ra4") {
        chainType = PrintChain::Paper;
        readMu[0] = 700.f; readMu[1] = 550.f; readMu[2] = 462.f;
        readSigma[0] = 16.f; readSigma[1] = 22.f; readSigma[2] = 22.f;
        paperGamma = 1.2f;
        paperDmax = 2.35f;
        colorGamma = 1.12f;
    } else if (outputName == "cinema") {
        // 2383-class print film: steeper, deeper, colder lamp at review.
        chainType = PrintChain::Paper;
        readMu[0] = 690.f; readMu[1] = 545.f; readMu[2] = 445.f;
        readSigma[0] = 18.f; readSigma[1] = 22.f; readSigma[2] = 22.f;
        paperGamma = 1.5f;
        paperDmax = 3.4f;
        colorGamma = 1.18f;
        viewTempK = 5400.f;
    } else if (outputName == "projection") {
        readMu[0] = 610.f; readMu[1] = 550.f; readMu[2] = 460.f;
        readSigma[0] = 45.f; readSigma[1] = 45.f; readSigma[2] = 40.f;
    } else if (outputName == "labscan") {
        // Minilab scanner: wider bands than Status M plus the colour
        // contrast its inversion pipeline is known for.
        readMu[0] = 640.f; readMu[1] = 550.f; readMu[2] = 460.f;
        readSigma[0] = 34.f; readSigma[1] = 34.f; readSigma[2] = 30.f;
        colorGamma = 1.18f;
    }

    // Paper (print stock) dyes: same chemistry family as the negative's but
    // purer - the print is the last chance to be clean.
    // Print-stock dyes are the cleanest in the chain - they are chosen for
    // exactly that - and their impurities land straight on the viewer with
    // nothing downstream to correct them, so small errors here read as
    // broad desaturation (first guess at 0.16/0.26 measured -15 dC across
    // the whole chart).
    // Narrow main lobes: real print dyes cut steeply outside their band -
    // a symmetric sigma-40 magenta reached 0.21 absorbance at a 615nm view
    // band and alone crushed every red's view ratio to 0.37.
    static const std::vector<Lobe> PAPER_DYES[3] = {
        {{1.00f, 660.f, 45.f}, {0.06f, 545.f, 42.f}, {0.02f, 435.f, 34.f}},
        {{1.00f, 545.f, 33.f}, {0.10f, 435.f, 30.f}, {0.02f, 640.f, 48.f}},
        {{1.00f, 445.f, 34.f}, {0.02f, 545.f, 38.f}}
    };

    // Densitometer-style bands the finished print is read through.
    constexpr float printViewMu[3] = {650.f, 535.f, 450.f};
    constexpr float printViewSigma[3] = {20.f, 22.f, 20.f};

    const auto planck = [](float lambda, float kelvin) {
        const float lm = lambda * 1e-9f;
        return 1.f / (lm * lm * lm * lm * lm * (std::exp(0.0143877688f / (lm * kelvin)) - 1.f));
    };

    // Tabulate spectra once.
    float dye[3][V4_PRINT_BINS];
    float coupler[3][V4_PRINT_BINS];
    float receiver[3][V4_PRINT_BINS];
    float paperDye[3][V4_PRINT_BINS];
    float lamp[V4_PRINT_BINS];
    float printView[3][V4_PRINT_BINS];
    for (int bin = 0; bin < V4_PRINT_BINS; ++bin) {
        const float lambda = 380.f + 10.f * bin;
        lamp[bin] = planck(lambda, lampTempK);
        for (int c = 0; c < 3; ++c) {
            printView[c][bin] = v4SpectralGauss(lambda, printViewMu[c], printViewSigma[c]) + 0.005f;
            float d = 0.f;
            bool main = true;
            for (const Lobe& lobe : DYES[c]) {
                d += lobe.weight * (main ? 1.f : dyeImpurity)
                    * v4SpectralGauss(lambda, lobe.mu, lobe.sigma);
                main = false;
            }
            dye[c][bin] = d;
            float pd = 0.f;
            for (const Lobe& lobe : PAPER_DYES[c]) {
                pd += lobe.weight * v4SpectralGauss(lambda, lobe.mu, lobe.sigma);
            }
            paperDye[c][bin] = pd;
            // The colored coupler is the dye's own absorption everywhere
            // OUTSIDE the band its record is read through - main-lobe tails
            // included, which the first cut missed (an unmasked magenta tail
            // at 445nm alone put +11 dC on the blue patch). Held before
            // development, consumed as dye forms.
            const float ownBand = v4SpectralGauss(lambda, readMu[c], readSigma[c] * 1.6f);
            coupler[c][bin] = maskEfficiency * d * (1.f - ownBand);
            // The 3% floor is band leakage plus flare: no real receiver
            // separates the records perfectly, and it is what keeps the
            // neutral-ratio contrast physically bounded. Paper sensitivities
            // are nearly leak-free - a tungsten enlarger lamp is so
            // red-heavy that even 3% of flat leak would swamp the blue
            // band's own signal and grey out every print (measured: -15 dC
            // across the chart).
            // Paper gets essentially none: under a tungsten enlarger even a
            // 0.2% flat leak collected 26% of a dense channel's exposure
            // (the band's own light is crushed by the negative's dye while
            // red floods through the leak) and greyed the whole print.
            const float leak = chainType == PrintChain::Paper ? 1e-4f : 0.03f;
            receiver[c][bin] = v4SpectralGauss(lambda, readMu[c], readSigma[c]) + leak;
        }
    }

    // Evaluate one node of the shared chain front half: negative
    // transmission for the given dye amounts.
    // A real colour negative spans ~2 density; the receiver chains were
    // calibrated at a gentler scale, so the paper chain gets the physical
    // one - its curve is built to accept it.
    const float chainDyeScale = chainType == PrintChain::Paper ? 2.0f : V4_PRINT_DYE_SCALE;

    const auto transmissionAt = [&](const float amount[3], float T[V4_PRINT_BINS]) {
        for (int bin = 0; bin < V4_PRINT_BINS; ++bin) {
            float spectralDensity = 0.f;
            for (int c = 0; c < 3; ++c) {
                spectralDensity += chainDyeScale
                    * (amount[c] * dye[c][bin] + (1.f - amount[c]) * coupler[c][bin]);
            }
            T[bin] = std::exp(-2.302585f * spectralDensity);
        }
    };

    // Paper chains need the enlarger filtration solved: per-channel paper
    // exposure at the NEUTRAL MID negative sets the logistic's pivot, which
    // is exactly what dialling the colour head's Y/M filters until a grey
    // card prints grey does.
    float paperPivot[3] = {0.f, 0.f, 0.f};

    if (chainType == PrintChain::Paper) {
        const float midAmount[3] = {0.5f, 0.5f, 0.5f};
        float T[V4_PRINT_BINS];
        transmissionAt(midAmount, T);
        for (int c = 0; c < 3; ++c) {
            float exposure = 0.f;
            for (int bin = 0; bin < V4_PRINT_BINS; ++bin) {
                exposure += T[bin] * lamp[bin] * receiver[c][bin];
            }
            paperPivot[c] = std::log10(std::max(exposure, 1e-12f));
        }
    }

    const float range = std::max(curves.maxDensity - curves.baseFog, 1e-5f);
    lut.baseFog = curves.baseFog;
    lut.indexScale = (N - 1) / range;
    lut.ratio.assign(static_cast<size_t>(N) * N * N * 3 + 1, 1.f); // sample() reads one past the last node

    std::vector<float> signal(static_cast<size_t>(N) * N * N * 3);

#ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 16) if (multiThread)
#endif
    for (int i = 0; i < N; ++i) {
        for (int j = 0; j < N; ++j) {
            for (int k = 0; k < N; ++k) {
                // The grid axes are output densities (bright = high), but
                // the POSITIVE image being viewed holds dye where light is
                // absent: a bright red area carries almost no cyan - it is
                // dense in magenta and yellow. Coupling dye to brightness
                // instead of darkness put every unwanted absorption on the
                // wrong colours (measured: blue patches gained chroma from
                // a magenta absorption that physically tempers them).
                // Dye convention is the class's chemistry: a slide holds dye
                // where light was ABSENT (positive image, so invert the
                // output-density axes), while a negative holds dye where the
                // record was DENSE - and the chain then re-inverts it, in
                // the scanner's software or in the paper itself. Feeding a
                // paper positive-convention dyes double-inverts and puts its
                // toe and shoulder on the wrong ends. Direct viewing only
                // makes sense for a positive, so that chain always views the
                // final positive image.
                const bool viewsPositive = positiveImage || projectionView;
                const float axis[3] = {
                    static_cast<float>(i) / (N - 1),
                    static_cast<float>(j) / (N - 1),
                    static_cast<float>(k) / (N - 1)
                };
                const float amount[3] = {
                    viewsPositive ? 1.f - axis[0] : axis[0],
                    viewsPositive ? 1.f - axis[1] : axis[1],
                    viewsPositive ? 1.f - axis[2] : axis[2]
                };
                float T[V4_PRINT_BINS];
                transmissionAt(amount, T);

                float s[3] = {0.f, 0.f, 0.f};

                if (chainType == PrintChain::Receiver) {
                    for (int bin = 0; bin < V4_PRINT_BINS; ++bin) {
                        s[0] += T[bin] * receiver[0][bin];
                        s[1] += T[bin] * receiver[1][bin];
                        s[2] += T[bin] * receiver[2][bin];
                    }
                    for (int c = 0; c < 3; ++c) {
                        if (!positiveImage) {
                            // The scanner reads the negative; its pipeline
                            // inverts each channel to deliver the positive.
                            s[c] = 1.f / std::max(s[c], 1e-6f);
                        }
                        if (colorGamma != 1.f) {
                            s[c] = std::pow(std::max(s[c], 1e-9f), colorGamma);
                        }
                    }
                } else {
                    // Expose the print stock through the enlarger, develop it
                    // on its logistic H&D, and view the dye stack it formed.
                    float paperDensity[3];
                    for (int c = 0; c < 3; ++c) {
                        float exposure = 0.f;
                        for (int bin = 0; bin < V4_PRINT_BINS; ++bin) {
                            exposure += T[bin] * lamp[bin] * receiver[c][bin];
                        }
                        const float logE = std::log10(std::max(exposure, 1e-12f)) - paperPivot[c];
                        // Negative-working paper darkens with exposure; a
                        // positive printed on positive-working stock needs
                        // the reversal-processed curve, which falls.
                        const float slope = positiveImage ? -paperGamma : paperGamma;
                        paperDensity[c] = paperDmax / (1.f + std::exp(-2.302585f * slope * logE));
                    }
                    for (int bin = 0; bin < V4_PRINT_BINS; ++bin) {
                        const float stack = paperDensity[0] * paperDye[0][bin]
                            + paperDensity[1] * paperDye[1][bin]
                            + paperDensity[2] * paperDye[2][bin];
                        const float reflect = std::exp(-2.302585f * stack);
                        s[0] += reflect * printView[0][bin];
                        s[1] += reflect * printView[1][bin];
                        s[2] += reflect * printView[2][bin];
                    }
                    for (int c = 0; c < 3; ++c) {
                        if (colorGamma != 1.f) {
                            s[c] = std::pow(std::max(s[c], 1e-9f), colorGamma);
                        }
                    }
                }

                const size_t base = ((static_cast<size_t>(i) * N + j) * N + k) * 3;
                for (int c = 0; c < 3; ++c) {
                    signal[base + c] = s[c];
                }
            }
        }
    }

    // Normalise against the neutral axis, per channel along its own axis, so
    // grey input always gets ratio 1 and only off-neutral behaviour remains.
    float diagonal[3][N];
    for (int m = 0; m < N; ++m) {
        const size_t base = ((static_cast<size_t>(m) * N + m) * N + m) * 3;
        for (int c = 0; c < 3; ++c) {
            diagonal[c][m] = std::max(signal[base + c], 1e-9f);
        }
    }

#ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 16) if (multiThread)
#endif
    for (int i = 0; i < N; ++i) {
        for (int j = 0; j < N; ++j) {
            for (int k = 0; k < N; ++k) {
                const size_t base = ((static_cast<size_t>(i) * N + j) * N + k) * 3;
                const int axis[3] = {i, j, k};
                for (int c = 0; c < 3; ++c) {
                    lut.ratio[base + c] = LIM(
                        signal[base + c] / diagonal[c][axis[c]],
                        0.25f,
                        4.f);
                }
            }
        }
    }

    lut.active = true;
}

// Density gain applied to inhibitor-diffusion differences at edges, and the
// physical reach of that diffusion in the emulsion. Both V4-only.
constexpr float V4_ADJACENCY_GAIN = 2.9f;
constexpr float V4_ADJACENCY_MM = 0.014f;

// Inhibitor-difference soft knee: a moderate edge passes nearly linearly, a
// black-to-white edge compresses instead of ringing. In density terms the
// extreme-edge fringe caps near 0.1 - the heavy end of what push-processed
// stock shows, and the outputSoftness slider scales it down from there.
constexpr float V4_ADJACENCY_KNEE = 0.09f;

// For four pixels' luminances.
inline Float4 v4AdjacencySignal(const FilmLabV3CurveBank& curves, Float4 luma)
{
    float value[4];
    luma.store(value);
    Float4 density;
    if (curves.stopsIndexed) {
        const Float4 coordinate = (Float4::log2(max(Float4(1e-7f), luma) * Float4(1.f / 0.18f)) - Float4(V4_STOPS_MIN))
            * Float4(static_cast<float>(V3_DENSITY_LUT_SIZE) / (V4_STOPS_MAX - V4_STOPS_MIN));
        const auto& green = curves.density[1];
        int i[4];
        Float4 fraction;
        Float4::split(coordinate, V3_DENSITY_LUT_SIZE, i, fraction);
        density = Float4::mix(Float4(green[i[0]], green[i[1]], green[i[2]], green[i[3]]),
                              Float4(green[i[0] + 1], green[i[1] + 1], green[i[2] + 1], green[i[3] + 1]), fraction);
    } else {
        density = Float4(curves.sampleDensity(1, value[0]), curves.sampleDensity(1, value[1]),
                         curves.sampleDensity(1, value[2]), curves.sampleDensity(1, value[3]));
    }
    const Float4 normalized = Float4::clamp((density - Float4(curves.baseFog))
        * Float4(1.f / std::max(curves.maxDensity - curves.baseFog, 1e-5f)), Float4(), Float4(1.f));
    return normalized / (normalized + Float4(V4_COUPLER_K));
}

inline void applyV3DensityCoupling(float density[3], StockClass stockClass, float amount, float baseFog, float maxDensity)
{
    if (stockClass == StockClass::Monochrome || amount <= 0.0001f) {
        return;
    }
    const float range = std::max(maxDensity - baseFog, 1e-5f);
    const float mean = (density[0] + density[1] + density[2]) / 3.f;
    const float normalized = LIM((mean - baseFog) / range, 0.f, 1.f);
    const float toeWeight = 1.f - smoothStep(0.18f, 0.46f, normalized);
    const float shoulderWeight = smoothStep(0.56f, 0.86f, normalized);
    const float midWeight = std::max(1.f - toeWeight - shoulderWeight, 0.f);
    const float weightSum = std::max(toeWeight + midWeight + shoulderWeight, 1e-5f);
    const float toe = toeWeight / weightSum;
    const float mid = midWeight / weightSum;
    const float shoulder = shoulderWeight / weightSum;

    float redFromGreen = 0.16f * toe + 0.09f * mid + 0.04f * shoulder;
    float blueFromGreen = 0.05f * toe + 0.11f * mid + 0.17f * shoulder;
    float greenBalance = 0.08f * toe + 0.06f * mid + 0.10f * shoulder;
    if (stockClass == StockClass::MotionNegative) {
        redFromGreen *= 1.22f;
        blueFromGreen *= 1.18f;
    } else if (stockClass == StockClass::Reversal) {
        redFromGreen *= 0.58f;
        blueFromGreen *= 0.52f;
        greenBalance *= 0.65f;
    }

    const float original[3] = {density[0], density[1], density[2]};
    density[0] += (original[1] - original[0]) * redFromGreen * amount;
    density[1] += ((original[0] + original[2]) * 0.5f - original[1]) * greenBalance * amount;
    density[2] += (original[1] - original[2]) * blueFromGreen * amount;
    density[0] = LIM(density[0], baseFog, maxDensity);
    density[1] = LIM(density[1], baseFog, maxDensity);
    density[2] = LIM(density[2], baseFog, maxDensity);
}


inline float v3SkinConfidence(float r, float g, float b)
{
    const float y = std::max(luminance(r, g, b), 1e-5f);
    const float redGreen = (r - g) / y;
    const float greenBlue = (g - b) / y;
    const float chroma = (std::max(r, std::max(g, b)) - std::min(r, std::min(g, b))) / y;
    const float warm = smoothStep(0.015f, 0.20f, redGreen)
        * smoothStep(-0.015f, 0.16f, greenBlue)
        * (1.f - smoothStep(0.62f, 1.10f, chroma));
    const float tonal = smoothStep(0.025f, 0.10f, y) * (1.f - smoothStep(1.05f, 2.2f, y));
    return warm * tonal;
}

inline void applyV3SkinProtection(float sourceR, float sourceG, float sourceB, float& r, float& g, float& b, float amount)
{
    if (amount <= 0.0001f || sourceR <= sourceG * 0.98f || sourceG <= sourceB * 0.91f) {
        return;
    }
    const float confidence = v3SkinConfidence(sourceR, sourceG, sourceB);
    const float blend = LIM(amount * confidence * 0.52f, 0.f, 0.52f);
    if (blend <= 0.0001f) {
        return;
    }
    const float sourceY = std::max(luminance(sourceR, sourceG, sourceB), 1e-5f);
    const float outputY = std::max(luminance(r, g, b), 1e-5f);
    const float sourceChroma[3] = {
        sourceR / sourceY - 1.f,
        sourceG / sourceY - 1.f,
        sourceB / sourceY - 1.f
    };
    float outputChroma[3] = {
        r / outputY - 1.f,
        g / outputY - 1.f,
        b / outputY - 1.f
    };
    for (int channel = 0; channel < 3; ++channel) {
        outputChroma[channel] = intp(blend, sourceChroma[channel], outputChroma[channel]);
    }
    r = std::max(outputY * (1.f + outputChroma[0]), 0.f);
    g = std::max(outputY * (1.f + outputChroma[1]), 0.f);
    b = std::max(outputY * (1.f + outputChroma[2]), 0.f);
}

inline void applyV3ColorBalance(float& r, float& g, float& b, const float multipliers[3])
{
    const float originalY = std::max(luminance(r, g, b), 1e-6f);
    r *= multipliers[0];
    g *= multipliers[1];
    b *= multipliers[2];
    const float adjustedY = std::max(luminance(r, g, b), 1e-6f);
    const float scale = originalY / adjustedY;
    r *= scale;
    g *= scale;
    b *= scale;
}

inline void applyV3ZoneTint(
    float& r,
    float& g,
    float& b,
    const float shadowVector[3],
    const float midVector[3],
    const float highlightVector[3],
    float shadowStrength,
    float midStrength,
    float highlightStrength)
{
    const float y = std::max(luminance(r, g, b), 0.f);
    const float shadow = 1.f - smoothStep(0.10f, 0.48f, y);
    const float highlight = smoothStep(0.40f, 0.96f, y);
    // The middle was always computed here and then dropped, which left a hole
    // between the two ramps -- a midtone got almost nothing from either. It is
    // also the only zone in which "warm mid over cool shadow" can be said.
    const float middle = std::max(1.f - shadow - highlight, 0.f);
    const float sum = std::max(shadow + middle + highlight, 1e-5f);
    const float shadowWeight = shadow / sum;
    const float midWeight = middle / sum;
    const float highlightWeight = highlight / sum;

    const float shadowAmount = shadowStrength * shadowWeight;
    const float midAmount = midStrength * midWeight;
    const float highlightAmount = highlightStrength * highlightWeight;
    const float originalY = std::max(luminance(r, g, b), 1e-6f);
    constexpr float LOG2_TO_LINEAR = 0.69314718f;
    r *= std::max(1.f + LOG2_TO_LINEAR * (shadowVector[0] * shadowAmount + midVector[0] * midAmount + highlightVector[0] * highlightAmount), 0.25f);
    g *= std::max(1.f + LOG2_TO_LINEAR * (shadowVector[1] * shadowAmount + midVector[1] * midAmount + highlightVector[1] * highlightAmount), 0.25f);
    b *= std::max(1.f + LOG2_TO_LINEAR * (shadowVector[2] * shadowAmount + midVector[2] * midAmount + highlightVector[2] * highlightAmount), 0.25f);
    const float adjustedY = std::max(luminance(r, g, b), 1e-6f);
    const float scale = originalY / adjustedY;
    r *= scale;
    g *= scale;
    b *= scale;
}

inline float sampleV3Plane(const array2D<float>& plane, int width, int height, float x, float y)
{
    x = LIM(x, 0.f, static_cast<float>(width - 1));
    y = LIM(y, 0.f, static_cast<float>(height - 1));
    const int x0 = static_cast<int>(x);
    const int y0 = static_cast<int>(y);
    const int x1 = std::min(x0 + 1, width - 1);
    const int y1 = std::min(y0 + 1, height - 1);
    const float fx = x - x0;
    const float fy = y - y0;
    const float top = intp(fx, plane[y0][x1], plane[y0][x0]);
    const float bottom = intp(fx, plane[y1][x1], plane[y1][x0]);
    return intp(fy, bottom, top);
}

struct FilmLabRenderTables {
    procparams::FilmPresetsParams key;
    FilmLabV3CurveBank curves;
    FilmLabV4PrintLUT print;
};

std::shared_ptr<const FilmLabRenderTables> filmLabTables(
    const procparams::FilmPresetsParams& fp, const FilmLabV3Profile& stock,
    const FilmLabV3Process& process, const FilmLabV3Output& output,
    const FilmLabStock& record, const FilmLabV4Character& character, bool multiThread)
{
    // Only parameters consumed by the density/print tables belong in this key.
    // Optical and output-mix drags can reuse the expensive spectral integral.
    procparams::FilmPresetsParams key;
    key.modelVersion = fp.modelVersion;
    key.preset = fp.preset;
    key.process = fp.process;
    key.output = fp.output;
    key.exposure = fp.exposure;
    key.pushPull = fp.pushPull;
    key.contrast = fp.contrast;
    key.fade = fp.fade;
    key.rolloff = fp.rolloff;
    key.redShift = fp.redShift;
    key.greenShift = fp.greenShift;
    key.blueShift = fp.blueShift;
    static std::mutex mutex;
    static std::deque<std::shared_ptr<const FilmLabRenderTables>> cache;
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& entry : cache) {
            if (entry->key == key) {
                return entry;
            }
        }
    }
    auto entry = std::make_shared<FilmLabRenderTables>();
    entry->key = key;
    const bool straight = record.stockClass == StockClass::Custom;
    entry->curves = makeV3Curves(stock, process, output, fp, straight, fp.modelVersion >= 4);
    if (fp.modelVersion >= 4 && !straight && record.stockClass != StockClass::Monochrome) {
        makeV4PrintLUT(entry->print, entry->curves, record.stockClass, fp.output, multiThread,
                       character.maskEfficiencyMul, character.impurityMul);
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& existing : cache) {
            if (existing->key == key) {
                return existing;
            }
        }
        cache.push_front(entry);
        if (cache.size() > 4) {
            cache.pop_back();
        }
    }
    return entry;
}

// Which traced construction a V5 stock was exposed on. Same rule as the V5
// remjetFactor: construction at exposure, not the chemistry chosen after, so
// the two CineStill-style presets are motion film with the rem-jet off.
// Which stocks are exposed without an anti-halation backing. Motion-picture
// negative normally carries rem-jet, which absorbs nearly everything that
// reaches the back of the base; the stocks named here are the ones whose whole
// point is that it has been washed off before the film was shot.
bool stockBackingRemoved(const Glib::ustring& preset, bool v6)
{
    // (The first V6 builds also exposed cinematic_500t without its backing.
    // Auto Edit picks that stock for night scenes, and the result was a red
    // veil over every lit building: a look to choose, not a default. The
    // Neon Tungsten Night look asks for it explicitly.)
    (void)v6;
    return preset == "cinema_reveal_35" || preset == "ember";
}

filmhalation::Construction materialHaloConstruction(const FilmLabStock& stock, const procparams::FilmPresetsParams& fp)
{
    const std::string format = fp.format.raw();
    const bool v6 = fp.modelVersion >= 6;
    bool removed = stockBackingRemoved(fp.preset, v6);
    if (v6 && fp.backing == "removed") {
        removed = true;
    } else if (v6 && fp.backing == "intact") {
        removed = false;
    }
    if (v6) {
        // The backing is a property of colour film only: slide and
        // black-and-white stocks keep their own anti-halation construction.
        switch (stock.stockClass) {
            case StockClass::Reversal:
                return filmhalation::constructionFor(filmhalation::StockKind::Reversal, format, false);
            case StockClass::Monochrome:
                return filmhalation::constructionFor(filmhalation::StockKind::Monochrome, format, false);
            case StockClass::MotionNegative:
                return filmhalation::constructionFor(filmhalation::StockKind::MotionPicture, format, removed);
            default:
                return removed
                    ? filmhalation::constructionFor(filmhalation::StockKind::MotionPicture, format, true)
                    : filmhalation::constructionFor(filmhalation::StockKind::ColourNegative, format, false);
        }
    }
    if (removed) {
        return filmhalation::constructionFor(filmhalation::StockKind::MotionPicture, format, true);
    }
    switch (stock.stockClass) {
        case StockClass::Reversal:
            return filmhalation::constructionFor(filmhalation::StockKind::Reversal, format, false);
        case StockClass::Monochrome:
            return filmhalation::constructionFor(filmhalation::StockKind::Monochrome, format, false);
        case StockClass::MotionNegative:
            return filmhalation::constructionFor(filmhalation::StockKind::MotionPicture, format, false);
        default:
            return filmhalation::constructionFor(filmhalation::StockKind::ColourNegative, format, false);
    }
}

// The optical planes (bloom, recovered lights, traced halation) depend only
// on the downsampled source and the settings, not on anything after Film Lab
// -- grain and light-effects ticks, the EFFECTS replay, settled refreshes of
// an unchanged frame recomputed them for ~200 ms a pass.
struct HaloCacheEntry {
    std::uint64_t sourceHash = 0;
    int width = 0;
    int height = 0;
    int reduction = 0;
    int originX = 0;
    int originY = 0;
    int fullWidth = 0;
    int fullHeight = 0;
    float opticalScale = 0.f;
    float clipLuminance = 0.f;
    float tapWhite = 0.f;
    procparams::FilmPresetsParams fp;
    array2D<float> halo[3];
    array2D<float> bloom[3];
    float haloUniform[3][3] = {};   // also produced by the cached region
};

std::mutex haloCacheMutex;
std::deque<std::shared_ptr<const HaloCacheEntry>> haloCache;

std::uint64_t hashPlane(std::uint64_t h, const array2D<float>& plane, int width, int height)
{
    for (int y = 0; y < height; ++y) {
        // Hash every pixel, keeping array2D row padding out of the key.
        h = (h ^ localPreviewFingerprint(plane[y], width)) * 0x100000001b3ULL;
    }
    return h;
}

void filmPresetsV3(
    LabImage* lab,
    const procparams::FilmPresetsParams& fp,
    const FilmLabContext& context,
    bool multiThread,
    const float (*tapToCanonical)[3],
    bool clampOOG,
    float filmTapWhite)
{
    const FilmLabStock& stockRecord = findStock(fp.preset);
    const Glib::ustring processName = fp.process == "auto" ? defaultProcess(stockRecord.stockClass) : fp.process;
    FilmLabV3Profile stock = makeV3Profile(stockRecord);
    const FilmLabV3Process process = makeV3Process(processName);
    const FilmLabV3Output output = makeV3Output(fp.output);
    const bool stopsIndexed = fp.modelVersion >= 4;
    const bool materialModel = fp.modelVersion >= 5;
    // V6: halation as the film's own optics deliver it. The amount is the
    // traced stack's (the slider multiplies it, 0 = as traced), every tone
    // halates in proportion to its exposure, and the backing is explicit.
    const bool tracedEnergy = fp.modelVersion >= 6;

    // V6: each layer answers to the light's spectrum (see FilmSpectralResponse).
    FilmSpectralResponse spectralResponse;
    if (tracedEnergy && !std::getenv("STEEP_FILMLAB_NO_SPECTRAL")) {
        if (stockRecord.stockClass == StockClass::Monochrome) {
            spectralResponse.buildMonochrome(fp.bwFilter);
        } else if (stockRecord.stockClass != StockClass::Custom) {
            spectralResponse.buildColour(stockRecord.stockClass, V4_SPECTRAL_STRENGTH);
        }
    }

    FilmLabV4Character character;

    if (stopsIndexed
            && stockRecord.stockClass != StockClass::Custom
            && stockRecord.stockClass != StockClass::Monochrome) {
        stock.spectral = makeV4SpectralMatrix(stockRecord.stockClass);
        character = makeV4Character(fp.preset);
        stock.coupling *= character.couplingMul;
        stock.layerGamma[0] *= character.redGammaMul;
        stock.layerGamma[2] *= character.blueGammaMul;
        stock.layerToe[0] += character.redToeAdd;
        stock.layerToe[2] += character.blueToeAdd;
    }

    const auto tables = filmLabTables(fp, stock, process, output, stockRecord, character, multiThread);
    const auto& curves = tables->curves;
    const auto& printLUT = tables->print;

    const TMatrix canonicalMatrix = ICCStore::getInstance()->workingSpaceMatrix("ACESp1");
    const TMatrix canonicalInverse = ICCStore::getInstance()->workingSpaceInverseMatrix("ACESp1");
    const TMatrix displayInverse = ICCStore::getInstance()->workingSpaceInverseMatrix("sRGB");
    const TMatrix displayForward = ICCStore::getInstance()->workingSpaceMatrix("sRGB");
    float matrix[3][3];
    float inverse[3][3];
    float displayMatrix[3][3] = {};
    float displayToCanonical[3][3] = {};
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            matrix[row][col] = static_cast<float>(canonicalMatrix[row][col]);
            inverse[row][col] = static_cast<float>(canonicalInverse[row][col]);
            for (int k = 0; k < 3; ++k) {
                displayMatrix[row][col] += displayInverse[row][k] * canonicalMatrix[k][col];
                displayToCanonical[row][col] += canonicalInverse[row][k] * displayForward[k][col];
            }
        }
    }

    // V4 scene mode needs the tap, the rgbProc snapshot, and matching
    // geometry; anything missing degrades to the V3 display-referred input,
    // which keeps the first frame after enabling and any stale-buffer state
    // rendering instead of failing.
    const bool sceneMode = fp.modelVersion >= 4
        && tapToCanonical != nullptr
        && context.sceneTap != nullptr
        && context.rgbSnapshot != nullptr
        && context.sceneTap->getWidth() == lab->W
        && context.sceneTap->getHeight() == lab->H
        && context.rgbSnapshot->W == lab->W
        && context.rgbSnapshot->H == lab->H;

    FilmLabV4SceneFetch sceneFetch;
    if (sceneMode) {
        sceneFetch.tap = context.sceneTap;
        sceneFetch.snapshot = context.rgbSnapshot;
        sceneFetch.lab = lab;
        sceneFetch.labInverse = inverse;
        sceneFetch.workingClipReference = materialModel;
        sceneFetch.clampOOG = clampOOG;
        for (int row = 0; row < 3; ++row) {
            for (int col = 0; col < 3; ++col) {
                sceneFetch.tapMatrix[row][col] = tapToCanonical[row][col];
            }
        }
    }

    const int scale = std::max(context.scale, 1);
    const int fullWidth = context.fullWidth > 0 ? context.fullWidth : lab->W * scale;
    const int fullHeight = context.fullHeight > 0 ? context.fullHeight : lab->H * scale;
    const int fullShort = std::max(1, std::min(fullWidth, fullHeight));
    const float strength = LIM(fp.strength / 100.f, 0.f, 1.f);
    const float characterScale = materialModel ? 1.f : filmCharacterScale(strength);

    // Motion-picture stock carries a remjet anti-halation backing that soaks
    // up nearly all of the light before it can bounce off the base, so
    // developed in its native ECN-2 bath it barely halates. Strip the remjet
    // and cross-process it in C-41 - the CineStill workflow - and the same
    // emulsion produces the famous red glow. V4 keys this off the process
    // the user already selects; V2/V3 keep their stock table as tuned.
    float remjetFactor = 1.f;
    if (stopsIndexed && !materialModel && stockRecord.stockClass == StockClass::MotionNegative) {
        remjetFactor = processName == "c41" ? 1.30f : 0.30f;
    }
    if (materialModel) {
        // Construction at exposure, not the subsequently selected chemistry.
        remjetFactor = stockRecord.stockClass == StockClass::MotionNegative ? 0.30f : 0.55f;
        if (fp.preset == "cinema_reveal_35" || fp.preset == "ember") {
            remjetFactor = 1.f;
        }
    }

    // V6: a multiplier on the traced energy. 0 on the slider is the film as
    // traced; +100 is eight times that, -100 is none.
    const float halationMultiplier = fp.halation >= 0
        ? std::exp2(std::min(fp.halation, 100) / 100.f * 3.f)
        : SQR(1.f + std::max(fp.halation, -100) / 100.f);
    const float halation = tracedEnergy
        ? halationMultiplier
        : LIM((stockRecord.halation + fp.halation / 155.f) * characterScale * remjetFactor, 0.f, 0.92f);
    const float bloom = LIM((stock.bloom + fp.bloom / 180.f) * characterScale, 0.f, 0.65f);
    // Onset as a fraction of diffuse white, not stops above it - see
    // halationHighlightSource. Positive slider still means "trigger later".
    const float halationOnset = LIM(0.78f + fp.halationThreshold / 420.f, 0.45f, 0.97f);
    // Scene mode has real magnitudes again, so the onset returns to stops
    // relative to diffuse white: the slider spans +/- two stops.
    const float halationOnsetStopsV4 = fp.halationThreshold / 50.f;
    const float halationSize = std::exp2(fp.halationSize / 100.f * 1.35f);
    const float halationWarmth = LIM(1.f + fp.halationColor / 160.f, 0.35f, 1.65f);

    array2D<float> halationSource;
    array2D<float> halationInner;
    array2D<float> halationOuter;
    std::shared_ptr<const HaloCacheEntry> optics;
    int halationReduction = 1;
    int halationWidth = 0;
    int halationHeight = 0;
    if (!materialModel && (halation > 0.001f || bloom > 0.001f)) {
        halationReduction = scale <= 1 ? 4 : (scale <= 2 ? 2 : 1);
        halationWidth = std::max(1, (lab->W + halationReduction - 1) / halationReduction);
        halationHeight = std::max(1, (lab->H + halationReduction - 1) / halationReduction);
        halationSource(halationWidth, halationHeight, ARRAY2D_CLEAR_DATA);
        halationInner(halationWidth, halationHeight, ARRAY2D_CLEAR_DATA);
        halationOuter(halationWidth, halationHeight, ARRAY2D_CLEAR_DATA);
        array2D<float> halationScratch(halationWidth, halationHeight, ARRAY2D_CLEAR_DATA);

#ifdef _OPENMP
        #pragma omp parallel for schedule(dynamic, 16) if (multiThread)
#endif
        for (int row = 0; row < halationHeight; ++row) {
            for (int col = 0; col < halationWidth; ++col) {
                // Average the block rather than sampling its centre. Point
                // sampling made the highlight mask depend on which pixels the
                // decimation happened to land on, so the halo shimmered and
                // moved as the user changed zoom.
                const int rowStart = row * halationReduction;
                const int colStart = col * halationReduction;
                const int rowEnd = std::min(rowStart + halationReduction, lab->H);
                const int colEnd = std::min(colStart + halationReduction, lab->W);
                float accumulated = 0.f;
                int samples = 0;
                for (int sourceRow = rowStart; sourceRow < rowEnd; ++sourceRow) {
                    for (int sourceCol = colStart; sourceCol < colEnd; ++sourceCol) {
                        float r;
                        float g;
                        float b;

                        if (sceneMode) {
                            float labR;
                            float labG;
                            float labB;
                            sceneFetch.fetch(sourceRow, sourceCol, r, g, b, labR, labG, labB);
                            const float y = std::max(luminance(r, g, b), 0.f);
                            const float peak = std::max(r, std::max(g, b));
                            accumulated += halationHighlightSourceV4(y, peak, halationOnsetStopsV4);
                        } else {
                            toCanonicalV3(lab, sourceRow, sourceCol, inverse, r, g, b);
                            const float y = std::max(luminance(r, g, b), 0.f);
                            const float peak = std::max(r, std::max(g, b));
                            accumulated += halationHighlightSource(y, peak, halationOnset);
                        }

                        ++samples;
                    }
                }
                halationSource[row][col] = samples > 0 ? accumulated / samples : 0.f;
            }
        }

        // Halation spreads much further than this used to allow: on a 4000px
        // frame the old coefficients gave a 5px core and a 16px tail, which
        // reads as a thin outline rather than a glow. Scattering through the
        // base and back puts real bleed tens of pixels out at that scale.
        float innerRadiusPixels;
        float outerRadiusPixels;

        if (stopsIndexed) {
            // The halo is a property of the film, not of the frame: light
            // that pierces the emulsion reflects off the base at the
            // critical-angle band and re-exposes a RING ~140um out, and a
            // weaker multiple-bounce tail reaches ~480um. Converting through
            // the frame's physical short side means a 6x7 or 4x5 frame shows
            // a proportionally tighter halo than 35mm at the same print
            // size, which is exactly why large format looks "cleaner".
            const float frameShortMM = fp.format == "120" ? 56.f
                : fp.format == "large" ? 95.f : 24.f;
            const float pixelsPerMM = fullShort / frameShortMM;
            innerRadiusPixels = 0.140f * pixelsPerMM * halationSize;
            outerRadiusPixels = 0.480f * pixelsPerMM * halationSize;
        } else {
            const float baseRadius = fullShort * (0.0035f + halation * 0.0075f) * halationSize;
            innerRadiusPixels = baseRadius;
            outerRadiusPixels = baseRadius * 3.25f;
        }

        const int innerRadius = LIM(
            static_cast<int>(innerRadiusPixels / (scale * halationReduction) + 0.5f),
            1,
            48);
        const int outerRadius = LIM(
            static_cast<int>(outerRadiusPixels / (scale * halationReduction) + 0.5f),
            innerRadius + 1,
            96);
        halationBlur(halationSource, halationInner, halationScratch, innerRadius, halationWidth, halationHeight, multiThread);
        halationBlur(halationSource, halationOuter, halationScratch, outerRadius, halationWidth, halationHeight, multiThread);
        halationScratch.free();

#ifdef _OPENMP
        #pragma omp parallel for schedule(dynamic, 16) if (multiThread)
#endif
        for (int row = 0; row < halationHeight; ++row) {
            for (int col = 0; col < halationWidth; ++col) {
                const float source = halationSource[row][col];

                if (stopsIndexed) {
                    // Film's halation is an edge phenomenon, not a veil: the
                    // anti-halation layer eats most of the light, and what
                    // bounces lands in a band just OUTSIDE the highlight's
                    // contour. Subtracting nearly all of the source's own
                    // footprint from the ring blur leaves exactly that band;
                    // the multiple-bounce tail keeps only a quarter of the
                    // weight so a frame full of blown bokeh gets red fringes
                    // on every blob instead of one milky global glow - which
                    // is what an unbudgeted two-Gaussian mix produced.
                    const float ring = std::max(halationInner[row][col] - source * 0.85f, 0.f);
                    const float tail = std::max(halationOuter[row][col] - source * 0.30f, 0.f);
                    halationInner[row][col] = halation * V4_HALATION_ENERGY
                        * (ring * stock.halationInner + tail * stock.halationOuter * 0.25f);
                    halationOuter[row][col] = bloom * (ring * 0.72f + tail * 0.28f);
                } else {
                    const float inner = std::max(halationInner[row][col] - source * 0.32f, 0.f);
                    const float outer = std::max(halationOuter[row][col] - source * 0.18f, 0.f);
                    halationInner[row][col] = halation * (inner * stock.halationInner + outer * stock.halationOuter);
                    halationOuter[row][col] = bloom * (inner * 0.72f + outer * 0.28f);
                }
            }
        }
        halationSource.free();
    }

    const float opticalScale = materialModel && context.samplingScale > 0.0
        ? context.samplingScale : static_cast<float>(scale);
    const float negativeGain = std::exp2(LIM(static_cast<float>(fp.exposure), -4.f, 4.f)
        - LIM(static_cast<float>(fp.pushPull), -2.f, 3.f) * 0.32f);
    const float opticalOnset = std::exp2(fp.halationThreshold / 50.f);
    // Light that crosses the base does so in proportion to the exposure,
    // whatever the tone: there is no threshold in the film. V5 weighted the
    // source towards the highlights (0.15 at middle grey, 0.5 at white), which
    // mostly removed the faint warm bleed along ordinary bright edges; flat
    // areas were never at stake, their share is subtracted below. In V6 the
    // source is the exposure itself, and raising the Threshold slider above
    // zero brings the highlight weighting back, as a choice.
    const float sourceGate = tracedEnergy ? LIM(fp.halationThreshold / 100.f, 0.f, 1.f) : 1.f;
    // V6: a ceiling on what one pixel feeds the halo. Highlight compression
    // holds a neutral highlight at the tap's white (filmTapWhite), but it
    // works on the average of the channels, so a coloured lamp slips through
    // at many times that: after a +3.7 EV night edit, sodium lamps sat at
    // seven times white and drowned the frame in halation. Above white the
    // source now grows with the logarithm of the light, as the neutral
    // highlight beside it effectively does. (What a clipped light really
    // was is the light estimate's job, further down.)
    const float sourceCeiling = tracedEnergy && sceneMode && filmTapWhite > 1.f ? filmTapWhite / MAXVALF : 0.f;
    const auto sourceWeight = [sourceGate, opticalOnset, negativeGain, sourceCeiling](float peak) {
        float weight = sourceGate > 0.f
            ? 1.f - sourceGate + sourceGate * filmoptics::highlightWeight(peak * negativeGain, opticalOnset)
            : 1.f;
        if (sourceCeiling > 0.f && peak > sourceCeiling) {
            weight *= sourceCeiling * (1.f + std::log(peak / sourceCeiling)) / peak;
        }
        return weight;
    };
    const float bloomFraction = materialModel ? bloom * 0.08f : 0.f;
    if (materialModel && (halation > 0.001f || bloomFraction > 0.0001f)) {
        // Four full-resolution pixels per plane pixel up to 50% zoom. Halving
        // that sharpens the traced ring's edge by ~10% (measured ring contrast
        // 1.41 -> 1.56) for ~15% longer 24 MP exports: not worth it for an
        // edge that is ~4 px soft at export size.
        halationReduction = opticalScale <= 1.f ? 4 : (opticalScale <= 2.f ? 2 : 1);
        // Below 50% zoom the plane is already at display resolution, and the
        // halo kernel is smooth at that scale: while a slider is dragging,
        // a half-resolution plane (a quarter of the pixels) is not visibly
        // different. The settled pass redoes it at full resolution.
        if (context.interactive && halationReduction == 1) {
            halationReduction = 2;
            context.reducedOptics = true;
        }
        halationWidth = (lab->W + halationReduction - 1) / halationReduction;
        halationHeight = (lab->H + halationReduction - 1) / halationReduction;
        array2D<float> source[3];
        for (int c = 0; c < 3; ++c) {
            source[c](halationWidth, halationHeight);
        }
        // V6 light recovery. A lamp that clips the sensor reaches this stage
        // at the clip level, though it was tens to thousands of times
        // brighter, and halation is proportional to the light that crossed
        // the base: at the recorded value a street lamp barely halates. The
        // clipped part of the source is therefore raised to an estimate of
        // what the light was (filmoptics::emitterStops: from the exposure
        // the camera used), where its surroundings say it is a light and not
        // an over-exposed surface (filmoptics::emitterConfidence). Only the
        // optical sources are raised: the pixel's own exposure stays as
        // recorded, it is at the film's shoulder either way.
        const float clipLevel = tracedEnergy && sceneMode ? filmTapWhite / MAXVALF : 0.f;
        float lightStops = clipLevel > 1e-4f ? filmoptics::emitterStops(context.clipLuminance, fp.lightSources) : 0.f;
        // Test hook (tools/filmlab_lights_probe.py): a fixed number of stops
        // for every light, whatever its size, to compare against a scene
        // whose true brightness is known.
        const char* const fixedStops = lightStops > 0.f ? std::getenv("STEEP_FILMLAB_LIGHTS_STOPS") : nullptr;
        if (fixedStops) {
            lightStops = static_cast<float>(std::atof(fixedStops));
        }
        // Bloom reads the unmodified source. Only halation consumes
        // recovered light. Keep the diagnostic probe active when requested.
        const bool traceLights = std::getenv("STEEP_FILMLAB_LIGHTS_TRACE") != nullptr;
        const bool recoverLights = (halation > 0.001f || traceLights)
            && lightStops > 0.01f && halationWidth >= 8 && halationHeight >= 8;
        // How much of the estimate a pixel gets rises smoothly over the last
        // three quarters of a stop below the clip. A light's image does not
        // end where the sensor happens to clip: raising the clipped core
        // alone made a glow in the shape of the clipping, not of the light.
        const float clipLow = 0.6f * clipLevel;
        const float clipHigh = clipLevel;
        array2D<float> clipped[3];
        array2D<float> clipMask;
        array2D<float> clipSurround;
        if (recoverLights) {
            for (int c = 0; c < 3; ++c) {
                clipped[c](halationWidth, halationHeight);
            }
            clipMask(halationWidth, halationHeight);
            clipSurround(halationWidth, halationHeight);
        }
        float tapPeakMax = 0.f; // maximum of peaks above clipLow, or zero
#ifdef _OPENMP
        #pragma omp parallel reduction(max:tapPeakMax) if (multiThread)
#endif
        {
            FilmLabSceneRow scene(lab->W);
            constexpr int SUMS = 8; // light, clipped light, clip mask, surround
            std::vector<float> sums(static_cast<size_t>(halationWidth) * SUMS);
#ifdef _OPENMP
            #pragma omp for schedule(dynamic, 16)
#endif
            for (int y = 0; y < halationHeight; ++y) {
                std::fill(sums.begin(), sums.end(), 0.f);
                const int firstRow = y * halationReduction;
                const int endRow = std::min(firstRow + halationReduction, lab->H);
                for (int sy = firstRow; sy < endRow; ++sy) {
                    if (sceneMode) {
                        sceneFetch.fetchRow(sy, scene, false, true);
                    } else {
                        toCanonicalRow(lab, sy, inverse, scene[0], scene[1], scene[2]);
                    }
                    const float* const red = scene[FilmLabSceneRow::R];
                    const float* const green = scene[FilmLabSceneRow::G];
                    const float* const blue = scene[FilmLabSceneRow::B];
                    const float* const peaks = scene[FilmLabSceneRow::PEAK];
                    float* sum = sums.data();
                    for (int x = 0; x < halationWidth; ++x, sum += SUMS) {
                        const int endCol = std::min((x + 1) * halationReduction, lab->W);
                        for (int sx = x * halationReduction; sx < endCol; ++sx) {
                            const float r = red[sx];
                            const float g = green[sx];
                            const float b = blue[sx];
                            const float weight = sourceWeight(std::max(r, std::max(g, b)));
                            sum[0] += std::max(r, 0.f) * weight;
                            sum[1] += std::max(g, 0.f) * weight;
                            sum[2] += std::max(b, 0.f) * weight;
                            if (recoverLights) {
                                const float peak = sceneMode ? peaks[sx] : 0.f;
                                if (peak > clipLow) {
                                    const float ramp = smoothStep(clipLow, clipHigh, peak);
                                    const float k = ramp * ramp;
                                    sum[3] += std::max(r, 0.f) * weight * k;
                                    sum[4] += std::max(g, 0.f) * weight * k;
                                    sum[5] += std::max(b, 0.f) * weight * k;
                                    sum[6] += k;
                                    sum[7] += (1.f - k) * peak;
                                    tapPeakMax = std::max(tapPeakMax, peak);
                                } else {
                                    sum[7] += std::max(peak, 0.f);
                                }
                            }
                        }
                    }
                }
                const float* sum = sums.data();
                for (int x = 0; x < halationWidth; ++x, sum += SUMS) {
                    const int count = (endRow - firstRow)
                        * (std::min((x + 1) * halationReduction, lab->W) - x * halationReduction);
                    for (int c = 0; c < 3; ++c) {
                        source[c][y][x] = sum[c] / count;
                    }
                    if (recoverLights) {
                        for (int c = 0; c < 3; ++c) {
                            clipped[c][y][x] = sum[3 + c] / count;
                        }
                        clipMask[y][x] = sum[6] / count;
                        clipSurround[y][x] = sum[7] / count;
                    }
                }
            }
        }

        if (context.superseded && context.superseded()) {
            return;
        }
        // An empty mask leaves every source pixel unchanged. Skip both
        // surround filters and the five extra hashes in this case.
        const bool applyRecovery = recoverLights && (tapPeakMax > 0.f || traceLights);
        // Only downstream print controls can be removed from the optics
        // key. Changes to light recovery, source exposure and size still miss.
        auto opticalKey = fp;
        opticalKey.printExposure = opticalKey.saturation = opticalKey.outputSoftness = 0;
        const bool cacheable = !context.oneShot && !std::getenv("STEEP_FILMLAB_NO_HALO_CACHE")
            && !std::getenv("STEEP_FILMLAB_LIGHTS_STOPS");
        const auto startHash = edittrace::enabled() ? edittrace::nowUs() : 0;
        // Everything below reads only these planes and the settings.
        std::uint64_t sourceHash = 1469598103934665603ULL;
        if (cacheable) {
            // Independent hashes let the larger settled planes run in
            // parallel. Fold them in a fixed order for all thread counts.
            std::uint64_t hashes[8] = {};
            const int count = applyRecovery ? 8 : 3;
#ifdef _OPENMP
            #pragma omp parallel for schedule(static) if (multiThread && size_t(halationWidth)*halationHeight > 420000)
#endif
            for (int c = 0; c < count; ++c) {
                const auto& plane = c < 3 ? source[c] : c < 6 ? clipped[c-3] : c == 6 ? clipMask : clipSurround;
                hashes[c] = hashPlane(1469598103934665603ULL, plane, halationWidth, halationHeight);
            }
            for (int c = 0; c < count; ++c) sourceHash = (sourceHash ^ hashes[c]) * 0x100000001b3ULL;
        }
        const auto hashDone = edittrace::enabled() ? edittrace::nowUs() : 0;
        const auto matches = [&](const HaloCacheEntry& e) {
            return e.sourceHash == sourceHash && e.width == halationWidth && e.height == halationHeight
                && e.reduction == halationReduction && e.originX == context.originX && e.originY == context.originY
                && e.fullWidth == fullWidth && e.fullHeight == fullHeight && e.opticalScale == opticalScale
                && e.clipLuminance == context.clipLuminance && e.tapWhite == filmTapWhite
                && e.fp == opticalKey;
        };
        if (cacheable) {
            std::lock_guard<std::mutex> lock(haloCacheMutex);
            for (const auto& entry : haloCache) {
                if (matches(*entry)) {
                    optics = entry;
                    break;
                }
            }
        }
        const bool hit = bool(optics);
        if (!hit) {
            auto entry = std::make_shared<HaloCacheEntry>();
            auto& materialHalo = entry->halo;
            auto& materialBloom = entry->bloom;
            auto& haloUniform = entry->haloUniform;
            for (int c = 0; c < 3; ++c) {
                materialHalo[c](halationWidth, halationHeight, ARRAY2D_CLEAR_DATA);
                // Keep the sampling path uniform when bloom contributes zero.
                materialBloom[c](halationWidth, halationHeight, bloomFraction == 0.f ? ARRAY2D_CLEAR_DATA : 0);
            }
            const float frameMM = fp.format == "120" ? 56.f : fp.format == "large" ? 95.f : 24.f;
            const float pixelsPerMM = fullShort / frameMM / (opticalScale * halationReduction);
            const float bloomSigma = 0.38f * pixelsPerMM * halationSize;
            // Small thumbnail planes cannot support the recursive filter's
            // boundary stencil. Below that size the spatial effect is unresolved.
            const bool tiny = halationWidth < 8 || halationHeight < 8;
            for (int c = 0; c < 3 && bloomFraction != 0.f; ++c) {
    #ifdef _OPENMP
                #pragma omp parallel if (multiThread)
    #endif
                gaussianBlur(source[c], materialBloom[c], halationWidth, halationHeight, tiny ? 0.0 : bloomSigma);
            }

            if (context.superseded && context.superseded()) {
                return;
            }
            // The recovered light goes to halation only, which is why it comes
            // after the bloom above: the wide soft glow of a lamp is the lens's
            // doing and is already in the photograph at its true strength.
            if (applyRecovery) {
                // What surrounds each clipped area, over 4% of the frame's short
                // side: the mean of the unclipped light there. Deep inside a
                // clipped area wider than that nothing unclipped is in reach, the
                // evidence runs out and the light stays as recorded, which also
                // keeps a large burnt-out area from flooding the frame.
                const double surroundSigma = 0.04 * fullShort / (opticalScale * halationReduction);
                array2D<float> maskBlur(halationWidth, halationHeight);
                array2D<float> surroundBlur(halationWidth, halationHeight);
    #ifdef _OPENMP
                #pragma omp parallel if (multiThread)
    #endif
                {
                    gaussianBlur(clipMask, maskBlur, halationWidth, halationHeight, surroundSigma);
                    gaussianBlur(clipSurround, surroundBlur, halationWidth, halationHeight, surroundSigma);
                }
                double raisedPixels = 0.0;
                double addedLight = 0.0;
                double recordedLight = 0.0;
    #ifdef _OPENMP
                #pragma omp parallel for schedule(static) reduction(+:raisedPixels, addedLight, recordedLight) if (multiThread)
    #endif
                for (int y = 0; y < halationHeight; ++y) {
                    for (int x = 0; x < halationWidth; ++x) {
                        recordedLight += source[1][y][x];
                        if (clipMask[y][x] <= 0.f) {
                            continue;
                        }
                        const float open = 1.f - maskBlur[y][x];
                        const float surround = surroundBlur[y][x] / std::max(open, 1e-3f) / clipLevel;
                        const float confidence = filmoptics::emitterConfidence(surround) * smoothStep(0.02f, 0.15f, open);
                        const float size = fixedStops ? 1.f : filmoptics::emitterSizeFactor(maskBlur[y][x]);
                        const float extra = std::exp2(lightStops * confidence * size) - 1.f;
                        for (int c = 0; c < 3; ++c) {
                            source[c][y][x] += extra * clipped[c][y][x];
                        }
                        raisedPixels += clipMask[y][x] * confidence;
                        addedLight += extra * clipped[1][y][x];
                    }
                }
                if (traceLights) {
                    std::fprintf(stderr, "[filmlab-lights] %dx%d plane: clip %.3f, clip luminance %.1f cd/m2, lights +%.2f stops; "
                                 "%.4f%% of the frame raised, source light x%.3f, brightest pixel %.3f\n",
                                 halationWidth, halationHeight, clipLevel, context.clipLuminance, lightStops,
                                 100.0 * raisedPixels / (double(halationWidth) * halationHeight),
                                 recordedLight > 0.0 ? 1.0 + addedLight / recordedLight : 1.0, tapPeakMax);
                }
            }
            // Halation: the kernel traced through this film's own layers
            // (tools/halation_tracer.cc) -- a ring that starts where the base
            // reflects totally, with the colour split the layer stack produces,
            // and without the uniform-field share the stock curve already holds,
            // so flat areas are untouched and only edges and lights halate.
            // Strength keeps the budget the Gaussian model had: white light puts
            // halation * 0.12 into the red layer (x warmth, blue / warmth).
            if (halation > 0.001f && !tiny) {
                const filmhalation::Construction construction = materialHaloConstruction(stockRecord, fp);
                const filmhalation::HaloTable& haloTable = filmhalation::table(construction);
                const float whiteToRed = haloTable.total[0][0] + haloTable.total[1][0] + haloTable.total[2][0];
                // V5 kept the Gaussian model's budget (white light puts
                // halation * 0.12 into the red layer, whatever the stack); V6
                // takes the traced kernels at their own energy.
                // The tracer treats the emulsion as a fully diffusing layer, which
                // sends far more light past the base's critical angle than a real
                // coating does; that barely matters behind an anti-halation layer,
                // but without one (backing removed, and the monochrome stack) the
                // traced return was several times what such films show. Those two
                // are scaled to about a third.
                // (Told apart by the return itself: over 3% of white light into the red layer.)
                const bool unprotected = whiteToRed > 0.03f;
                const float traced = unprotected ? 0.35f : 1.f;
                const float scale = tracedEnergy ? halation * traced : halation * 0.12f / std::max(whiteToRed, 1e-9f);
                const float layerWarmth[3] = {halationWarmth, 1.f, 1.f / halationWarmth};
                float gain[3][3];
                for (int b = 0; b < 3; ++b) {
                    for (int k = 0; k < 3; ++k) {
                        gain[b][k] = scale * layerWarmth[k];
                        haloUniform[b][k] = gain[b][k] * haloTable.total[b][k];
                    }
                }
                float** const sourceRows[3] = {source[0], source[1], source[2]};
                float** const haloRows[3] = {materialHalo[0], materialHalo[1], materialHalo[2]};
                // Off the optical axis light meets the film at an angle and the
                // halo leans outwards (tools/halation_tracer.cc --oblique). The
                // tilt at each point follows from its distance to the frame's
                // centre and a typical exit pupil distance for the format.
                filmhalation::Obliquity obliquity;
                obliquity.centreX = ((fullWidth * 0.5f - context.originX) / opticalScale + 0.5f) / halationReduction - 0.5f;
                obliquity.centreY = ((fullHeight * 0.5f - context.originY) / opticalScale + 0.5f) / halationReduction - 0.5f;
                // SLR (retrofocus) lenses put their exit pupil well in front of
                // the film, wide rangefinder lenses close to it, telecentric
                // designs at infinity: no lean at all.
                const bool rangefinder = fp.lensDesign == "rangefinder";
                obliquity.exitPupilMM = fp.format == "120" ? (rangefinder ? 45.f : 90.f)
                    : fp.format == "large" ? (rangefinder ? 100.f : 200.f)
                    : (rangefinder ? 25.f : 60.f);
                // Convolve on the reduced plane, but take the uniform share off in
                // the per-pixel loop below, where a small light's own exposure is
                // known exactly instead of smeared over a reduced pixel.
                if (!filmhalation::convolve(construction, sourceRows, haloRows, halationWidth, halationHeight,
                                             pixelsPerMM, halationSize, gain, multiThread, false,
                                             fp.lensDesign == "telecentric" ? nullptr : &obliquity,
                                             !context.oneShot && context.scale > 1, context.superseded,
                                             !context.oneShot && context.scale > 1
                                                 && !std::getenv("STEEP_NO_SETTLED_SPECTRUM")
                                                 && MemGuard::commitHeadroomBytes() >= (6ULL << 30)
                                                 && MemGuard::physicalMemoryBytes() >= (16ULL << 30))) {
                    return;
                }
            }

            if (context.superseded && context.superseded()) {
                return;
            }
            // An export's planes are full size and never asked for again: kept,
            // they held up to three of them (hundreds of MB) after the export.
            optics = entry;
            if (cacheable) {
                entry->sourceHash = sourceHash;
                entry->width = halationWidth;
                entry->height = halationHeight;
                entry->reduction = halationReduction;
                entry->originX = context.originX;
                entry->originY = context.originY;
                entry->fullWidth = fullWidth;
                entry->fullHeight = fullHeight;
                entry->opticalScale = opticalScale;
                entry->clipLuminance = context.clipLuminance;
                entry->tapWhite = filmTapWhite;
                entry->fp = opticalKey;
                std::lock_guard<std::mutex> lock(haloCacheMutex);
                constexpr size_t limit = 128 * 1024 * 1024;
                const auto bytes = [](const HaloCacheEntry& e) { return size_t(e.width) * e.height * 6 * sizeof(float); };
                size_t retained = bytes(*entry);
                if (retained <= limit) {
                    for (const auto& old : haloCache) {
                        retained += bytes(*old);
                    }
                    haloCache.push_front(std::move(entry));
                    while (haloCache.size() > 3 || retained > limit) {
                        retained -= bytes(*haloCache.back());
                        haloCache.pop_back();
                    }
                }
            } // cacheable
        } // miss
        if (edittrace::enabled()) {
            const auto hashed = cacheable ? size_t(halationWidth) * halationHeight * (applyRecovery ? 8 : 3) * sizeof(float) : 0;
            edittrace::logf("film-halo hit=%d hashBytes=%llu copies=0 hashMs=%.2f opticsMs=%.2f",
                            int(hit), static_cast<unsigned long long>(hashed), (hashDone - startHash) / 1000.,
                            (edittrace::nowUs() - hashDone) / 1000.);
        }
    }

    if (context.superseded && context.superseded()) {
        return;
    }

    // V6 emulsion sharpness: each layer records the image through the
    // scatter of the emulsion above and around it, so each has its own
    // resolving power (layerResolution) and the red record is the softest.
    // The loss is in the exposure, before the density curve, which is why
    // film softens highlights' edges into the shadows more than the reverse.
    // Stored as the difference from the unsoftened layer exposure, so the
    // main loop can add it to an exposure that already carries halation.
    // It is a few microns wide: below ~0.3 of a pixel there is nothing to
    // do, so it shows at 100% and in exports, less on larger formats.
    // The adjacency pre-pass below reads the same scene pixels as the
    // softening pass; when both run, the softening pass records their
    // luminance on the way and saves the adjacency pass its own fetch.
    const float adjacencyStrength = LIM(
        stock.acutance - output.softness - fp.outputSoftness / 150.f,
        -0.72f,
        0.85f) * (materialModel ? 1.f : strength) * characterScale;
    // Not in an export, where the extra plane would add to the softening's
    // peak.
    bool adjacencyWanted = false;
    if (!context.oneShot && stopsIndexed && adjacencyStrength > 0.002f && lab->W > 4 && lab->H > 4) {
        const float frameShortMM = fp.format == "120" ? 56.f
            : fp.format == "large" ? 95.f : 24.f;
        adjacencyWanted = V4_ADJACENCY_MM * (fullShort / frameShortMM) / scale >= 0.5f;
    }
    array2D<float> sceneLuma;

    const Matrix4 spectralMatrix(stock.spectral.data());
    array2D<float> layerSoften[3];
    bool softenLayers = false;
    if (tracedEnergy && stockRecord.stockClass != StockClass::Custom && fp.filmSharpness < 100
            && lab->W > 8 && lab->H > 8) {
        const float frameShortMM = fp.format == "120" ? 56.f : fp.format == "large" ? 95.f : 24.f;
        const float pixelsPerMM = fullShort / frameShortMM / opticalScale;
        float f50[3];
        layerResolution(stockRecord, f50);
        float sigma[3];
        float widest = 0.f;
        for (int k = 0; k < 3; ++k) {
            sigma[k] = filmoptics::emulsionSigmaMM(f50[k] * filmoptics::emulsionSharpnessScale(fp.filmSharpness)) * pixelsPerMM;
            widest = std::max(widest, sigma[k] * filmoptics::emulsionSkirt);
        }
        if (widest >= 0.3f) {
            softenLayers = true;
            for (int k = 0; k < 3; ++k) {
                layerSoften[k](lab->W, lab->H);
            }
            if (adjacencyWanted) {
                sceneLuma(lab->W, lab->H);
            }
#ifdef _OPENMP
            #pragma omp parallel if (multiThread)
#endif
            {
                FilmLabSceneRow scene(lab->W);
#ifdef _OPENMP
                #pragma omp for schedule(dynamic, 16)
#endif
                for (int row = 0; row < lab->H; ++row) {
                    if (sceneMode) {
                        sceneFetch.fetchRow(row, scene, false, false);
                    } else {
                        toCanonicalRow(lab, row, inverse, scene[0], scene[1], scene[2]);
                    }
                    const float* const red = scene[FilmLabSceneRow::R];
                    const float* const green = scene[FilmLabSceneRow::G];
                    const float* const blue = scene[FilmLabSceneRow::B];
                    float* const rows[3] = {layerSoften[0][row], layerSoften[1][row], layerSoften[2][row]};
                    if (adjacencyWanted) {
                        for (int col = 0; col < lab->W; ++col) {
                            sceneLuma[row][col] = luminance(red[col], green[col], blue[col]);
                        }
                    }
                    for (int col = 0; col < lab->W; ++col) {
                        const Float4 light(std::max(red[col], 0.f), std::max(green[col], 0.f), std::max(blue[col], 0.f), 0.f);
                        Float4 exposure = spectralMatrix * light;
                        if (spectralResponse.active) {
                            exposure = spectralResponse.apply(std::max(red[col], 0.f), std::max(green[col], 0.f),
                                                              std::max(blue[col], 0.f), exposure);
                        }
                        float layer[4];
                        exposure.store(layer);
                        for (int k = 0; k < 3; ++k) {
                            rows[k][col] = layer[k];
                        }
                    }
                }
            }
            // Both Gaussians run from the unsoftened layer; rows first, into
            // two scratch planes, then columns straight into the difference.
            array2D<float> rowsCore(lab->W, lab->H);
            array2D<float> rowsSkirt(lab->W, lab->H);
            for (int k = 0; k < 3; ++k) {
                const std::vector<float> core = bandLimitedGaussian(sigma[k]);
                const std::vector<float> skirt = bandLimitedGaussian(sigma[k] * filmoptics::emulsionSkirt);
                float** const layer = layerSoften[k];
                convolveRows(layer, rowsCore, lab->W, lab->H, core, multiThread);
                convolveRows(layer, rowsSkirt, lab->W, lab->H, skirt, multiThread);
                float** const coreRows = rowsCore;
                float** const skirtRows = rowsSkirt;
                const int coreRadius = static_cast<int>(core.size()) - 1;
                const int skirtRadius = static_cast<int>(skirt.size()) - 1;
                const int lastRow = lab->H - 1;
#ifdef _OPENMP
                #pragma omp parallel for schedule(dynamic, 16) if (multiThread)
#endif
                for (int row = 0; row < lab->H; ++row) {
                    float* const out = layer[row];
                    for (int col = 0; col < lab->W; ++col) {
                        out[col] = 0.5f * (core[0] * coreRows[row][col] + skirt[0] * skirtRows[row][col]) - out[col];
                    }
                    for (int n = 1; n <= skirtRadius; ++n) {
                        const float* const above = skirtRows[std::max(row - n, 0)];
                        const float* const below = skirtRows[std::min(row + n, lastRow)];
                        const float weight = 0.5f * skirt[n];
                        for (int col = 0; col < lab->W; ++col) {
                            out[col] += weight * (above[col] + below[col]);
                        }
                    }
                    for (int n = 1; n <= coreRadius; ++n) {
                        const float* const above = coreRows[std::max(row - n, 0)];
                        const float* const below = coreRows[std::min(row + n, lastRow)];
                        const float weight = 0.5f * core[n];
                        for (int col = 0; col < lab->W; ++col) {
                            out[col] += weight * (above[col] + below[col]);
                        }
                    }
                }
            }
            if (std::getenv("STEEP_FILMLAB_LIGHTS_TRACE")) {
                std::fprintf(stderr, "[filmlab-sharpness] %.1f px/mm; 50%% at %.0f / %.0f / %.0f cycles/mm (R/G/B layers); core sigma %.2f / %.2f / %.2f px\n",
                             pixelsPerMM, f50[0] * filmoptics::emulsionSharpnessScale(fp.filmSharpness),
                             f50[1] * filmoptics::emulsionSharpnessScale(fp.filmSharpness),
                             f50[2] * filmoptics::emulsionSharpnessScale(fp.filmSharpness), sigma[0], sigma[1], sigma[2]);
            }
        }
    }

    // The softened scene luminance's difference from the unsoftened one: the
    // development effects below act on the image the emulsion recorded.
    const auto softenedLuma = [&layerSoften, softenLayers](int row, int col) {
        return softenLayers
            ? 0.272229f * layerSoften[0][row][col] + 0.674082f * layerSoften[1][row][col] + 0.053689f * layerSoften[2][row][col]
            : 0.f;
    };

    // V4 adjacency: the lateral half of the DIR coupler story. The blurred
    // inhibitor field is built from the same pre-halation scene luminance the
    // main loop reads, so local-minus-blurred is an unbiased edge signal.
    array2D<float> adjacencyBlur;
    float adjacencyGain = 0.f;

    if (stopsIndexed && adjacencyStrength > 0.002f && lab->W > 4 && lab->H > 4) {
        const float frameShortMM = fp.format == "120" ? 56.f
            : fp.format == "large" ? 95.f : 24.f;
        const float sigmaPixels = V4_ADJACENCY_MM * (fullShort / frameShortMM) / scale;

        // Below half a pixel the inhibitors diffuse inside one pixel's own
        // footprint and there is nothing to resolve - which is also why the
        // effect fades out of a zoomed-out preview, exactly like grain.
        if (sigmaPixels >= 0.5f) {
            adjacencyGain = adjacencyStrength * V4_ADJACENCY_GAIN
                * std::max(curves.maxDensity - curves.baseFog, 1e-5f);
            array2D<float> adjacencySource(lab->W, lab->H);
            adjacencyBlur(lab->W, lab->H, ARRAY2D_CLEAR_DATA);

#ifdef _OPENMP
            #pragma omp parallel if (multiThread)
#endif
            {
                FilmLabSceneRow scene(lab->W);
                std::vector<float> luma(lab->W + 3, 0.f);
#ifdef _OPENMP
                #pragma omp for schedule(dynamic, 16)
#endif
                for (int row = 0; row < lab->H; ++row) {
                    if (sceneLuma) {
                        std::copy_n(sceneLuma[row], lab->W, luma.begin());
                    } else {
                        if (sceneMode) {
                            sceneFetch.fetchRow(row, scene, false, false);
                        } else {
                            toCanonicalRow(lab, row, inverse, scene[0], scene[1], scene[2]);
                        }
                        const float* const red = scene[FilmLabSceneRow::R];
                        const float* const green = scene[FilmLabSceneRow::G];
                        const float* const blue = scene[FilmLabSceneRow::B];
                        for (int col = 0; col < lab->W; ++col) {
                            luma[col] = luminance(red[col], green[col], blue[col]);
                        }
                    }
                    for (int col = 0; col < lab->W; ++col) {
                        luma[col] = std::max(luma[col] + softenedLuma(row, col), 0.f);
                    }
                    for (int col = 0; col < lab->W; col += 4) {
                        float signal[4];
                        v4AdjacencySignal(curves, Float4::load(&luma[col])).store(signal);
                        std::copy_n(signal, std::min(4, lab->W - col), adjacencySource[row] + col);
                    }
                }
            }
            sceneLuma.free();

            const int radius = LIM(static_cast<int>(sigmaPixels * 1.7f + 0.5f), 1, 6);
            boxblur(static_cast<float**>(adjacencySource), static_cast<float**>(adjacencyBlur), radius, lab->W, lab->H, multiThread);
        }
    }

    // Grain is deliberately NOT applied by the film stage any more: it is
    // the standalone Grain tool's job (Effects > Grain), so the two never
    // stack and the user has one place to control texture.
    const float coupling = LIM(stock.coupling * (1.f + fp.layerCoupling / 120.f), 0.f, 0.58f);
    // V4 grows its colour separation physically - interimage couplers and
    // dye absorptions read through the print - so the stock table's legacy
    // saturation scalar hands most of its excess back. This is the Phase 5
    // direction: colour from the machinery, not from a multiplier.
    // ... except for reversal: its spectral viewing stage runs the other
    // way (unmasked dyes temper colour), so its scalar stays as tuned.
    const float stockSaturation = (stopsIndexed && stockRecord.stockClass != StockClass::Reversal)
        ? 1.f + (stockRecord.saturation - 1.f) * 0.35f
        : stockRecord.saturation;
    const float saturation = LIM(
        stockSaturation * process.saturation * output.saturation * (1.f + fp.saturation / 160.f),
        0.f,
        1.72f);
    const float vibrance = LIM(fp.vibrance / 100.f, -1.f, 1.f);
    const float warmth = stockRecord.warmth + output.warmth + fp.warmth / 430.f;
    const float tint = stockRecord.tint + fp.tint / 520.f;
    const float skinProtection = LIM(fp.skinProtection / 100.f, 0.f, 1.f);
    const bool colorBalanceActive = std::fabs(warmth) > 0.0001f || std::fabs(tint) > 0.0001f;
    const float colorBalance[3] = {
        std::exp2(warmth + tint * 0.32f),
        std::exp2(-tint * 0.28f),
        std::exp2(-warmth + tint * 0.15f)
    };
    // The stock brings a grade of its own and the sliders trim it, which is
    // how every other dial in this model already behaves. V4 only: a V3 edit
    // renders as it always did.
    const FilmLabZoneGrade zone = stopsIndexed ? makeZoneGrade(fp.preset) : FilmLabZoneGrade();
    const float shadowStrength = zone.shadowTint + fp.shadowTint / 520.f;
    const float midStrength = zone.midTint + fp.midTint / 520.f;
    const float highlightStrength = zone.highlightTint + fp.highlightTint / 520.f;

    // The stock's hue stands until the user moves that slider off the value
    // the panel opens at; then it is theirs. A stock with no tint of its own
    // has no opinion about hue either, so the slider wins by default there.
    const float shadowHueDeg = (zone.shadowTint > 0.f && fp.shadowHue == 220)
                               ? zone.shadowHue : static_cast<float>(fp.shadowHue);
    const float highlightHueDeg = (zone.highlightTint > 0.f && fp.highlightHue == 40)
                                  ? zone.highlightHue : static_cast<float>(fp.highlightHue);

    const bool zoneTintActive = std::fabs(shadowStrength) > 0.0001f
                                || std::fabs(midStrength) > 0.0001f
                                || std::fabs(highlightStrength) > 0.0001f;
    float shadowVector[3];
    float midVector[3];
    float highlightVector[3];
    hueVector(shadowHueDeg, shadowVector[0], shadowVector[1], shadowVector[2]);
    const float midHueDeg = (zone.midTint > 0.f && fp.midHue == 35)
                            ? zone.midHue : static_cast<float>(fp.midHue);
    hueVector(midHueDeg, midVector[0], midVector[1], midVector[2]);
    hueVector(highlightHueDeg, highlightVector[0], highlightVector[1], highlightVector[2]);
    const bool outputMatrixActive = fp.output != "scan";
    const bool saturationActive = std::fabs(saturation - 1.f) > 0.0001f;
    const float printGain = std::exp2(LIM(static_cast<float>(fp.printExposure), -2.f, 2.f));
    const bool finalPrintShoulder = materialModel && stockRecord.stockClass != StockClass::Custom;
    const bool monochromeOutput = stockRecord.stockClass == StockClass::Monochrome || processName == "bw";
    if (context.superseded && context.superseded()) {
        return;
    }

    const float couplerStrength = coupling * v4CouplerClassGain(stockRecord.stockClass);
    const float adjacencyInverseRange = 1.f / std::max(curves.maxDensity - curves.baseFog, 1e-5f);
    const FilmLabCouplers couplers(couplerStrength, curves.baseFog, curves.maxDensity);
    const Matrix4 outputMatrix(output.matrix.data());
    const Matrix4 toDisplay(displayMatrix);
    const Matrix4 fromDisplay(displayToCanonical);
    const float (*const uniform)[3] = optics ? optics->haloUniform : nullptr;
    const Matrix4 uniformHalo = uniform ? Matrix4(std::array<float, 9>{{uniform[0][0], uniform[1][0], uniform[2][0],
                                                                       uniform[0][1], uniform[1][1], uniform[2][1],
                                                                       uniform[0][2], uniform[1][2], uniform[2][2]}}.data())
        : Matrix4();
    float labMatrix[3][3];
    for (int col = 0; col < 3; ++col) {
        labMatrix[0][col] = matrix[0][col] / Color::D50x;
        labMatrix[1][col] = matrix[1][col];
        labMatrix[2][col] = matrix[2][col] / Color::D50z;
    }
    // Where each pixel sits on the reduced optical planes.
    const bool resample = optics && halationReduction > 1;
    std::vector<int> planeColumn(resample ? lab->W : 0);
    std::vector<float> planeFraction(planeColumn.size());
    for (size_t col = 0; col < planeColumn.size(); ++col) {
        const float x = LIM((col + 0.5f) / halationReduction - 0.5f, 0.f, static_cast<float>(halationWidth - 1));
        planeColumn[col] = static_cast<int>(x);
        planeFraction[col] = x - planeColumn[col];
    }

    struct PrintScratch {
        PrintScratch(int width, int planeWidth) :
            scene(width),
            print(static_cast<size_t>(width) * 3),
            halo(static_cast<size_t>(planeWidth) * 4),
            bloom(static_cast<size_t>(planeWidth) * 4)
        {
        }
        FilmLabSceneRow scene;
        std::vector<float> print;
        std::vector<float> halo;  // this row's, layers interleaved, one column to spare
        std::vector<float> bloom;
    };

    const auto printRow = [&](int row, PrintScratch& scratch) {
        FilmLabSceneRow& scene = scratch.scene;
        if (sceneMode) {
            // The Lab colours stay display-referred: they are the blend base
            // for strength < 100 and the skin-protection reference, i.e.
            // what the user sees with the film stage switched off.
            sceneFetch.fetchRow(row, scene, true, false);
        } else {
            toCanonicalRow(lab, row, inverse, scene[FilmLabSceneRow::LAB_R], scene[FilmLabSceneRow::LAB_G],
                           scene[FilmLabSceneRow::LAB_B]);
        }
        const int lightPlane = sceneMode ? FilmLabSceneRow::R : FilmLabSceneRow::LAB_R;
        const float* const lightR = scene[lightPlane];
        const float* const lightG = scene[lightPlane + 1];
        const float* const lightB = scene[lightPlane + 2];
        const float* const labR = scene[FilmLabSceneRow::LAB_R];
        const float* const labG = scene[FilmLabSceneRow::LAB_G];
        const float* const labB = scene[FilmLabSceneRow::LAB_B];
        const float* const gainR = scene[FilmLabSceneRow::GAIN_R];
        const float* const gainG = scene[FilmLabSceneRow::GAIN_G];
        const float* const gainB = scene[FilmLabSceneRow::GAIN_B];
        float* const printR = scratch.print.data();
        float* const printG = printR + lab->W;
        float* const printB = printG + lab->W;

        if (resample) {
            const float y = LIM((row + 0.5f) / halationReduction - 0.5f, 0.f, static_cast<float>(halationHeight - 1));
            const int y0 = static_cast<int>(y);
            const int y1 = std::min(y0 + 1, halationHeight - 1);
            const float fy = y - y0;
            for (int c = 0; c < 3; ++c) {
                const float* const halo0 = optics->halo[c][y0];
                const float* const halo1 = optics->halo[c][y1];
                const float* const bloom0 = optics->bloom[c][y0];
                const float* const bloom1 = optics->bloom[c][y1];
                for (int x = 0; x < halationWidth; ++x) {
                    scratch.halo[x * 4 + c] = halo0[x] + fy * (halo1[x] - halo0[x]);
                    scratch.bloom[x * 4 + c] = bloom0[x] + fy * (bloom1[x] - bloom0[x]);
                }
            }
            for (int c = 0; c < 4; ++c) {
                scratch.halo[halationWidth * 4 + c] = scratch.halo[(halationWidth - 1) * 4 + c];
                scratch.bloom[halationWidth * 4 + c] = scratch.bloom[(halationWidth - 1) * 4 + c];
            }
        }

        const Float4 zero;
        for (int col = 0; col < lab->W; ++col) {
            const float sourceR = labR[col];
            const float sourceG = labG[col];
            const float sourceB = labB[col];
            float r = lightR[col];
            float g = lightG[col];
            float b = lightB[col];

            // Must match what the adjacency pre-pass stored: scene
            // luminance before halation is added.
            float adjacencySourceLuma = 0.f;
            if (adjacencyBlur) {
                adjacencySourceLuma = std::max(luminance(r, g, b) + softenedLuma(row, col), 0.f);
            }

            Float4 light(r, g, b, 0.f);
            if (optics) {
                const float weight = sourceWeight(std::max(r, std::max(g, b)));
                Float4 halo;
                Float4 scattered;
                // At preview scale the optical planes already match the
                // image grid; there is nothing to interpolate.
                if (resample) {
                    const size_t at = static_cast<size_t>(planeColumn[col]) * 4;
                    const Float4 along(planeFraction[col]);
                    halo = Float4::mix(Float4::load(&scratch.halo[at]), Float4::load(&scratch.halo[at + 4]), along);
                    scattered = Float4::mix(Float4::load(&scratch.bloom[at]), Float4::load(&scratch.bloom[at + 4]), along);
                } else {
                    halo = Float4(optics->halo[0][row][col], optics->halo[1][row][col], optics->halo[2][row][col], 0.f);
                    scattered = Float4(optics->bloom[0][row][col], optics->bloom[1][row][col], optics->bloom[2][row][col], 0.f);
                }
                // Less this pixel's own share of the halo source, as the
                // reduced plane was built.
                const Float4 reflected = halo - uniformHalo * (max(light, zero) * Float4(weight));
                light = max(zero, light * Float4(1.f - bloomFraction * weight)
                    + Float4(bloomFraction) * scattered + reflected);
            } else if (halationInner) {
                const float lowX = (col + 0.5f) / halationReduction - 0.5f;
                const float lowY = (row + 0.5f) / halationReduction - 0.5f;
                const float halationEnergy = sampleV3Plane(halationInner, halationWidth, halationHeight, lowX, lowY);
                const float neutralBloom = sampleV3Plane(halationOuter, halationWidth, halationHeight, lowX, lowY);
                light = light + Float4(halationEnergy * stock.halationColor[0] * halationWarmth + neutralBloom,
                                       halationEnergy * stock.halationColor[1] + neutralBloom,
                                       halationEnergy * stock.halationColor[2] / halationWarmth + neutralBloom, 0.f);
            }

            Float4 layerExposure = max(light, zero);
            if (stockRecord.stockClass != StockClass::Custom) {
                const Float4 lit = layerExposure;
                layerExposure = spectralMatrix * lit;
                if (spectralResponse.active) {
                    float rgb[4];
                    lit.store(rgb);
                    layerExposure = spectralResponse.apply(rgb[0], rgb[1], rgb[2], layerExposure);
                }
            }
            if (softenLayers) {
                layerExposure = max(zero, layerExposure + Float4(layerSoften[0][row][col], layerSoften[1][row][col],
                                                                 layerSoften[2][row][col], 0.f));
            }
            // The adjacency signal's density comes along in the spare lane.
            Float4 density = curves.sampleDensity(layerExposure + Float4(0.f, 0.f, 0.f, adjacencySourceLuma));
            float adjacencyDensity = 0.f;
            if (adjacencyBlur) {
                float lanes[4];
                density.store(lanes);
                adjacencyDensity = lanes[3];
            }
            if (stopsIndexed) {
                if (couplers.active && stockRecord.stockClass != StockClass::Monochrome) {
                    density = couplers.apply(density);
                }
            } else {
                float lanes[4];
                density.store(lanes);
                applyV3DensityCoupling(lanes, stockRecord.stockClass, coupling, curves.baseFog, curves.maxDensity);
                density = Float4::load(lanes);
            }

            if (adjacencyBlur) {
                // Interimage inhibitors also diffuse laterally: a region
                // denser than its ~14um neighbourhood developed against less
                // inhibition than the blurred average says it should have,
                // so its density rises, and a thinner neighbour falls. That
                // is film's real edge effect - the acutance the V3 model
                // faked with an unsharp mask on L.
                const float local = v4LangmuirInhibitor(adjacencyDensity, curves.baseFog, adjacencyInverseRange);
                const float diff = local - adjacencyBlur[row][col];
                const float compressed = diff / (1.f + std::fabs(diff) / V4_ADJACENCY_KNEE);
                density = Float4::clamp(density + Float4(adjacencyGain * compressed),
                                        Float4(curves.baseFog), Float4(curves.maxDensity));
            }

            Float4 print = curves.sampleOutput(density);
            if (printLUT.active) {
                print = print * printLUT.sample(density);
            }
            if (outputMatrixActive) {
                print = outputMatrix * print;
            }

            float lanes[4];
            print.store(lanes);
            r = lanes[0];
            g = lanes[1];
            b = lanes[2];

            if (monochromeOutput) {
                const float mono = 0.272229f * r + 0.674082f * g + 0.053689f * b;

                if (stopsIndexed) {
                    // Silver-print image tone: a warmtone paper's fine
                    // silver warms the mid-dark densities, while paper-base
                    // highlights and the deepest blacks stay neutral.
                    const float tone = LIM(mono, 0.f, 1.f);
                    const float warm = 0.016f
                        * smoothStep(0.02f, 0.22f, tone)
                        * (1.f - smoothStep(0.45f, 0.95f, tone));
                    r = mono * (1.f + warm);
                    g = mono;
                    b = mono * (1.f - 1.35f * warm);
                } else {
                    r = mono * 1.004f;
                    g = mono;
                    b = mono * 0.993f;
                }
            } else {
                if (saturationActive) {
                    applySaturation(r, g, b, saturation);
                }
                applyVibrance(r, g, b, vibrance);
            }
            if (colorBalanceActive) {
                applyV3ColorBalance(r, g, b, colorBalance);
            }
            if (zoneTintActive) {
                applyV3ZoneTint(r, g, b, shadowVector, midVector, highlightVector,
                                shadowStrength, midStrength, highlightStrength);
            }
            applyV3SkinProtection(sourceR, sourceG, sourceB, r, g, b, skinProtection);

            // Grade the print: the user's tone curve and display-domain
            // colour edits act on the film's output, so an S-curve deepens
            // the rendered shadows exactly as dialled instead of being
            // silently discarded with the clipped input.
            if (sceneMode) {
                r *= gainR[col];
                g *= gainG[col];
                b *= gainB[col];
            }

            if (materialModel) {
                r *= printGain;
                g *= printGain;
                b *= printGain;
                // Apply the display shoulder after grading/print exposure.
                // Chroma must approach the display white point smoothly, not
                // preserve a saturated dye plateau at arbitrarily high light.
                if (finalPrintShoulder) {
                    (toDisplay * Float4(r, g, b, 0.f)).store(lanes);
                    filmoptics::mapPrintHighlights(lanes[0], lanes[1], lanes[2], fp.modelVersion >= 6);
                    (fromDisplay * Float4(lanes[0], lanes[1], lanes[2], 0.f)).store(lanes);
                    r = lanes[0];
                    g = lanes[1];
                    b = lanes[2];
                }
                const float y = luminance(r, g, b);
                if (!finalPrintShoulder && y > 0.0001f && y < 0.9999f) {
                    const float peak = std::max(r, std::max(g, b));
                    const float low = std::min(r, std::min(g, b));
                    const float extent = std::max((peak - y) / (1.f - y), (y - low) / y);
                    if (extent > 0.85f) {
                        const float compressed = 0.85f + 0.15f * (1.f - std::exp(-(extent - 0.85f) / 0.15f));
                        const float chromaScale = compressed / extent;
                        r = y + (r - y) * chromaScale;
                        g = y + (g - y) * chromaScale;
                        b = y + (b - y) * chromaScale;
                    }
                }
            }
            r = std::max(sourceR + (r - sourceR) * strength, 0.f);
            g = std::max(sourceG + (g - sourceG) * strength, 0.f);
            b = std::max(sourceB + (b - sourceB) * strength, 0.f);
            printR[col] = LIM(r, 0.f, V3_MAX_INPUT) * MAXVALF;
            printG[col] = LIM(g, 0.f, V3_MAX_INPUT) * MAXVALF;
            printB[col] = LIM(b, 0.f, V3_MAX_INPUT) * MAXVALF;
        }
        Color::RGB2Lab(printR, printG, printB, lab->L[row], lab->a[row], lab->b[row], labMatrix, lab->W);
    };

    // Poll on the coordinator thread only. A partial print is discarded by
    // the crop owner. Normal renders and exports use one parallel region.
    const int rowsPerBand = context.superseded ? 192 : std::max(lab->H, 1);
    for (int first = 0; first < lab->H; first += rowsPerBand) {
        if (context.superseded && context.superseded()) {
            return;
        }
        const int last = std::min(first + rowsPerBand, lab->H);
#ifdef _OPENMP
        #pragma omp parallel if (multiThread)
#endif
        {
            PrintScratch scratch(lab->W, resample ? halationWidth + 1 : 0);
#ifdef _OPENMP
            #pragma omp for schedule(dynamic, 16)
#endif
            for (int row = first; row < last; ++row) {
                printRow(row, scratch);
            }
        }
    }

    halationSource.free();
    halationInner.free();
    halationOuter.free();

    float detailGain = LIM(
        stock.acutance - output.softness - fp.outputSoftness / 150.f,
        -0.72f,
        0.58f) * strength * characterScale;

    // V4 sharpens through the diffused-inhibitor adjacency effect in the
    // density domain instead; only the softening direction of this block
    // (a print's diffusion, outputSoftness < 0 territory) still applies.
    if (stopsIndexed) {
        detailGain = std::min(detailGain, 0.f);
    }

    if (std::fabs(detailGain) > 0.002f && lab->W > 2 && lab->H > 2) {
        array2D<float> blurredL(lab->W, lab->H, ARRAY2D_CLEAR_DATA);
        const int radius = LIM(static_cast<int>((1.25f + std::max(detailGain * -2.f, 0.f)) / scale + 0.5f), 1, 3);
        boxblur(lab->L, static_cast<float**>(blurredL), radius, lab->W, lab->H, multiThread);
#ifdef _OPENMP
        #pragma omp parallel for schedule(dynamic, 16) if (multiThread)
#endif
        for (int row = 0; row < lab->H; ++row) {
            for (int col = 0; col < lab->W; ++col) {
                const float detail = LIM(lab->L[row][col] - blurredL[row][col], -3200.f, 3200.f);
                lab->L[row][col] = LIM(lab->L[row][col] + detail * detailGain, 0.f, MAXVALF);
            }
        }
    }
}

// A drag at fit zoom can spend more time evaluating film density and print
// response per pixel than in the optical convolution. Evaluate the change
// on a smaller grid, then apply that change to the original detailed image.
// The coordinator always owes a full pass after using this path.
bool filmDragPreview(LabImage& lab, const procparams::FilmPresetsParams& fp,
                     const FilmLabContext& context, bool multiThread,
                     const float (*matrix)[3], bool clampOOG, float tapWhite)
{
    if (!context.interactive || context.oneShot || context.scale < 2 || fp.modelVersion < 5
        || !matrix || !context.sceneTap || !context.rgbSnapshot || lab.W < 64 || lab.H < 64
        || context.sceneTap->getWidth() != lab.W || context.sceneTap->getHeight() != lab.H
        || context.rgbSnapshot->W != lab.W || context.rgbSnapshot->H != lab.H
        || static_cast<size_t>(lab.W) * lab.H < 160000 || std::getenv("STEEP_FULL_FILM_DRAG")) {
        return false;
    }

    // A chroma correction interpolated across a sharp colour edge would
    // leak the source colours into a monochrome print.
    if (fp.process == "bw" || findStock(fp.preset).stockClass == StockClass::Monochrome) {
        return false;
    }

    // Keep the navigator and detail pass within one input interval where
    // possible. Cap spatial reduction to retain small lights and texture.
    const size_t pixels = static_cast<size_t>(lab.W) * lab.H;
    const int step = pixels >= 2600000 ? 4 : pixels >= 1250000 ? 3 : 2;
    const int w = (lab.W + step - 1) / step;
    const int h = (lab.H + step - 1) / step;
    LabImage base(w, h), snapshot(w, h);
    Imagefloat tap(w, h);
    const auto& scene = *context.sceneTap;
    const auto& rgb = *context.rgbSnapshot;
#ifdef _OPENMP
    #pragma omp parallel for schedule(static) if (multiThread)
#endif
    for (int y = 0; y < h; ++y) {
        const int endY = std::min(lab.H, (y + 1) * step);
        for (int x = 0; x < w; ++x) {
            const int endX = std::min(lab.W, (x + 1) * step);
            // Average the *linear* source, never point-sample highlights.
            // Partial cells at right and bottom get their actual area.
            float l = 0, a = 0, b = 0, sl = 0, sa = 0, sb = 0, r = 0, g = 0, blue = 0;
            for (int j = y * step; j < endY; ++j) {
                for (int i = x * step; i < endX; ++i) {
                    l += lab.L[j][i]; a += lab.a[j][i]; b += lab.b[j][i];
                    sl += rgb.L[j][i]; sa += rgb.a[j][i]; sb += rgb.b[j][i];
                    r += scene.r.ptrs[j][i]; g += scene.g.ptrs[j][i]; blue += scene.b.ptrs[j][i];
                }
            }
            const float inv = 1.f / ((endY - y * step) * (endX - x * step));
            base.L[y][x] = l * inv; base.a[y][x] = a * inv; base.b[y][x] = b * inv;
            snapshot.L[y][x] = sl * inv; snapshot.a[y][x] = sa * inv; snapshot.b[y][x] = sb * inv;
            tap.r.ptrs[y][x] = r * inv; tap.g.ptrs[y][x] = g * inv; tap.b.ptrs[y][x] = blue * inv;
        }
    }

    LabImage graded(base, true);
    auto reduced = context;
    reduced.scale *= step;
    reduced.samplingScale = (context.samplingScale > 0 ? context.samplingScale : context.scale) * step;
    reduced.sceneTap = &tap;
    reduced.rgbSnapshot = &snapshot;
    reduced.interactive = false; // already reduced, do not halve the optical planes again
    filmPresetsV3(&graded, fp, reduced, multiThread, matrix, clampOOG, tapWhite);
    const auto remapStart = edittrace::enabled() ? edittrace::nowUs() : 0;
    const bool vectorize = !std::getenv("STEEP_SCALAR_FILM_DRAG");

#ifdef _OPENMP
    #pragma omp parallel for schedule(static) if (multiThread)
#endif
    for (int y = 0; y < h; ++y) {
        // The same correction is used by every pixel touching this cell.
        for (int x = 0; x < w; ++x) {
            graded.L[y][x] -= base.L[y][x];
            graded.a[y][x] -= base.a[y][x];
            graded.b[y][x] -= base.b[y][x];
        }
    }
#ifdef _OPENMP
    #pragma omp parallel for schedule(static) if (multiThread)
#endif
    for (int y = 0; y < lab.H; ++y) {
        filmremap::applyRow(lab, base, graded, y, step, vectorize);
    }
    if (edittrace::enabled()) edittrace::logf("[filmDrag] step=%d remap=%.2fms",
        step, (edittrace::nowUs() - remapStart) / 1000.);
    context.reducedOptics = true;
    return true;
}

} // namespace

// The Grain tool asks what kind of film it is imitating. Film Lab answers
// from its stock table: speed sets how large the grains are relative to the
// ISO slider, the stock class and its grainColor/grainClumping profile set
// how much of the texture is colour and how clumped it is, a reversal stock
// moves the granularity peak into the shadows, and the stock's own
// graininess for its speed scales the amount. Off, custom and model 1
// (which carries its own grain stage) leave the generic negative character.
GrainCharacter filmGrainCharacter(const procparams::FilmPresetsParams& fp)
{
    GrainCharacter character;

    if (!fp.enabled || fp.strength <= 0 || fp.modelVersion < 2) {
        return character;
    }

    const FilmLabStock& stock = findStock(fp.preset);

    if (stock.stockClass == StockClass::Custom) {
        return character;
    }

    const FilmLabV3Profile profile = makeV3Profile(stock);
    const Glib::ustring processName = fp.process == "auto" ? defaultProcess(stock.stockClass) : fp.process;
    const FilmLabV3Process process = makeV3Process(processName);
    const bool silver = stock.stockClass == StockClass::Monochrome || processName == "bw";

    character.sizeMul = LIM(std::pow(stock.speed / 400.f, 0.2f), 0.8f, 1.25f)
                        * LIM(1.f + fp.grainSize / 200.f, 0.5f, 1.5f);
    character.clumping = LIM(0.2f + profile.grainClumping * 1.1f + fp.grainClumping / 200.f, 0.f, 1.f);
    character.mono = silver;
    character.chroma = silver ? 0.f
                       : LIM(profile.grainColor / 0.16f, 0.f, 2.f) * LIM(1.f + fp.grainColor / 100.f, 0.f, 2.f);
    character.densityPeak = stock.stockClass == StockClass::Reversal ? 0.34f : 0.62f;
    character.gain = LIM((1.f + stock.grain * 0.6f) * process.grain, 0.4f, 2.f);
    return character;
}

std::uint32_t ImProcFunctions::filmLabSeed(const Glib::ustring& filename)
{
    std::uint32_t hash = 2166136261u;
    const std::string bytes = filename.raw();
    for (const unsigned char value : bytes) {
        hash ^= value;
        hash *= 16777619u;
    }
    return hash ? hash : 1u;
}

void ImProcFunctions::filmPresets(
    LabImage* lab,
    const procparams::FilmPresetsParams& fp,
    const FilmLabContext& context)
{
    if (!lab || !fp.enabled || fp.strength <= 0) {
        return;
    }

    if (fp.modelVersion < 2) {
        filmPresetsV1(lab, fp);
        return;
    }

    if (fp.modelVersion >= 3) {
        // The tap is captured in the user's working profile at rgbProc's
        // 0..65535 scale; fold profile -> XYZ -> AP1 and the normalisation
        // into one matrix so scene mode costs one multiply per channel.
        float tapToCanonical[3][3];
        bool haveTapMatrix = false;

        if (fp.modelVersion >= 4 && context.sceneTap && context.rgbSnapshot) {
            const TMatrix workingMatrix = ICCStore::getInstance()->workingSpaceMatrix(params->icm.workingProfile);
            const TMatrix canonicalInverse = ICCStore::getInstance()->workingSpaceInverseMatrix("ACESp1");

            for (int row = 0; row < 3; ++row) {
                for (int col = 0; col < 3; ++col) {
                    double sum = 0.0;
                    for (int k = 0; k < 3; ++k) {
                        sum += canonicalInverse[row][k] * workingMatrix[k][col];
                    }
                    tapToCanonical[row][col] = static_cast<float>(sum) / MAXVALF;
                }
            }

            haveTapMatrix = true;
        }

        const auto matrix = haveTapMatrix ? tapToCanonical : nullptr;
        if (!filmDragPreview(*lab, fp, context, multiThread, matrix, params->toneCurve.clampOOG, filmTapWhite)) {
            filmPresetsV3(lab, fp, context, multiThread, matrix, params->toneCurve.clampOOG, filmTapWhite);
        }
        return;
    }

    const FilmLabStock& stock = findStock(fp.preset);
    const Glib::ustring process = fp.process == "auto" ? defaultProcess(stock.stockClass) : fp.process;

    float processContrast = 1.f;
    float processToe = 0.f;
    float processShoulder = 0.f;
    float processSaturation = 1.f;

    if (process == "e6") {
        processContrast = 1.10f;
        processToe = -0.05f;
        processShoulder = -0.08f;
        processSaturation = 1.10f;
    } else if (process == "ecn2") {
        processContrast = 0.92f;
        processShoulder = 0.16f;
        processSaturation = 0.92f;
    } else if (process == "bw") {
        processContrast = 1.05f;
        processToe = 0.08f;
        processSaturation = 0.f;
    }

    float outputContrast = 1.f;
    float outputSaturation = 1.f;
    float outputWarmth = 0.f;
    float outputShoulder = 0.f;
    if (fp.output == "ra4") {
        outputContrast = 1.06f;
        outputSaturation = 1.04f;
        outputWarmth = 0.025f;
    } else if (fp.output == "projection") {
        outputContrast = 1.10f;
        outputSaturation = 1.08f;
        outputShoulder = -0.04f;
    } else if (fp.output == "cinema") {
        outputContrast = 1.04f;
        outputSaturation = 0.96f;
        outputWarmth = 0.018f;
        outputShoulder = 0.08f;
    }

    const float pushPull = LIM(static_cast<float>(fp.pushPull), -2.f, 3.f);
    const float exposure = LIM(static_cast<float>(fp.exposure), -4.f, 4.f) - pushPull * 0.33f;
    const float contrast = LIM(
        stock.contrast * processContrast * outputContrast
        * (1.f + pushPull * 0.075f)
        * (1.f + fp.contrast / 250.f),
        0.55f,
        1.65f);
    const float toe = LIM(stock.toe + processToe - pushPull * 0.025f + fp.fade / 260.f, 0.f, 0.85f);
    const float shoulder = LIM(stock.shoulder + processShoulder + outputShoulder + fp.rolloff / 220.f, 0.f, 1.1f);
    const float saturation = LIM(
        stock.saturation * processSaturation * outputSaturation * (1.f + fp.saturation / 150.f),
        0.f,
        1.75f);
    const float warmth = stock.warmth + outputWarmth + fp.warmth / 420.f;
    const float tint = stock.tint + fp.tint / 500.f;
    const float strength = LIM(fp.strength / 100.f, 0.f, 1.f);
    const float characterScale = filmCharacterScale(strength);
    const float halation = LIM((stock.halation + fp.halation / 180.f) * characterScale, 0.f, 0.82f);
    const float vibrance = LIM(fp.vibrance / 100.f, -1.f, 1.f);
    const float acutance = LIM(stock.acutance, 0.f, 0.42f);

    const float channelBaselineExposure[3] = {
        stock.redBias + fp.redShift / 500.f,
        stock.greenBias + fp.greenShift / 500.f,
        stock.blueBias + fp.blueShift / 500.f
    };
    const float channelExposure[3] = {
        exposure + channelBaselineExposure[0],
        exposure + channelBaselineExposure[1],
        exposure + channelBaselineExposure[2]
    };
    float blackResponse[3];
    float middleResponse[3];
    for (int channel = 0; channel < 3; ++channel) {
        blackResponse[channel] = filmResponse(0.f, channelExposure[channel], contrast, toe, shoulder);
        middleResponse[channel] = filmResponse(0.18f, channelBaselineExposure[channel], contrast, toe, shoulder);
    }

    // AP1 is a fixed, scene-linear processing space. This makes a Film Lab
    // recipe independent of the user's selected working profile.
    const TMatrix canonicalMatrix = ICCStore::getInstance()->workingSpaceMatrix("ACESp1");
    const TMatrix canonicalInverse = ICCStore::getInstance()->workingSpaceInverseMatrix("ACESp1");
    float matrix[3][3];
    float inverse[3][3];
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            matrix[row][col] = static_cast<float>(canonicalMatrix[row][col]);
            inverse[row][col] = static_cast<float>(canonicalInverse[row][col]);
        }
    }

    array2D<float> halationSource;
    array2D<float> halationInner;
    array2D<float> halationOuter;
    int halationReduction = 1;
    int halationWidth = 0;
    int halationHeight = 0;
    if (halation > 0.001f) {
        const int previewScale = std::max(context.scale, 1);
        halationReduction = previewScale <= 1 ? 4 : (previewScale <= 2 ? 2 : 1);
        halationWidth = std::max(1, (lab->W + halationReduction - 1) / halationReduction);
        halationHeight = std::max(1, (lab->H + halationReduction - 1) / halationReduction);
        halationSource(halationWidth, halationHeight, ARRAY2D_CLEAR_DATA);
        halationInner(halationWidth, halationHeight, ARRAY2D_CLEAR_DATA);
        halationOuter(halationWidth, halationHeight, ARRAY2D_CLEAR_DATA);

#ifdef _OPENMP
        #pragma omp parallel for schedule(dynamic, 16) if (multiThread)
#endif
        for (int row = 0; row < halationHeight; ++row) {
            for (int col = 0; col < halationWidth; ++col) {
                const int sourceRow = std::min(row * halationReduction + halationReduction / 2, lab->H - 1);
                const int sourceCol = std::min(col * halationReduction + halationReduction / 2, lab->W - 1);
                float r;
                float g;
                float b;
                toCanonical(lab, sourceRow, sourceCol, inverse, r, g, b);
                const float y = luminance(r, g, b);
                const float peak = std::max(r, std::max(g, b));
                halationSource[row][col] = halationHighlightSourceV2(y, peak, 1.9f);
            }
        }

        const int fullShort = std::max(1, std::min(
            context.fullWidth > 0 ? context.fullWidth : lab->W * previewScale,
            context.fullHeight > 0 ? context.fullHeight : lab->H * previewScale));
        const float baseRadius = fullShort * (0.00085f + halation * 0.0013f);
        const int innerRadius = LIM(
            static_cast<int>(baseRadius / (previewScale * halationReduction) + 0.5f),
            1,
            40);
        const int outerRadius = LIM(
            static_cast<int>(baseRadius * 3.4f / (previewScale * halationReduction) + 0.5f),
            innerRadius + 1,
            96);
        boxblur(static_cast<float**>(halationSource), static_cast<float**>(halationInner), innerRadius, halationWidth, halationHeight, multiThread);
        boxblur(static_cast<float**>(halationSource), static_cast<float**>(halationOuter), outerRadius, halationWidth, halationHeight, multiThread);

#ifdef _OPENMP
        #pragma omp parallel for schedule(dynamic, 16) if (multiThread)
#endif
        for (int row = 0; row < halationHeight; ++row) {
            for (int col = 0; col < halationWidth; ++col) {
                const float source = halationSource[row][col];
                halationInner[row][col] = std::max(halationInner[row][col] - source * 0.42f, 0.f) * halation;
                halationOuter[row][col] = std::max(halationOuter[row][col] - source * 0.18f, 0.f) * halation;
            }
        }
        halationSource.free();
    }

    const int scale = std::max(context.scale, 1);

#ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 16) if (multiThread)
#endif
    for (int row = 0; row < lab->H; ++row) {
        for (int col = 0; col < lab->W; ++col) {
            const float originalL = lab->L[row][col];
            const float originalA = lab->a[row][col];
            const float originalB = lab->b[row][col];

            float r;
            float g;
            float b;
            toCanonical(lab, row, col, inverse, r, g, b);

            if (halationInner) {
                const float lowX = (col + 0.5f) / halationReduction - 0.5f;
                const float lowY = (row + 0.5f) / halationReduction - 0.5f;
                const float inner = sampleV3Plane(halationInner, halationWidth, halationHeight, lowX, lowY);
                const float outer = sampleV3Plane(halationOuter, halationWidth, halationHeight, lowX, lowY);
                r += inner * 0.42f + outer * 0.28f;
                g += inner * 0.10f + outer * 0.035f;
                b += inner * 0.012f + outer * 0.006f;
            }

            r = normalizedFilmResponse(r, channelExposure[0], contrast, toe, shoulder, blackResponse[0], middleResponse[0]);
            g = normalizedFilmResponse(g, channelExposure[1], contrast, toe, shoulder, blackResponse[1], middleResponse[1]);
            b = normalizedFilmResponse(b, channelExposure[2], contrast, toe, shoulder, blackResponse[2], middleResponse[2]);

            if (stock.stockClass != StockClass::Custom) {
                applyDyeCoupling(r, g, b, stock.stockClass);
            }
            applySaturation(r, g, b, saturation);
            applyVibrance(r, g, b, vibrance);

            if (process == "bw" || stock.stockClass == StockClass::Monochrome) {
                const float mono = 0.30f * r + 0.59f * g + 0.11f * b;
                r = mono * 1.008f;
                g = mono;
                b = mono * 0.988f;
            }

            r *= 1.f + warmth + tint * 0.35f;
            g *= 1.f - tint * 0.30f;
            b *= 1.f - warmth + tint * 0.18f;

            const float y = luminance(r, g, b);
            float shadowR;
            float shadowG;
            float shadowB;
            float highlightR;
            float highlightG;
            float highlightB;
            hueVector(static_cast<float>(fp.shadowHue), shadowR, shadowG, shadowB);
            hueVector(static_cast<float>(fp.highlightHue), highlightR, highlightG, highlightB);
            const float shadowWeight = (1.f - smoothStep(0.08f, 0.52f, y)) * fp.shadowTint / 900.f;
            const float highlightWeight = smoothStep(0.42f, 0.92f, y) * fp.highlightTint / 900.f;
            r += shadowR * shadowWeight + highlightR * highlightWeight;
            g += shadowG * shadowWeight + highlightG * highlightWeight;
            b += shadowB * shadowWeight + highlightB * highlightWeight;

            r = LIM(r, 0.f, 4.f) * MAXVALF;
            g = LIM(g, 0.f, 4.f) * MAXVALF;
            b = LIM(b, 0.f, 4.f) * MAXVALF;
            float x;
            float yy;
            float z;
            Color::rgbxyz(r, g, b, x, yy, z, matrix);
            float newL;
            float newA;
            float newB;
            Color::XYZ2Lab(x, yy, z, newL, newA, newB);
            lab->L[row][col] = intp(strength, newL, originalL);
            lab->a[row][col] = intp(strength, newA, originalA);
            lab->b[row][col] = intp(strength, newB, originalB);
        }
    }

    halationSource.free();
    halationInner.free();
    halationOuter.free();

    // Acutance is applied after the emulsion and output stages.
    if (acutance > 0.001f && lab->W > 2 && lab->H > 2) {
        array2D<float> blurredL(lab->W, lab->H, ARRAY2D_CLEAR_DATA);

        const int radius = LIM(static_cast<int>(1.4f / scale + 0.5f), 1, 3);
        boxblur(lab->L, static_cast<float**>(blurredL), radius, lab->W, lab->H, multiThread);

#ifdef _OPENMP
        #pragma omp parallel for schedule(dynamic, 16) if (multiThread)
#endif
        for (int row = 0; row < lab->H; ++row) {
            for (int col = 0; col < lab->W; ++col) {
                const float detail = LIM(lab->L[row][col] - blurredL[row][col], -3200.f, 3200.f);
                lab->L[row][col] = LIM(lab->L[row][col] + detail * acutance * strength * characterScale, 0.f, MAXVALF);
            }
        }
    }
}

} // namespace rtengine
