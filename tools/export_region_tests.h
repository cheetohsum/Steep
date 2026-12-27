// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "rtengine/color.h"
#include "rtengine/imagefloat.h"
#include "rtengine/improcfun.h"
#include "rtengine/labimage.h"
#include "rtengine/labregion.h"
#include "rtengine/procparams.h"
#include "rtengine/settings.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>

inline void checkExportRegions()
{
    using namespace rtengine;
    static Settings config{};
    const auto* previousSettings = settings;
    if (!settings) {
        settings = &config;
        Color::init();
    }
    procparams::ProcParams params;
    ImProcFunctions ipf(&params, true);
    constexpr int w = 71;
    constexpr int h = 53;
    Imagefloat src(w, h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            src.r(y, x) = (x * 5971 + y * 193) % 81782 - 3425.75f;
            src.g(y, x) = (x * 382 + y * 427) % 63782 + 0.15f;
            src.b(y, x) = (x * 1777 + y * 119) % 109724 - 7345.5f;
        }
    }
    params.resize.method = "Nearest";
    for (const float scale : {.1f, .333f, .5f, .83f, 1.f, 1.001f, 1.25f, 1.7f, 3.1f}) {
        // Include a final sample beyond the source to exercise clamping.
        Imagefloat dst(int(w * scale + .5f) + 1, int(h * scale + .5f) + 1);
        ipf.resize(&src, &dst, scale);
        for (int y = 0; y < dst.getHeight(); ++y) {
            const int sy = std::min(int(y / scale), h - 1);
            for (int x = 0; x < dst.getWidth(); ++x) {
                const int sx = std::min(int(x / scale), w - 1);
                if (dst.r(y, x) != src.r(sy, sx) || dst.g(y, x) != src.g(sy, sx) || dst.b(y, x) != src.b(sy, sx)) {
                    throw std::runtime_error("Nearest resize differs from direct sampling");
                }
            }
        }
    }
    auto& border = params.framing;
    border.borderRed = 239;
    border.borderGreen = 49;
    border.borderBlue = 182;
    auto channel = [](int c) { return Color::gamma2curve[int(double(c) / 255. * 65535.)]; };
    for (const int dx : {-1, 0, 1, 2, 7, 54}) {
        for (const int dy : {-1, 0, 1, 2, 5}) {
            ImProcFunctions::FramingData dims{};
            dims.framedWidth = w + dx;
            dims.framedHeight = h + dy;
            std::unique_ptr<Imagefloat> dst(ipf.drawFrame(src.copy(), border, dims));
            const bool skip = dx < 0 || dy < 0;
            if (dst->getWidth() != (skip ? w : w + dx) || dst->getHeight() != (skip ? h : h + dy)) {
                throw std::runtime_error("Wrong frame dimensions");
            }
            const int top = skip ? 0 : int(std::round(dy / 2.));
            const int left = skip ? 0 : int(std::round(dx / 2.));
            for (int y = 0; y < dst->getHeight(); ++y) {
                const int sy = y - top;
                for (int x = 0; x < dst->getWidth(); ++x) {
                    const int sx = x - left;
                    const bool inside = sx >= 0 && sx < w && sy >= 0 && sy < h;
                    if (dst->r(y, x) != (inside ? src.r(sy, sx) : channel(border.borderRed)) ||
                        dst->g(y, x) != (inside ? src.g(sy, sx) : channel(border.borderGreen)) ||
                        dst->b(y, x) != (inside ? src.b(sy, sx) : channel(border.borderBlue))) {
                        throw std::runtime_error("Frame border or center pixel mismatch");
                    }
                }
            }
        }
    }
    LabImage fullLab(w, h);
    Imagefloat fullRgb(w, h);
    ipf.rgb2lab(src, fullLab, "ProPhoto");
    ipf.lab2rgb(fullLab, fullRgb, "ProPhoto");
    auto check = [&](int x, int y, int width, int height) {
        LabImage lab(width, height);
        Imagefloat rgb(width, height);
        rgbToLabRegion(src, lab, x, y, "ProPhoto");
        labToRgbRegion(fullLab, rgb, x, y, "ProPhoto");
        const auto bytes = width * sizeof(float);
        for (int i = 0; i < height; ++i) {
            if (std::memcmp(lab.L[i], fullLab.L[i + y] + x, bytes) ||
                std::memcmp(lab.a[i], fullLab.a[i + y] + x, bytes) ||
                std::memcmp(lab.b[i], fullLab.b[i + y] + x, bytes) ||
                std::memcmp(rgb.r(i), fullRgb.r(i + y) + x, bytes) ||
                std::memcmp(rgb.g(i), fullRgb.g(i + y) + x, bytes) ||
                std::memcmp(rgb.b(i), fullRgb.b(i + y) + x, bytes)) {
                throw std::runtime_error("Working-space crop differs from full-frame conversion");
            }
        }
    };
    check(0, 0, w, h);
    // Partial SIMD groups, including the transition to the scalar tail.
    for (int x : {0, 1, 2, 3, 4, 19, 65, 66, 67, 68, 69, 70}) {
        for (int width = 1; width <= std::min(8, w - x); ++width) {
            check(x, 8, width, h - 8);
        }
        check(x, 0, w - x, h);
    }
    if (!previousSettings) {
        Color::cleanup();
        settings = previousSettings;
    }
    std::cout << "PASS nearest, framing and working-space crop comparisons at float precision\n";
}
