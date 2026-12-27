// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "codec_scanline_tests.h"
#include "export_region_tests.h"
#include "rtengine/improcfun.h"
#include "rtengine/labimage.h"
#include "rtengine/labresize.h"
#include "rtengine/procparams.h"

#include <algorithm>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

inline void checkLabCropResize()
{
    codec_tests::checkScanlines();
    checkExportRegions();
    // Compare with the old two-stage path at full floating-point precision,
    // including taps next to high-contrast pixels outside the crop.
    using namespace rtengine;
    procparams::ProcParams params;
    ImProcFunctions ipf(&params, false);
    // Cover both a request inside the original 1300 x 920 frame and one
    // beyond it. Both exceed the actual 539 x 499 crop.
    for (const double requested : {0.5, 1.5, 3.0}) {
        int width = int(539 * requested + .5);
        int height = int(499 * requested + .5);
        double scale = requested;
        limitExportResize(539, 499, width, height, scale);
        const double expected = std::min(requested, 1.0);
        if (width != int(539 * expected + .5) || height != int(499 * expected + .5) || scale != expected) {
            throw std::runtime_error("Wrong dimensions with upscaling disabled");
        }
    }

    constexpr int fw = 53;
    constexpr int fh = 47;
    struct Rect { int x, y, w, h; };
    const Rect cases[] = {
        {0, 0, fw, fh}, {0, 0, 48, 38}, {1, 3, 51, 35}, {7, 4, 46, 43},
        {4, 9, 33, 38}, {5, 0, 3, 2}, {52, 46, 1, 1}, {0, 6, 6, 35}
    };
    int checked = 0;
    for (const Rect& r : cases) {
        auto& crop = params.crop;
        crop.enabled = true;
        crop.x = r.x;
        crop.y = r.y;
        crop.w = r.w;
        crop.h = r.h;
        LabImage source(fw, fh);
        LabImage compact(r.w, r.h);
        std::fill_n(source.data, fw * fh * 3, 1.e7f);
        for (int y = 0; y < r.h; ++y) {
            for (int x = 0; x < r.w; ++x) {
                compact.L[y][x] = source.L[y + r.y][x + r.x] = (x * 937 + y * 307) % 36781;
                compact.a[y][x] = source.a[y + r.y][x + r.x] = (x - y) * 284.125f;
                compact.b[y][x] = source.b[y + r.y][x + r.x] = (y * 43 - x * 113) * 1.875f;
            }
        }
        for (const float scale : {0.f, 0.125f, 0.45f, 0.85f, 1.f, 1.75f}) {
            const bool resample = scale != 0.f;
            const int w = resample ? std::max(1, int(r.w * scale + .5f)) : r.w;
            const int h = resample ? std::max(1, int(r.h * scale + .5f)) : r.h;
            LabImage reference(w, h);
            if (resample) {
                ipf.Lanczos(&compact, &reference, scale);
            } else {
                reference.CopyFrom(&compact, false);
            }
            const auto result = cropResizeLab(std::make_unique<LabImage>(source, false),
                                              crop, w, h, scale, resample);
            if (result->W != w || result->H != h ||
                std::memcmp(result->data, reference.data, w * h * 3 * sizeof(float))) {
                throw std::runtime_error("Lab crop resize differs from materialized crop for case "
                                         + std::to_string(checked));
            }
            ++checked;
        }
    }
    std::cout << "PASS " << checked << " Lab crop resize comparisons at float precision\n";
}
