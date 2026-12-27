// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "rtengine/detailcache.h"
#include "rtengine/improcfun.h"
#include "rtengine/labimage.h"
#include "rtengine/procparams.h"

#include <cstring>
#include <iostream>
#include <stdexcept>

inline void checkDetailProcessing()
{
    using namespace rtengine;
    using Tool = DetailCache::Tool;
    DetailCache cache;
    if (cache.track({0., 0., 0}) != Tool::None || cache.track({0., 0., 30}) != Tool::Sharpen) {
        throw std::runtime_error("Unexpected detail cache selection");
    }

    procparams::ProcParams params;
    ImProcFunctions ipf(&params);
    constexpr int width = 127, height = 93;
    LabImage source(width, height), reference(width, height), trial(width, height);
    for (int i = 0; i < width * height * 3; ++i) {
        source.data[i] = float((i * 73 + i / 7) % 36000) - 1200.f;
    }
    auto compare = [&](const char* label, auto apply) {
        reference.CopyFrom(&source);
        trial.CopyFrom(&source);
        apply(reference, nullptr);
        apply(trial, &cache);
        if (std::memcmp(reference.data, trial.data, width * height * 3 * sizeof(float))) {
            throw std::runtime_error(label);
        }
    };

    auto& sharp = params.sharpening;
    sharp.enabled = true;
    sharp.amount = 100;
    sharp.method = "rld";
    sharp.deconviter = 5;
    for (int i = 0; i < 10; ++i) {
        sharp.deconvamount = i * 10;
        if (i == 3) sharp.deconvdamping = 12;
        if (i == 4) sharp.blurradius = .55;
        if (i == 5) sharp.deconvradius = 1.2;
        if (i == 6) sharp.deconviter = 8;
        if (i == 7) source.L[height - 1][width - 1] += 600.f;
        compare("Sharpening differs", [&](LabImage& img, DetailCache* entry) {
            ipf.sharpening(&img, sharp, i == 9, entry);
        });
    }
    params.clarity.enabled = params.texture.enabled = true;
    for (bool texture : {true, false, true}) {
        cache.track({texture ? 6. : 0., texture ? 0. : 6., 90});
        for (int amount : {-50, -10, 0, 10, 40, 55, 70, 100}) {
            params.clarity.amount = params.texture.amount = amount;
            if (amount == 40) source.L[26][63] += 4000.f;
            if (amount == 55) {
                params.texture.radius += 2;
                params.clarity.radius += 3;
            }
            compare("Detail contrast differs", [&](LabImage& img, DetailCache* entry) {
                const double scale = amount >= 70 ? 2. : 1.;
                if (texture) ipf.textureContrast(&img, params.texture, scale, entry);
                else ipf.clarityContrast(&img, params.clarity, scale, entry);
            });
        }
    }
    // Verify that identical data really can hit, including padded rows.
    cache.reset();
    const DetailCache::Key key{width, height, 3.75};
    if (cache.prepare(key, source.L)) throw std::runtime_error("Cold cache hit");
    for (int y = 0; y < height; ++y) cache.captureRow(y, source.L[y], source.a[y]);
    cache.finishCapture();
    if (!cache.prepare(key, source.L)) throw std::runtime_error("Warm cache miss");
    for (int y = 0; y < height; ++y) {
        if (std::memcmp(source.a[y], cache.resultRow(y), width * sizeof(float))) throw std::runtime_error("Restored values differ");
    }
    source.L[height - 1][width - 1] += 1.f;
    if (cache.prepare(key, source.L) || cache.prepare({16000, 16000, 1.}, nullptr)) {
        throw std::runtime_error("Stale or oversized cache hit");
    }

    constexpr int w = 651, h = 423;
    LabImage serial(w, h), parallel(w, h);
    for (int i = 0; i < w * h * 3; ++i) serial.data[i] = float((i * 97) % 40000) - 3000.f;
    parallel.CopyFrom(&serial);
    auto& grade = params.colorGrading;
    grade.enabled = true;
    grade.shadowsHue = 230.;
    grade.shadowsSat = .37;
    grade.midtonesLum = -5.;
    grade.highlightsHue = 32.;
    grade.highlightsSat = .2;
    grade.balance = 23.;
    ipf.colorGrading(&serial, 1, w - 2, 2, h, false);
    ipf.colorGrading(&parallel, 1, w - 2, 2, h, true);
    if (std::memcmp(serial.data, parallel.data, w * h * 3 * sizeof(float))) {
        throw std::runtime_error("Parallel grading differs");
    }
    std::cout << "PASS detail cache, sharpening, texture, clarity and color grading float comparisons\n";
}
