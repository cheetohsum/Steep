// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "rtengine/image8.h"
#include "rtengine/image16.h"
#include "rtengine/imagefloat.h"
#include "rtengine/rt_math.h"

#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

namespace codec_tests {

inline void checkOutput(int width, int height)
{
    using namespace rtengine;
    Imagefloat image(width, height);
    const float edges[] = {-42.f, -.5f, 0.f, .999f, 127.99f, 128.f, 128.99f, 129.f, 65535.f, 65536.f,
                           std::numeric_limits<float>::quiet_NaN(),
                           std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()};
    // Offset both buffers to catch aligned stores, and retain guards at both ends.
    std::vector<uint16_t> words(width * 3 + 2, 0xfeed);
    std::vector<unsigned char> bytes(width * 3 + 2, 0xd5);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const int i = y * width + x;
            image.r(y, x) = static_cast<float>(i % 65536);
            image.g(y, x) = static_cast<float>((i * 97) % 65536) + .875f;
            image.b(y, x) = edges[i % (sizeof(edges) / sizeof(*edges))];
        }
        image.getScanline(y, bytes.data() + 1, 8);
        image.getScanline(y, reinterpret_cast<unsigned char*>(words.data() + 1), 16);
        int i = 1;
        for (int x = 0; x < width; ++x) {
            for (float value : {image.r(y, x), image.g(y, x), image.b(y, x)}) {
                const auto expected = static_cast<uint16_t>(CLIP(value));
                if (words[i] != expected || bytes[i] != uint16ToUint8Rounded(expected)) {
                    throw std::runtime_error("Integer export packing changed a channel");
                }
                ++i;
            }
        }
        if (words.front() != 0xfeed || words.back() != 0xfeed || bytes.front() != 0xd5 || bytes.back() != 0xd5) {
            throw std::runtime_error("Integer export exceeded the scanline");
        }
    }
}

template<class T>
void checkInput(int samples)
{
    using namespace rtengine;
    constexpr int width = 257;
    const auto format = sizeof(T) == 1 ? IIOSF_UNSIGNED_CHAR : IIOSF_UNSIGNED_SHORT;
    Image8 compact(width, 2);
    Image16 full(width, 2);
    compact.setSampleFormat(format);
    full.setSampleFormat(format);
    std::vector<T> line(width * samples);
    std::vector<unsigned char> rgb(width * 3);
    std::vector<uint16_t> rgb16(width * 3);
    for (int y = 0; y < 2; ++y) {
        for (size_t i = 0; i < line.size(); ++i) {
            line[i] = static_cast<T>(i * 2539 + 771 * y);
        }
        const auto* data = reinterpret_cast<const unsigned char*>(line.data());
        compact.setScanline(y, data, sizeof(T) * 8, samples);
        full.setScanline(y, data, sizeof(T) * 8, samples);
        compact.getScanline(y, rgb.data(), 8);
        full.getScanline(y, reinterpret_cast<unsigned char*>(rgb16.data()), 16);
        for (int i = 0; i < width * 3; ++i) {
            const auto src = line[(i / 3) * samples + (samples == 1 ? 0 : i % 3)];
            const uint16_t expected = sizeof(T) == 1 ? src * 257 : src;
            if (rgb16[i] != expected || rgb[i] != uint16ToUint8Rounded(expected)) {
                throw std::runtime_error("TIFF gray/RGB/RGBA unpack changed a channel");
            }
        }
    }
}

inline void checkScanlines()
{
    for (int width = 1; width <= 65; ++width) {
        checkOutput(width, 2);
    }
    checkOutput(1025, 65);
    for (int samples : {1, 3, 4}) {
        checkInput<uint8_t>(samples);
        checkInput<uint16_t>(samples);
    }
    std::cout << "PASS integer scanlines, clipping, rounding, gray/RGB/RGBA and scalar tails\n";
}

} // namespace codec_tests
