// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "rtengine/filebytes.h"
#include "rtengine/repairblend.h"
#include "rtengine/utils.h"

#include <glib/gstdio.h>
#include <glibmm/miscutils.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

inline void checkBulkReads(const Glib::ustring& directory)
{
    const auto path = Glib::build_filename(directory, "r\xc3\xa9sum\xc3\xa9-\xe9\x9b\xaa.jxl");
    std::vector<std::uint8_t> bytes(65539);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<std::uint8_t>(i * 43 + i / 19);
    }
    using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
    for (std::size_t size : {bytes.size(), std::size_t(16384), std::size_t(1), std::size_t(0)}) {
        bytes.resize(size);
        {
            File out(g_fopen(path.c_str(), "wb"), &std::fclose);
            if (!out || std::fwrite(bytes.data(), 1, size, out.get()) != size) {
                throw std::runtime_error("Cannot write bulk read fixture");
            }
        }
        if (rtengine::getFileData(path) != bytes) {
            throw std::runtime_error("Unicode file read mismatch");
        }
        for (auto hint : {std::size_t(0), size / 2, size, size + 99}) {
            File file(g_fopen(path.c_str(), "rb"), &std::fclose);
            if (!file || rtengine::fileio::readBytes(file.get(), hint) != bytes) {
                throw std::runtime_error("Short, growing or unsized read mismatch");
            }
        }
    }
    std::cout << "PASS Unicode, empty, unsized and stale file size reads\n";
}

inline void checkWorkingDeltas()
{
    using namespace rtengine;
    const int w = 37, h = 23;
    constexpr int count = w * h;
    using Planes = std::array<std::vector<float>, 3>;
    Planes source, change, expected, result;
    for (auto* planes : {&source, &change, &expected, &result}) {
        for (auto& v : *planes) {
            v.resize(count);
        }
    }
    using Profile = std::unique_ptr<void, decltype(&cmsCloseProfile)>;
    using Transform = std::unique_ptr<void, decltype(&cmsDeleteTransform)>;
    Profile input(cmsCreate_sRGBProfile(), &cmsCloseProfile);
    Profile working(cmsCreateXYZProfile(), &cmsCloseProfile);
    Transform transform(cmsCreateTransform(input.get(), TYPE_RGB_FLT, working.get(), TYPE_XYZ_FLT,
                                          INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE | cmsFLAGS_NOOPTIMIZE),
                        &cmsDeleteTransform);
    if (!transform) {
        throw std::runtime_error("Cannot build nonlinear transform");
    }
    for (const int active : {0, 1, 36, 37, 38, 196, 638, 639, count}) {
        Imagefloat before(w, h), after(w, h);
        for (int i = 0; i < count; ++i) {
            int y = i / w, x = i % w;
            for (int c = 0; c < 3; ++c) {
                source[c][i] = float((i * 307 + c * 9407) % 70001) - 777.5f;
                change[c][i] = (i * 113) % count < active && i % 3 == c ? float(131 - 3 * i) : 0.f;
            }
            before.r(y, x) = source[0][i]; before.g(y, x) = source[1][i]; before.b(y, x) = source[2][i];
            after.r(y, x) = source[0][i] + change[0][i];
            after.g(y, x) = source[1][i] + change[1][i];
            after.b(y, x) = source[2][i] + change[2][i];
        }
        const auto convert = [&](Imagefloat& image) {
            image.normalizeFloatTo1();
            image.ExecCMSTransform(transform.get());
            image.normalizeFloatTo65535();
        };
        convert(before);
        convert(after);
        for (int i = 0; i < count; ++i) {
            const int y = i / w, x = i % w;
            expected[0][i] = after.r(y,x) - before.r(y,x);
            expected[1][i] = after.g(y,x) - before.g(y,x);
            expected[2][i] = after.b(y,x) - before.b(y,x);
        }
        for (bool pointwise : {false, true}) {
            for (auto& channel : result) {
                std::fill(channel.begin(), channel.end(), -1.f);
            }
            int processed = 0;
            if (!repaircolor::workingDelta(w, h, pointwise,
                    {source[0].data(), source[1].data(), source[2].data()},
                    {change[0].data(), change[1].data(), change[2].data()},
                    {result[0].data(), result[1].data(), result[2].data()},
                    [&](Imagefloat& image) {
                        processed += image.getWidth() * image.getHeight();
                        convert(image);
                    })) {
                throw std::runtime_error("Cannot allocate repair test image");
            }
            const int rows = pointwise && active < count - count / 4 ? (active + w - 1) / w : h;
            if (processed != rows * 2 * w) {
                throw std::runtime_error("Unexpected repair coverage");
            }
            for (int c = 0; c < 3; ++c) {
                if (std::memcmp(result[c].data(), expected[c].data(), count * sizeof(float))) {
                    throw std::runtime_error("Working-space repair delta mismatch");
                }
            }
        }
    }
    std::cout << "PASS 18 sparse and dense repair delta comparisons at float precision\n";
}
