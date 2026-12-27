// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "rtengine/imagefloat.h"
#include "rtengine/repaircolor.h"
#include "rtengine/subjectmodelusage.h"

#include <array>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

inline void checkSubjectUsage()
{
    using namespace rtengine;
    using DE = procparams::DoubleExposureParams;
    auto params = std::make_unique<procparams::ProcParams>();
    const auto expect = [&](bool required) {
        if (needsSubjectModel(*params) != required) {
            throw std::runtime_error("Unexpected subject model requirement");
        }
    };
    auto& de = params->doubleExposure;
    de.enabled = true;
    expect(false);
    de.layers.resize(3);
    auto& middle = de.layers[1];
    middle.asEdited = true;
    expect(false); // partner sidecar has its own parameter check
    for (auto mask : {DE::MaskClass::SUBJECT, DE::MaskClass::SKY, DE::MaskClass::POINTS}) {
        middle.maskClass = mask;
        middle.enabled = false;
        expect(false);
        middle.enabled = true;
        expect(true);
    }
    middle.maskClass = DE::MaskClass::OFF;
    middle.depthEnabled = true;
    expect(true);
    de.enabled = false;
    expect(false);
    params->lensBlur.enabled = true;
    expect(true);
    params->lensBlur.enabled = false;
    params->locallab.spots.resize(2);
    params->locallab.spots.back().useAIMask = true;
    params->locallab.enabled = false;
    expect(false);
    params->locallab.enabled = true;
    expect(true);
    std::cout << "PASS subject model gating, muted layers, depth, local masks and lens blur\n";
}

inline void checkRepairColor()
{
    using namespace rtengine;
    using Profile = std::unique_ptr<void, decltype(&cmsCloseProfile)>;
    using Transform = std::unique_ptr<void, decltype(&cmsDeleteTransform)>;
    Profile input(cmsCreate_sRGBProfile(), &cmsCloseProfile);
    const cmsCIExyYTRIPLE primaries = {{0.64,0.33,1}, {0.30,0.60,1}, {0.15,0.06,1}};
    std::unique_ptr<cmsToneCurve, decltype(&cmsFreeToneCurve)> linear(cmsBuildGamma(nullptr, 1.), &cmsFreeToneCurve);
    cmsToneCurve* curves[] = {linear.get(), linear.get(), linear.get()};
    Profile working(cmsCreateRGBProfile(cmsD50_xyY(), &primaries, curves), &cmsCloseProfile);
    if (!input || !linear || !working) {
        throw std::runtime_error("Cannot create repair profiles");
    }
    for (const int width : {1, 3, 8, 31, 513}) {
        constexpr int height = 37;
        const std::size_t count = std::size_t(width) * height;
        using Planes = std::array<std::vector<float>, 3>;
        Planes original, mapped;
        for (std::size_t c = 0; c < 3; ++c) {
            original[c].resize(count);
            mapped[c].resize(count);
            for (std::size_t i = 0; i < count; ++i) {
                original[c][i] = float((i * 45123 + c * 7651) % 70103) - 1357.75f;
            }
        }
        for (bool inverse : {false, true}) {
            Transform profile(cmsCreateTransform(inverse ? working.get() : input.get(), TYPE_RGB_FLT,
                                                inverse ? input.get() : working.get(), TYPE_RGB_FLT,
                                                INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE | cmsFLAGS_NOOPTIMIZE),
                              &cmsDeleteTransform);
            if (!profile) {
                throw std::runtime_error("Cannot create repair transform");
            }
            const auto& source = inverse ? mapped : original;
            Imagefloat reference(width, height);
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    const int i = y * width + x;
                    reference.r(y, x) = source[0][i] / 65535.f;
                    reference.g(y, x) = source[1][i] / 65535.f;
                    reference.b(y, x) = source[2][i] / 65535.f;
                }
            }
            reference.ExecCMSTransform(profile.get());
            if (!repaircolor::transform(profile.get(), width, height,
                                        source[0].data(), source[1].data(), source[2].data(),
                                        mapped[0].data(), mapped[1].data(), mapped[2].data())) {
                throw std::runtime_error("Repair color conversion failed");
            }
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    const int i = y * width + x;
                    const float expected[] = {reference.r(y,x) * 65535.f, reference.g(y,x) * 65535.f,
                                              reference.b(y,x) * 65535.f};
                    for (int c = 0; c < 3; ++c) {
                        if (std::memcmp(&expected[c], &mapped[c][i], sizeof(float))) {
                            throw std::runtime_error("Repair ICC float mismatch");
                        }
                    }
                }
            }
        }
    }
    std::cout << "PASS all forward and in-place inverse repair ICC float samples\n";
}
