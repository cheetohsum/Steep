// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "rtengine/previewcolorcache.h"

#include <iostream>
#include <stdexcept>

inline void checkPreviewConversionCache()
{
    using namespace rtengine;
    const auto require = [](bool ok) {
        if (!ok) {
            throw std::runtime_error("Unexpected preview conversion cache result");
        }
    };
    using Profile = std::unique_ptr<void, decltype(&cmsCloseProfile)>;
    Profile input(cmsCreate_sRGBProfile(), &cmsCloseProfile);
    Profile output(cmsCreateXYZProfile(), &cmsCloseProfile);
    require(input && output);
    constexpr int width = 17;
    constexpr int height = 9;
    PreviewColorCache cache(6 * sizeof(float) * width * height);
    const auto lookup = [&](Imagefloat& image) {
        return cache.restoreOrPrepare(image, input.get(), output.get());
    };

    Imagefloat original(width, height);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            original.r(y, x) = x - 0.25f;
            original.g(y, x) = 65536.f + y;
            original.b(y, x) = y * width + x;
        }
    }
    std::unique_ptr<Imagefloat> candidate(original.copy());
    require(!lookup(*candidate));
    require(!lookup(*candidate)); // abandoned transform
    candidate->r(0, 0) = 12.5f;
    candidate->g(3, 4) = 50.25f;
    candidate->b(8, 16) = -21.f;
    cache.save(*candidate);
    original.copyData(candidate.get());
    require(lookup(*candidate));
    require(candidate->r(0, 0) == 12.5f && candidate->g(3, 4) == 50.25f && candidate->b(8, 16) == -21.f);

    for (int plane = 0; plane < 3; ++plane) {
        original.copyData(candidate.get());
        require(lookup(*candidate));
        original.copyData(candidate.get());
        float* channels[] = {candidate->r(8), candidate->g(8), candidate->b(8)};
        channels[plane][16] += 1.f;
        require(!lookup(*candidate));
        require(!lookup(original));
        cache.save(original);
    }

    require(!cache.restoreOrPrepare(original, output.get(), output.get()));
    cache.save(original);
    require(!cache.restoreOrPrepare(original, output.get(), input.get()));
    cache.save(original);
    cache.clear();
    require(!cache.restoreOrPrepare(original, output.get(), input.get()));
    require(!lookup(original));
    cache.save(original);
    Imagefloat changed(height, width);
    require(!lookup(changed));
    cache.save(changed);
    require(!lookup(original));
    cache.save(original);
    Imagefloat large(width + 1, height);
    require(!lookup(large));
    cache.save(large);
    require(!lookup(large));
    require(!lookup(original));
    std::cout << "PASS preview conversion hits, abandoned work, channels, profiles, dimensions and memory limit\n";
}
