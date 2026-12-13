/*
 *  This file is part of RawTherapee.
 *
 *  RawTherapee is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 */
#include "autoedit.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <tuple>
#include "thumbnail.h"
#include "rtengine/iimage.h"
#include "rtengine/improcfun.h"
#include "rtengine/labimage.h"
#include "rtengine/curves.h"

namespace {
using namespace rtengine::procparams;
using Mode = SteepAutoEditMode;

double unit(double v) { return std::max(0., std::min(1., v)); }
double smooth(double a, double b, double x)
{
    const double t = unit((x - a) / (b - a));
    return t * t * (3 - 2 * t);
}

double mix(double a, double b, double t) { return a + (b - a) * t; }

struct Tile {
    unsigned count = 0, skin = 0;
    double luma = 0, skinLight = 0;
};

double hueDegrees(double red, double green, double blue, double maximum, double chroma)
{
    if (chroma <= 1e-8) {
        return 0.0;
    }

    double hue = 0.0;
    if (maximum == red) {
        hue = 60.0 * std::fmod((green - blue) / chroma, 6.0);
    } else if (maximum == green) {
        hue = 60.0 * ((blue - red) / chroma + 2.0);
    } else {
        hue = 60.0 * ((red - green) / chroma + 4.0);
    }
    return hue < 0.0 ? hue + 360.0 : hue;
}

} // namespace

AutoGradeFeatures measureSteepScene(const unsigned char* pixels, int width, int height,
    double scale, unsigned iso, const rtengine::procparams::CropParams& crop,
    double focusX, double focusY)
{
    AutoGradeFeatures features;
    features.iso = std::max(1u, iso);
    if (!pixels || width < 8 || height < 8) {
        return features;
    }

    // The thumbnail already includes the coarse orientation. Keep the raw
    // samples undimmed and restrict statistics to the visible rectangle.
    const int stride = width;
    int left = 0, top = 0;
    if (crop.enabled && crop.w > 0 && crop.h > 0 && std::isfinite(scale) && scale > 0) {
        const int x0 = int(width * unit(crop.x * scale / width));
        const int y0 = int(height * unit(crop.y * scale / height));
        const int x1 = int(std::ceil(width * unit((double(crop.x) + crop.w) * scale / width)));
        const int y1 = int(std::ceil(height * unit((double(crop.y) + crop.h) * scale / height)));
        if (x1 - x0 >= 4 && y1 - y0 >= 4) {
            features.cropX = double(x0) / width;
            features.cropY = double(y0) / height;
            features.cropW = double(x1 - x0) / width;
            features.cropH = double(y1 - y0) / height;
            left = x0;
            top = y0;
            width = x1 - x0;
            height = y1 - y0;
        }
    }
    constexpr int N = 8;
    Tile grid[N][N]{};
    size_t clipped[3]{}, lowCount = 0, highCount = 0, neutralCount = 0, noiseCount = 0;
    double lowColor = 0, highColor = 0, neutralColor = 0, noiseSum = 0, skyY = 0;
    const size_t pixelCount = static_cast<size_t>(width) * height;
    std::array<size_t, 256> histogram{};
    std::vector<float> luma(pixelCount, 0.f);
    size_t shadows = 0;
    size_t highlights = 0;
    size_t warm = 0;
    size_t brightWarm = 0;
    size_t cool = 0;
    size_t skin = 0;
    size_t centerSkin = 0;
    size_t centerPixels = 0;
    size_t sky = 0;
    size_t foliage = 0;
    double saturationSum = 0.0;
    double skinSaturationSum = 0.0;

    for (int y = 0; y < height; ++y) {
        const double ny = static_cast<double>(y) / std::max(height - 1, 1);
        for (int x = 0; x < width; ++x) {
            const size_t index = static_cast<size_t>(y) * width + x;
            const size_t offset = 3 * (size_t(y + top) * stride + x + left);
            const double red = pixels[offset] / 255.0;
            const double green = pixels[offset + 1] / 255.0;
            const double blue = pixels[offset + 2] / 255.0;
            const double luminance = 0.2126 * red + 0.7152 * green + 0.0722 * blue;
            const double maximum = std::max({red, green, blue});
            const double minimum = std::min({red, green, blue});
            const double chroma = maximum - minimum;
            const double saturation = maximum > 1e-8 ? chroma / maximum : 0.0;
            const double hue = hueDegrees(red, green, blue, maximum, chroma);
            const double channelSum = std::max(red + green + blue, 1e-8);
            const double redShare = red / channelSum;
            const double greenShare = green / channelSum;
            const double blueShare = blue / channelSum;
            const double nx = static_cast<double>(x) / std::max(width - 1, 1);
            const bool inCenter = nx >= 0.24 && nx <= 0.76 && ny >= 0.16 && ny <= 0.86;
            const bool isSkin = hue >= 7.0 && hue <= 50.0
                && saturation >= 0.10 && saturation <= 0.58
                && luminance >= 0.16 && luminance <= 0.92
                && red > green * 1.01 && green >= blue * 0.92
                && redShare >= 0.35 && redShare <= 0.52
                && greenShare >= 0.25 && greenShare <= 0.40
                && blueShare >= 0.14 && blueShare <= 0.31;

            auto& tile = grid[y * N / height][x * N / width];
            ++tile.count;
            tile.skin += isSkin;
            tile.skinLight += isSkin ? luminance : 0.;
            tile.luma += luminance;
            for (int k = 0; k < 3; ++k) {
                clipped[k] += pixels[offset + k] >= 251;
            }
            if (luminance < .34) {
                lowColor += red - blue;
                ++lowCount;
            } else if (luminance > .58) {
                highColor += red - blue;
                ++highCount;
            }
            if (saturation < .14 && luminance > .22 && luminance < .85 && !isSkin) {
                neutralColor += red - blue;
                ++neutralCount;
            }
            luma[index] = static_cast<float>(luminance);
            histogram[std::min<size_t>(histogram.size() - 1, luminance * histogram.size())]++;
            saturationSum += saturation;
            shadows += luminance < 0.16;
            highlights += luminance > 0.84;
            warm += saturation > 0.12 && (hue <= 70.0 || hue >= 340.0);
            brightWarm += luminance > 0.55 && saturation > 0.12 && (hue <= 70.0 || hue >= 340.0);
            cool += saturation > 0.12 && hue >= 170.0 && hue <= 270.0;
            skin += isSkin;
            skinSaturationSum += isSkin ? saturation : 0.0;
            centerSkin += inCenter && isSkin;
            centerPixels += inCenter;
            if (ny < .58 && hue >= 175. && hue <= 255. && saturation > .14 && luminance > .28) {
                ++sky;
                skyY += luminance;
            }
            foliage += hue >= 62.0 && hue <= 168.0 && saturation > 0.18 && luminance > 0.10 && luminance < 0.84;
        }
    }

    auto percentile = [&](double fraction) {
        const size_t target = static_cast<size_t>(std::round(fraction * (pixelCount - 1)));
        size_t accumulated = 0;
        for (size_t i = 0; i < histogram.size(); ++i) {
            accumulated += histogram[i];
            if (accumulated > target) {
                return (i + 0.5) / histogram.size();
            }
        }
        return 1.0;
    };

    double edgeSum = 0.0;
    size_t edgeSamples = 0;
    for (int y = 1; y < height; ++y) {
        for (int x = 1; x < width; ++x) {
            const size_t index = static_cast<size_t>(y) * width + x;
            edgeSum += std::abs(luma[index] - luma[index - 1]);
            edgeSum += std::abs(luma[index] - luma[index - width]);
            edgeSamples += 2;
            // Robust flat-region residual. Ignore strong edges and fine detail.
            if (luma[index] < .45f && std::abs(luma[index - 1] - luma[index - width]) < .018f) {
                const double residual = std::abs(luma[index] - .5 * (luma[index - 1] + luma[index - width]));
                if (residual < .04) {
                    noiseSum += residual;
                    ++noiseCount;
                }
            }
        }
    }

    const double count = static_cast<double>(pixelCount);
    features.valid = true;
    features.medianLuma = percentile(0.5);
    features.dynamicRange = percentile(0.9) - percentile(0.1);
    features.shadowFraction = shadows / count;
    features.highlightFraction = highlights / count;
    features.saturation = saturationSum / count;
    features.warmFraction = warm / count;
    features.brightWarmFraction = brightWarm / count;
    features.coolFraction = cool / count;
    features.skinFraction = skin / count;
    features.skinSaturation = skin ? skinSaturationSum / skin : 0.0;
    features.centerSkinFraction = centerPixels ? static_cast<double>(centerSkin) / centerPixels : 0.0;
    features.skyFraction = sky / count;
    features.foliageFraction = foliage / count;
    features.edgeDensity = edgeSamples ? edgeSum / edgeSamples : 0.0;


    features.blackPoint = percentile(.01);
    features.whitePoint = percentile(.99);
    features.nearClip = *std::max_element(clipped, clipped + 3) / count;
    features.skyLight = sky ? skyY / sky : 0.;
    features.cast = neutralCount > count * .04 ? neutralColor / neutralCount : 0.;
    features.shadowWarmth = lowColor / std::max(size_t(1), lowCount);
    features.lightWarmth = highColor / std::max(size_t(1), highCount);
    const double isoRisk = unit(std::log2(std::max(100u, iso) / 100.) / 6.);
    features.noise = noiseCount > count * .03
        ? .72 * smooth(.003, .016, noiseSum / noiseCount) + .28 * isoRisk : isoRisk;
    // A dark lower half with small, luminous sources is stronger evidence of
    // night than a uniformly underexposed frame. Preserve a deliberate low key.
    features.night = (1 - smooth(.15, .39, features.medianLuma))
        * smooth(.14, .56, features.shadowFraction)
        * (.30 + .70 * smooth(.39, .86, features.whitePoint));

    // Locate a compact patch of plausible skin. Penalize broad warm surfaces
    // (walls and sunsets), and keep lighting independent from subject type.
    double best = 0;
    features.picked = focusX >= 0 && focusX <= 1 && focusY >= 0 && focusY <= 1;
    for (int y = 0; y < N; ++y) {
        for (int x = 0; x < N; ++x) {
            const Tile& t = grid[y][x];
            if (!t.count) {
                continue;
            }
            const double nx = (x + .5) / N, ny = (y + .5) / N;
            const double density = double(t.skin) / t.count;
            const double score = features.picked
                ? 2 - std::hypot(nx - focusX, ny - focusY)
                : (density - features.skinFraction) * (1 - .6 * std::hypot(nx - .5, ny - .43));
            if (score > best) {
                best = score;
                features.subjectX = features.picked ? focusX : nx;
                features.subjectY = features.picked ? focusY : ny;
                features.subjectLuma = features.picked || !t.skin ? t.luma / t.count : t.skinLight / t.skin;
            }
        }
    }
    features.portrait = smooth(.012, .085, features.skinFraction)
        * (1 - smooth(.26, .63, features.skinFraction))
        * (1 - smooth(.40, .57, features.skinSaturation))
        * (features.picked ? 1. : smooth(.15, .62, best));
    const double subject = features.picked ? 1. : features.portrait;
    features.radiusX = features.picked ? .17 : .11 + .10 * smooth(.02, .18, features.skinFraction);
    features.radiusY = features.radiusX * 1.18;
    features.backlight = subject * smooth(.12, .40, percentile(.90) - features.subjectLuma)
        * (1 - smooth(.31, .55, features.subjectLuma));
    features.highKey = smooth(.47, .76, features.medianLuma)
        * (1 - smooth(.09, .32, features.shadowFraction));

    if (features.portrait > .48) {
        features.scene = AutoGradeScene::Portrait;
    } else if (features.night > .48) {
        features.scene = AutoGradeScene::Night;
    } else if (features.brightWarmFraction > .085 && features.warmFraction > features.coolFraction * 1.22) {
        features.scene = AutoGradeScene::GoldenHour;
    } else if (features.skyFraction > .07 || features.foliageFraction > .13) {
        features.scene = AutoGradeScene::Landscape;
    } else if (features.edgeDensity > .075 && features.foliageFraction < .10) {
        features.scene = AutoGradeScene::Urban;
    }
    return features;
}

namespace {

void restoreSteepAutoEditGeometry(
    const rtengine::procparams::ProcParams& source,
    rtengine::procparams::ProcParams& target)
{
    // Auto Edit owns the tonal recipe, but framing and alignment belong to the
    // photographer. Preserve them when the neutral profile is constructed.
    target.crop = source.crop;
    target.coarse = source.coarse;
    target.commonTrans = source.commonTrans;
    target.rotate = source.rotate;
    target.perspective = source.perspective;
}

void applySteepAutoEdit(
    const AutoGradeFeatures& features,
    rtengine::procparams::ProcParams& params)
{
    constexpr double AUTO_EDIT_RESPONSE = 0.60;
    auto& tone = params.toneCurve;

    const bool measuredExposure = std::isfinite(tone.expcomp);
    if (!measuredExposure) {
        tone.expcomp = 0.20;
        tone.brightness = 2;
        tone.contrast = 0;
        tone.black = 0;
        tone.hlcompr = 35;
        tone.hlcomprthresh = 0;
    }

    // Keep technical exposure independent of the creative strength. Protect
    // diffuse whites but don't meter a few bright lamps as a daylight sky.
    const auto& f = features;
    const double pressure = smooth(.005, .18, f.nearClip) * (1 - .65 * f.highKey);
    const double under = 1 - smooth(.12, .38, f.medianLuma);
    const double exposure = tone.expcomp;
    const double lift = .11 * under * (1 - f.night) * (1 - pressure);
    tone.expcomp = exposure > 0 ? exposure * AUTO_EDIT_RESPONSE * (1 - .57 * f.night) : exposure * (1 - .48 * f.highKey);
    tone.expcomp = std::max(-1.5, std::min(1.65, tone.expcomp + lift - .20 * pressure));
    tone.hlcompr = std::max(tone.hlcompr, int(std::round(35 + 30 * pressure + 12 * smooth(.75, 1., f.whitePoint))));
    tone.brightness = std::max(0, std::min(35, static_cast<int>(std::round(
        std::max(0, tone.brightness + 2) * AUTO_EDIT_RESPONSE))));
    tone.contrast = std::max(0, std::min(40, static_cast<int>(std::round(
        std::max(0, tone.contrast + 5) * AUTO_EDIT_RESPONSE))));
    tone.autoexp = false;
    tone.curve = {DCT_Linear};
    tone.curve2 = {DCT_Linear};
    tone.curveR = {DCT_Linear};
    tone.curveG = {DCT_Linear};
    tone.curveB = {DCT_Linear};
    tone.curveMode = rtengine::procparams::ToneCurveMode::STD;
    tone.curveMode2 = rtengine::procparams::ToneCurveMode::STD;
    tone.shcompr = 50;
    tone.hlcompr = std::max(tone.hlcompr, int(std::round(35 + 20 * smooth(0., .50, tone.expcomp))));
    tone.hlbl = 0;
    tone.hlth = 1.0;
    tone.histmatching = false;
    tone.fromHistMatching = false;
    tone.clampOOG = true;

    int highlightRecovery = 16;
    int shadowLift = 1;
    if (features.valid) {
        highlightRecovery = std::max(12, std::min(38, static_cast<int>(std::round(
            12.0 + features.highlightFraction * 72.0 + std::max(0.0, tone.expcomp) * 5.0))));

        double lift = std::max(0.0, (features.shadowFraction - 0.28) * 12.0)
            + std::max(0.0, (0.25 - features.medianLuma) * 10.0);
        lift *= (1 - .60 * pressure) * (1 - .55 * f.noise) * (1 - .58 * f.night);
        shadowLift = std::min(4, int(std::round(lift)));
    }

    auto& shadowsHighlights = params.sh;
    shadowsHighlights.enabled = highlightRecovery != 0 || shadowLift != 0;
    shadowsHighlights.highlights = highlightRecovery;
    shadowsHighlights.htonalwidth = 70;
    shadowsHighlights.shadows = shadowLift;
    shadowsHighlights.stonalwidth = 24 + shadowLift * 2;
    shadowsHighlights.radius = 40;
    shadowsHighlights.lab = false;

    auto& curves = params.rgbCurves;
    curves.enabled = true;
    curves.lumamode = false;
    curves.rcurve = {DCT_Spline, 0.0, 0.0, 1.0, 1.0};
    curves.gcurve = {DCT_Spline, 0.0, 0.0, 1.0, 1.0};
    curves.bcurve = {DCT_Spline, 0.0, 0.0, 1.0, 1.0};
}

void applySteepAutoGrade(
    const AutoGradeFeatures& features,
    rtengine::procparams::ProcParams& params)
{
    auto& grade = params.colorGrading;
    grade = rtengine::procparams::ColorGradingParams();
    grade.enabled = true;
    grade.shadowsHue = 218.0;
    grade.shadowsSat = 0.085;
    grade.shadowsLum = 1.0;
    grade.midtonesHue = 32.0;
    grade.midtonesSat = 0.030;
    grade.midtonesLum = 1.0;
    grade.highlightsHue = 42.0;
    grade.highlightsSat = 0.075;
    grade.highlightsLum = -1.0;
    grade.blending = 70.0;

    switch (features.scene) {
        case AutoGradeScene::Portrait:
            grade.shadowsHue = 218.0;
            grade.shadowsSat = 0.050;
            grade.midtonesHue = 28.0;
            grade.midtonesSat = 0.045;
            grade.midtonesLum = 1.5;
            grade.highlightsHue = 40.0;
            grade.highlightsSat = 0.055;
            grade.highlightsLum = -0.5;
            grade.blending = 74.0;
            grade.balance = 8.0;
            break;
        case AutoGradeScene::GoldenHour:
            grade.shadowsHue = 210.0;
            grade.shadowsSat = 0.090;
            grade.midtonesHue = 32.0;
            grade.midtonesSat = 0.055;
            grade.highlightsHue = 45.0;
            grade.highlightsSat = 0.110;
            grade.highlightsLum = -1.5;
            grade.blending = 68.0;
            grade.balance = 5.0;
            break;
        case AutoGradeScene::Landscape:
            grade.shadowsHue = 216.0;
            grade.shadowsSat = 0.080;
            grade.midtonesHue = 150.0;
            grade.midtonesSat = 0.025;
            grade.highlightsHue = 43.0;
            grade.highlightsSat = 0.075;
            grade.blending = 70.0;
            grade.balance = -4.0;
            break;
        case AutoGradeScene::Night:
            grade.shadowsHue = 220.0;
            grade.shadowsSat = 0.120;
            grade.shadowsLum = -1.0;
            grade.midtonesHue = 198.0;
            grade.midtonesSat = 0.040;
            grade.midtonesLum = 0.5;
            grade.highlightsHue = 35.0;
            grade.highlightsSat = 0.080;
            grade.highlightsLum = -1.0;
            grade.blending = 64.0;
            grade.balance = -12.0;
            break;
        case AutoGradeScene::Urban:
            grade.shadowsHue = 212.0;
            grade.shadowsSat = 0.090;
            grade.midtonesHue = 30.0;
            grade.midtonesSat = 0.020;
            grade.highlightsHue = 38.0;
            grade.highlightsSat = 0.065;
            grade.blending = 66.0;
            grade.balance = -3.0;
            break;
        case AutoGradeScene::Neutral:
            break;
    }

    // A grade should be visibly distinct from the technical correction while
    // preserving skin and already-saturated colors. The RGB curves create a
    // restrained cool-shadow/warm-highlight separation; Vibrance supplies
    // scene-aware chroma without turning the grade into a film simulation.
    auto& vibrance = params.vibrance;
    vibrance = rtengine::procparams::VibranceParams();
    vibrance.enabled = true;
    vibrance.pastels = 14;
    vibrance.saturated = 2;
    vibrance.protectskins = true;
    vibrance.avoidcolorshift = true;
    vibrance.pastsattog = true;

    int gradeContrast = 3;
    switch (features.scene) {
        case AutoGradeScene::Portrait:
            vibrance.pastels = 10;
            vibrance.saturated = -2;
            gradeContrast = 1;
            break;
        case AutoGradeScene::GoldenHour:
            vibrance.pastels = 12;
            vibrance.saturated = 0;
            gradeContrast = 2;
            break;
        case AutoGradeScene::Landscape:
            vibrance.pastels = 18;
            vibrance.saturated = 3;
            gradeContrast = 4;
            break;
        case AutoGradeScene::Night:
            vibrance.pastels = 9;
            vibrance.saturated = -3;
            gradeContrast = 3;
            break;
        case AutoGradeScene::Urban:
            vibrance.pastels = 11;
            vibrance.saturated = 0;
            gradeContrast = 5;
            break;
        case AutoGradeScene::Neutral:
            break;
    }

    params.toneCurve.contrast = std::min(45, params.toneCurve.contrast + gradeContrast);
    params.sh.highlights = std::min(45, params.sh.highlights + 3);
    if (features.valid && features.shadowFraction > 0.34 && features.highlightFraction < 0.16) {
        params.sh.shadows = std::min(30, params.sh.shadows + 1);
    }

    params.filmPresets.enabled = false;
}


struct Stock {
    const char* id;
    const char* process;
    const char* output;
};

constexpr Stock stocks[] = {
    {"sovereign", "c41", "ra4"}, {"porcelain_400", "c41", "ra4"},
    {"golden_hour", "c41", "ra4"}, {"vivid_chrome", "e6", "projection"},
    {"cinematic_500t", "ecn2", "cinema"}, {"street_800", "c41", "ra4"},
    {"silver_gelatin", "bw", "ra4"}
};
constexpr int stockCount = sizeof(stocks) / sizeof(stocks[0]);

void setStock(FilmPresetsParams& film, int index)
{
    film.enabled = true;
    film.modelVersion = 2;
    film.preset = stocks[index].id;
    film.process = stocks[index].process;
    film.output = stocks[index].output;
    film.format = "35mm";
}

// Measure V2 once on a neutral ramp, skin and saturated patches. Sample
// interiors to avoid boundaries. The neutral input is independent of any file.
struct PrintResponse {
    double contrast, shadowLoss, whiteLoss, skinShift, chroma;
};

std::array<PrintResponse, stockCount> measureStocks()
{
    std::array<PrintResponse, stockCount> responses{};
    ProcParams proof;
    rtengine::ImProcFunctions processor(&proof, false);
    constexpr float scale = 327.68f;
    for (int i = 0; i < stockCount; ++i) {
        auto& stock = proof.filmPresets;
        setStock(stock, i);
        stock.strength = 40;
        rtengine::LabImage chart(32, 24, false, false);
        for (int y = 0; y < chart.H; ++y) {
            for (int x = 0; x < chart.W; ++x) {
                chart.L[y][x] = scale * (y < 8 ? (x + .5f) * 100 / 32 : 58.f);
                chart.a[y][x] = scale * (y < 8 ? 0 : y < 16 ? 16 : 42);
                chart.b[y][x] = scale * (y < 8 ? 0 : y < 16 ? 19 : -32);
            }
        }
        processor.filmPresets(&chart, stock, rtengine::FilmLabContext(0, 0, 3200, 2400, 100, 1));
        responses[i] = {
            (chart.L[4][23] - chart.L[4][7]) / (50. * scale),
            unit((8. - chart.L[4][2] / scale) / 8.),
            unit(1 - (chart.L[4][30] - chart.L[4][26]) / (12.5 * scale)),
            unit(std::hypot(chart.a[12][16] / scale - 16., chart.b[12][16] / scale - 19.) / 14.),
            std::hypot(chart.a[20][16], chart.b[20][16]) / (52.8 * scale)
        };
    }
    return responses;
}

std::array<double, 6> signature(const AutoGradeFeatures& f)
{
    return {f.medianLuma, f.dynamicRange, f.portrait, f.night, f.saturation,
            .5 + .5 * (f.warmFraction - f.coolFraction)};
}

double distance(const AutoGradeFeatures& f, const std::array<double, 6>& other)
{
    const auto values = signature(f);
    double sum = 0;
    for (size_t i = 0; i < values.size(); ++i) {
        const double d = other[i] - values[i];
        sum += d * d;
    }
    return std::sqrt(sum);
}

struct Preference {
    double contrast = 0, warmth = 0, chroma = 0, midtone = 0;
    std::array<double, stockCount> votes{};
};

// Kernel regression over explicitly approved edits. A neutral prior limits
// the influence of a lone example and unrelated scenes receive zero weight.
Preference predict(const AutoGradeFeatures& f, const SteepAutoSettings& options)
{
    Preference p;
    if (!options.personalize) {
        return p;
    }
    double sum = .65;
    for (const auto& e : options.examples) {
        const double weight = 1 - smooth(.06, .60, distance(f, e.scene));
        sum += weight;
        p.contrast += weight * e.contrast;
        p.warmth += weight * e.warmth;
        p.chroma += weight * e.chroma;
        p.midtone += weight * e.midtone;
        if (e.stock >= 0 && e.stock < stockCount) {
            p.votes[e.stock] += weight;
        }
    }
    p.contrast /= sum;
    p.warmth /= sum;
    p.chroma /= sum;
    p.midtone /= sum;
    for (auto& v : p.votes) {
        v /= sum;
    }
    return p;
}

void applyFilm(const AutoGradeFeatures& f, double key, double amount, const Preference& pref, ProcParams& p)
{
    static const auto responses = measureStocks();
    const double warm = smooth(.04, .28, f.brightWarmFraction) * smooth(0., .22, f.warmFraction - f.coolFraction);
    const double landscape = smooth(.05, .35, f.skyFraction + f.foliageFraction);
    const double vivid = smooth(.25, .56, f.saturation);
    const double pressure = smooth(.005, .13, f.nearClip);
    const bool mono = f.saturation < .025;
    const double affinity[stockCount] = {
        .46, .16 + .90 * f.portrait + .14 * key,
        .18 + .75 * warm - .28 * f.portrait,
        .14 + .78 * landscape - .50 * vivid - .42 * pressure,
        .14 + .96 * f.night - .12 * key,
        .18 + .65 * smooth(.035, .105, f.edgeDensity) - .30 * f.noise,
        mono ? 2. : -2.
    };
    int winner = 0;
    double best = -10.;
    for (int i = 0; i < stockCount; ++i) {
        const auto& r = responses[i];
        const double target = 1.06 - .18 * f.dynamicRange - .08 * key;
        const double score = affinity[i] + .60 * pref.votes[i] - .38 * std::abs(target - r.contrast)
            - .48 * f.portrait * r.skinShift - .52 * pressure * r.whiteLoss
            - .38 * f.shadowFraction * r.shadowLoss - .70 * vivid * std::max(0., r.chroma - 1.);
        if (score > best) {
            best = score;
            winner = i;
        }
    }

    auto& film = p.filmPresets;
    setStock(film, winner);
    const auto& r = responses[winner];
    const double restraint = unit(.43 * pressure + .32 * vivid + .38 * f.portrait * r.skinShift);
    film.strength = int(std::round(amount * (38 - 16 * restraint)));
    film.enabled = film.strength > 0;
    const double low = 1 - smooth(.12, .42, f.medianLuma);
    film.exposure = .10 * low - .055 * pressure + .045 * key;
    film.fade = int(std::round(-7 + 12 * low + 2 * key));
    film.rolloff = int(std::round(2 + 7 * pressure - 3 * f.highKey));
    film.contrast = int(std::round(7 - 5 * f.dynamicRange - 8 * (r.contrast - 1) - 3 * key));
    film.saturation = int(std::round(2 - 8 * vivid - 3 * f.portrait + 2 * pref.chroma));
    film.warmth = int(std::round(3 * pref.warmth - 3 * warm));
    film.skinProtection = int(std::round(68 + 26 * f.portrait));
    film.layerCoupling = 16;
    film.grain = int(std::round(12 - 23 * f.noise - 4 * f.portrait - 3 * key));
    film.grainSize = int(std::round(5 - 3 * f.noise));
    film.grainClumping = 6;
    film.grainColor = -8;
    // Film Lab includes intrinsic stock glow. Suppress it for broad whites.
    const double lamps = smooth(.76, .98, f.whitePoint) * (1 - smooth(.08, .35, f.highlightFraction));
    film.halation = int(std::round(-10 + 21 * lamps - 3 * f.portrait));
    film.halationSize = 8;
    film.halationThreshold = 12;
    film.halationColor = 10;
    film.bloom = int(std::round(2 * lamps));
    film.outputSoftness = 2;
    const double ceiling = .38 - .23 * pressure + low * (1.24 - .32 * f.night);
    p.toneCurve.expcomp = mix(p.toneCurve.expcomp, std::min(p.toneCurve.expcomp, ceiling), amount);
    p.toneCurve.brightness = int(std::round(mix(p.toneCurve.brightness, std::min(3, p.toneCurve.brightness), amount)));
    p.sh.shadows = int(std::round(mix(p.sh.shadows, std::min(2, p.sh.shadows), amount)));
}

double bipolar(double x) { return std::max(-1., std::min(1., x)); }

void shapeLight(const AutoGradeFeatures& f, double key, double film, double preference, ProcParams& p)
{
    // Original spline anchors, with a continuous toe and an explicit shoulder
    // so a strong midtone correction cannot flatten the last stop of detail.
    const double bottom = 1 - smooth(.11, .43, f.medianLuma);
    const double texture = smooth(.015, .13, f.medianLuma - f.blackPoint);
    const double lift = bottom * texture * (1 - .66 * f.noise) * (1 - .60 * f.night);
    const double whites = smooth(.69, .99, f.whitePoint);
    const double headroom = smooth(.01, .22, f.nearClip);
    const double mid = mix(.12915, .105 + .017 * bottom, film) - .073 * f.highKey
        - .033 * headroom - .044 * f.night + .016 * preference;
    p.rgbCurves.mastercurve = {
        DCT_Spline, 0., 0.,
        .09865, .07444 + .018 * lift + .012 * key + .012 * film,
        .20674, .21212 + .023 * lift + .031 * key + .008 * film,
        .51570, .51570 + mid + .058 * key * (1 - .58 * f.highKey),
        .80000, .858 + .025 * key - .019 * whites - .014 * headroom,
        1., .995
    };
}

void gradePalette(const AutoGradeFeatures& f, double amount, double key, const Preference& pref, ProcParams& p)
{
    const int contrast = p.toneCurve.contrast;
    const int highlights = p.sh.highlights;
    const int shadows = p.sh.shadows;
    applySteepAutoGrade(f, p);
    auto& grade = p.colorGrading;
    auto& v = p.vibrance;
    auto& c = p.rgbCurves;
    const double chroma = smooth(.025, .155, f.saturation);
    const double vivid = smooth(.26, .56, f.saturation);
    const double color = amount * chroma * (1 - .62 * vivid) * (1 - .27 * f.portrait);
    const double warmth = bipolar((f.lightWarmth + f.shadowWarmth) * 1.8);
    const double cast = bipolar(f.cast * 9.) * (1 - std::abs(warmth)) * (1 - f.night);
    const double cool = color * unit(.67 + .32 * warmth + .25 * cast - .24 * pref.warmth);
    const double gold = color * unit(.67 - .38 * warmth - .25 * cast + .24 * pref.warmth)
        * (1 - .55 * smooth(.02, .24, f.nearClip));
    grade.enabled = color > .001;
    grade.shadowsHue += 14 * warmth - 7 * key;
    grade.highlightsHue += 9 * warmth;
    grade.shadowsSat *= cool * (1 - .43 * f.noise);
    grade.midtonesSat *= color * (1 - .58 * f.portrait);
    grade.highlightsSat *= gold;
    grade.shadowsLum *= amount;
    grade.midtonesLum *= amount;
    grade.highlightsLum *= amount;
    v.enabled = grade.enabled;
    v.pastels = int(std::round(color * (v.pastels + pref.chroma * 5)));
    v.saturated = int(std::round(amount * chroma * (v.saturated - 7 * vivid)));
    p.toneCurve.contrast = int(std::round(mix(contrast, p.toneCurve.contrast, amount)));
    p.sh.highlights = int(std::round(mix(highlights, p.sh.highlights, amount)));
    p.sh.shadows = int(std::round(mix(shadows, p.sh.shadows, amount)));
    // Fade the split tone into pure white and black. Keep skin near the
    // neutral axis in mixed light, even with a strong stock.
    const double center = color * (1 - f.portrait) * (.003 - .006 * cast + .004 * pref.warmth);
    c.rcurve = {DCT_Spline, 0.,0., .18,.18-.012*cool, .5,.5+center, .82,.82+.022*gold, 1.,1.};
    c.gcurve = {DCT_Spline, 0.,0., .18,.18+.002*cool, .5,.5, .82,.82-.002*gold, 1.,1.};
    c.bcurve = {DCT_Spline, 0.,0., .18,.18+.018*cool, .5,.5-center, .82,.82-.022*gold, 1.,1.};
}

void addLocalLight(const AutoGradeFeatures& f, double key, double amount, ProcParams& p)
{
    if (!f.valid || p.rotate.degree != 0. || p.perspective != PerspectiveParams()) {
        return;
    }
    auto spot = [&](const char* name, double x, double y, double rx, double ry, double ev) {
        ev *= amount;
        if (std::abs(ev) < .055) {
            return;
        }
        p.locallab.enabled = true;
        p.locallab.spots.emplace_back();
        auto& s = p.locallab.spots.back();
        s.name = name;
        s.centerX = int(std::round(2000 * (f.cropX + x * f.cropW) - 1000));
        s.centerY = int(std::round(2000 * (f.cropY + y * f.cropH) - 1000));
        const int w = std::max(10, int(2000 * rx * f.cropW));
        const int h = std::max(10, int(2000 * ry * f.cropH));
        s.loc = {w, w, h, h};
        s.transit = 80.;
        s.feather = 75.;
        s.expexpose = s.visiexpose = true;
        s.expcomp = ev;
        s.sensiex = 80;
    };
    if (f.picked || (f.portrait > .63 && f.backlight > .34)) {
        const double lift = f.picked ? .60 * (.48 - f.subjectLuma) : .38 * f.backlight;
        spot("Auto subject", f.subjectX, f.subjectY, f.radiusX, f.radiusY,
             (lift + .04 * key) * (1 - .55 * f.noise));
        if (f.backlight > .6 && f.subjectX > .3 && f.subjectX < .7) {
            p.pcvignette.enabled = true;
            p.pcvignette.strength = -.12 * f.backlight * amount;
            p.pcvignette.feather = 80;
        }
    }
    if (f.skyFraction > .15 && f.skyLight > .65 && f.skyLight - f.medianLuma > .18
        && f.portrait < .30 && (!f.picked || f.subjectY > .55)) {
        spot("Auto sky", .5, .10, .78, .36, -.21 * smooth(.62, .84, f.skyLight));
    }
}

// Only carry the appearance. Metering, camera WB, geometry and local masks
// belong to the destination. Never reuse another photograph's subject mask.
void matchReference(const SteepGradeReference& ref, const AutoGradeFeatures& f, ProcParams& p)
{
    const auto& src = ref.params;
    const double confidence = 1 - smooth(.36, .93, distance(f, signature(ref.features)));
    if (confidence < .12) {
        return;
    }
    p.rgbCurves = src.rgbCurves;
    p.colorGrading = src.colorGrading;
    p.vibrance = src.vibrance;
    p.filmPresets = src.filmPresets;
    p.blackwhite = src.blackwhite;
    auto& t = p.toneCurve;
    const auto& r = src.toneCurve;
    t.curve = r.curve;
    t.curve2 = r.curve2;
    t.curveR = r.curveR;
    t.curveG = r.curveG;
    t.curveB = r.curveB;
    t.curveMode = r.curveMode;
    t.curveMode2 = r.curveMode2;
    t.saturation = r.saturation;
    t.contrast = int(std::round(mix(t.contrast, r.contrast, confidence)));
    p.filmPresets.strength = int(std::round(p.filmPresets.strength * confidence));
    p.colorGrading.midtonesSat *= confidence;
    p.colorGrading.shadowsSat *= confidence;
    p.colorGrading.highlightsSat *= confidence;
}

} // namespace

SteepGradeExample describeSteepGrade(const AutoGradeFeatures& f, const ProcParams& p)
{
    SteepGradeExample ex;
    ex.scene = signature(f);
    ex.contrast = bipolar((p.toneCurve.contrast - 12) / 20.);
    ex.chroma = bipolar((p.toneCurve.saturation + (p.vibrance.enabled ? p.vibrance.pastels : 0)) / 30.);
    if (p.colorGrading.enabled) {
        const auto& g = p.colorGrading;
        auto warmth = [](double hue, double sat) { return sat * std::cos((hue - 38.) * .01745329252); };
        ex.warmth = bipolar(9 * (warmth(g.shadowsHue, g.shadowsSat) + warmth(g.midtonesHue, g.midtonesSat)
            + warmth(g.highlightsHue, g.highlightsSat) + warmth(g.globalHue, g.globalSat)));
    }
    if (p.rgbCurves.enabled && p.rgbCurves.mastercurve.size() >= 5) {
        rtengine::DiagonalCurve curve(p.rgbCurves.mastercurve);
        ex.midtone = bipolar((curve.getVal(.5) - .58) * 8.);
    }
    for (int i = 0; i < stockCount; ++i) {
        if (p.filmPresets.enabled && p.filmPresets.preset == stocks[i].id) {
            ex.stock = i;
        }
    }
    return ex;
}

void resolveSteepGrade(const AutoGradeFeatures& f, Mode mode, const SteepAutoSettings& options, ProcParams& p)
{
    applySteepAutoEdit(f, p);
    const double amount = f.valid ? unit(options.strength) : 0.;
    const double key = amount * (options.light == SteepLight::Light ? 1. : options.light == SteepLight::Dark ? -1.
        : .48 * f.highKey - .58 * f.night);
    const bool film = mode == Mode::GradeFilm;
    const auto pref = predict(f, options);
    shapeLight(f, key, film ? amount : 0., amount * pref.midtone, p);
    if (mode == Mode::Match && options.reference && amount > 0) {
        matchReference(*options.reference, f, p);
    } else if (amount > 0 && (mode == Mode::Grade || film)) {
        gradePalette(f, amount * (film ? .28 : 1.), key, pref, p);
        p.toneCurve.contrast = std::max(0, std::min(45,
            p.toneCurve.contrast + int(std::round(5 * pref.contrast * amount - 2 * key))));
        if (film) {
            applyFilm(f, key, amount, pref, p);
        }
    }
    if (options.local && amount > 0) {
        addLocalLight(f, key, amount, p);
    }
}

AutoGradeFeatures buildSteepAutoEditParams(Thumbnail& thumbnail, Mode mode,
    const ProcParams& source, ProcParams& result, const SteepAutoSettings& settings)
{
    ProcParams neutral;
    neutral.coarse = source.coarse;
    ProcParams measured;
    restoreSteepAutoEditGeometry(source, measured);
    auto& tone = measured.toneCurve;
    tone.autoexp = true;
    tone.clip = .02;
    tone.hrenabled = false;
    tone.method = "Coloropp";
    tone.expcomp = std::numeric_limits<double>::quiet_NaN();
    double scale = 1.;
    std::unique_ptr<rtengine::IImage8> image(thumbnail.processFullThumbImage(neutral, 224, scale, false, &measured));
    const auto* cache = thumbnail.getCacheImageData();
    const bool picked = settings.focusFile == thumbnail.getFileName();
    const auto f = image ? measureSteepScene(image->getData(), image->getWidth(), image->getHeight(),
        scale, cache ? cache->iso : 100, source.crop, picked ? settings.focusX : -1, picked ? settings.focusY : -1)
        : AutoGradeFeatures{};
    // Estimate a small correction relative to this camera's WB only when
    // plausible neutrals agree. Do not neutralize sunset or stage lights.
    if (cache && thumbnail.getType() == FT_Raw && f.valid && std::abs(f.cast) > .012
            && f.warmFraction < .32 && f.night < .38 && f.saturation < .40) {
        double temp, green;
        auto& wb = measured.wb;
        thumbnail.getAutoWB(temp, green, wb.equal, wb.observer, wb.tempBias);
        if (temp >= 1800 && temp <= 16000 && green >= .4 && green <= 2.5
                && (wb.temperature - temp) * f.cast > 0) {
            const double weight = .24 * smooth(.012, .065, std::abs(f.cast));
            wb.method = "Custom";
            wb.temperature = int(std::round(mix(wb.temperature, temp, weight)));
            wb.green = mix(wb.green, green, weight);
        }
    }
    resolveSteepGrade(f, mode, settings, measured);
    result = std::move(measured);
    return f;
}

void stabilizeSteepBurst(std::vector<SteepBurstFrame>& frames)
{
    std::vector<SteepBurstFrame*> order;
    for (auto& frame : frames) {
        if (frame.features.valid && frame.second > 0 && !frame.camera.empty()) {
            order.push_back(&frame);
        }
    }
    std::sort(order.begin(), order.end(), [](const SteepBurstFrame* a, const SteepBurstFrame* b) {
        return std::tie(a->camera, a->second, a->file) < std::tie(b->camera, b->second, b->file);
    });
    for (size_t first = 0; first < order.size();) {
        size_t end = first + 1;
        const auto& anchor = *order[first];
        const auto scene = signature(anchor.features);
        std::vector<double> ev{anchor.exposure};
        while (end < order.size()) {
            const auto& next = *order[end];
            if (next.camera != anchor.camera || next.second - order[end - 1]->second > 12
                    || next.second - anchor.second > 90 || distance(next.features, scene) > .34
                    || std::abs(next.features.cast - anchor.features.cast) > .045) {
                break;
            }
            ev.push_back(next.exposure);
            ++end;
        }
        if (ev.size() >= 3) {
            auto center = ev.begin() + ev.size() / 2;
            std::nth_element(ev.begin(), center, ev.end());
            for (size_t i = first; i < end; ++i) {
                auto& frame = *order[i];
                // Never level exposure brackets. Only damp small metering
                // changes within the same light, by at most 0.1 EV.
                if (std::abs(frame.exposure - *center) < .4) {
                    frame.exposure = mix(frame.exposure, *center, .25);
                }
            }
        }
        first = end;
    }
}
