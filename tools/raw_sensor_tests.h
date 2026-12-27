// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "rtengine/rawsensorops.h"

#include <array>
#include <cstring>
#include <iostream>
#include <limits>
#include <vector>

namespace {

bool checkRawZeros()
{
    // Cover 16-sample groups, 32/64-bit bitmap boundaries and unaligned rows.
    for (int width = 1; width <= 131; ++width) {
        rtengine::PixelsMap actual(width, 7);
        std::vector<float> samples(width + 1);
        auto* row = samples.data() + 1;
        for (int y = 0; y < 7; ++y) {
            int expected = 0;
            for (int x = 0; x < width; ++x) {
                row[x] = static_cast<float>(x + 1);
                if (y == 1 || (y == 2 && x % 3 == 1) || (y == 3 && x == width - 1)
                    || (y == 4 && x % 16 == 15) || (y == 5 && x % 16 == 0)) {
                    row[x] = (x & 1) ? 0.f : -0.f;
                } else if (y == 6) {
                    row[x] = (x & 1) ? std::numeric_limits<float>::quiet_NaN() : -1.f;
                }
                expected += row[x] == 0.f;
                if (x % 11 == 0) {
                    actual.set(x, y);
                }
            }
            if (rtengine::rawops::markZeroSamples(row, width, y, actual) != expected) {
                std::cerr << "Incorrect zero sample count at width " << width << '\n';
                return false;
            }
            for (int x = 0; x < width; ++x) {
                if (actual.get(x, y) != (x % 11 == 0 || row[x] == 0.f)) {
                    std::cerr << "Incorrect zero map at " << x << ", " << y << '\n';
                    return false;
                }
            }
        }
    }
    return true;
}

template<bool XTrans>
bool checkRawScale()
{
    const int pattern[6][6] = {
        {1, 0, 1, 1, 2, 1}, {2, 1, 2, 0, 1, 0}, {1, 0, 1, 1, 2, 1},
        {1, 2, 1, 1, 0, 1}, {0, 1, 0, 2, 1, 2}, {1, 2, 1, 1, 0, 1}
    };
    const float black[] = {58.75f, 64.25f, 57.25f, 63.75f};
    const float gain[] = {4.71f, 2.328f, 4.21f, 2.245f};
    for (int w = 1; w <= 53; ++w) {
        for (int left = 0; left < 6; ++left) {
            float high[] = {0.f, 5.f, 3000.f};
            float directHigh[] = {0.f, 5.f, 3000.f};
            float expected[] = {0.f, 5.f, 3000.f};
            for (int y = 0; y < 6; ++y) {
                auto channel = [&](int i) {
                    const int x = left + i;
                    return XTrans ? pattern[y][x % 6] : (x & 1) + (y & 1);
                };
                std::array<float, 65> actual{};
                for (int x = 0; x < w; ++x) {
                    actual[left + x] = float((y * 59 + x * 67) % 173) * 18.17f - 300.f;
                }
                if (w > 3) {
                    actual[left + 2] = std::numeric_limits<float>::quiet_NaN();
                    actual[left + 3] = black[channel(3)];
                }
                if (w > 4) {
                    actual[left + w - 1] = 65535.f; // preserve over-range highlights
                }
                auto reference = actual;
                for (int x = 0; x < w; ++x) {
                    const int c = channel(x);
                    const int b = !XTrans && c == 1 && !(y & 1) ? 3 : c;
                    const float v = std::max(0.f, reference[left + x] - black[b]) * gain[b];
                    reference[left + x] = v;
                    expected[c] = std::max(expected[c], v);
                }
                const auto input = actual;
                auto direct = actual;
                std::fill_n(direct.data() + left, w, -1.f);
                rtengine::rawops::scaleRow<XTrans>(actual.data() + left, direct.data() + left, w, y,
                                                   channel, black, gain, directHigh);
                const bool sourceChanged = std::memcmp(input.data(), actual.data(), sizeof(float) * actual.size());
                rtengine::rawops::scaleRow<XTrans>(actual.data() + left, w, y, channel, black, gain, high);
                if (sourceChanged || std::memcmp(reference.data(), direct.data(), sizeof(float) * direct.size())
                    || std::memcmp(directHigh, expected, sizeof(directHigh))
                    || std::memcmp(reference.data(), actual.data(), sizeof(float) * actual.size())
                    || std::memcmp(high, expected, sizeof(high))) {
                    std::cerr << "RAW level mismatch at " << left << ", " << y << " width " << w << '\n';
                    return false;
                }
            }
        }
    }
    return true;
}

bool checkRawPlanes()
{
    constexpr int left = 3, top = 2;
    constexpr float gain = 3.21875f;
    constexpr int sentinel = -149;
    for (int w : {1, 3, 4, 5, 31, 32, 33, 64, 65}) {
        for (int h : {1, 2, 4, 7, 31, 32, 34, 63, 65}) {
            std::vector<std::vector<float>> src(top + h, std::vector<float>(left + w));
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    src[top + y][left + x] = x == 1 ? -0.f : (x * 1753 + y * 741) % 26000 - 1451.25f;
                }
            }
            for (int rotation : {0, 90, 270}) {
                for (bool clip : {false, true}) {
                    const int stride = (rotation ? h : w) + 2;
                    std::vector<float> data(stride * (rotation ? w : h), sentinel);
                    auto ref = data;
                    auto dest = [&](int y) { return data.data() + y * stride + 1; };
                    for (int y = 0; y < h; ++y) {
                        for (int x = 0; x < w; ++x) {
                            const float v = (0.f + src[top + y][left + x]) * gain;
                            const int row = rotation == 90 ? x : rotation == 270 ? w - x - 1 : y;
                            const int col = rotation == 90 ? h - y - 1 : rotation == 270 ? y : x;
                            ref[row * stride + col + 1] = clip ? std::max(0.f, std::min(v, 65535.f)) : v;
                        }
                        if (!rotation) {
                            rtengine::rawops::gainRow(src[top + y].data() + left, dest(y), w, gain, clip);
                        }
                    }
                    if (rotation) {
                        std::vector<const float*> rows;
                        for (const auto& row : src) {
                            rows.push_back(row.data());
                        }
                        for (int x = 0; x < w; x += rtengine::rawops::stripWidth) {
                            rtengine::rawops::rotateStrip(rows, dest, left, top, w, h, x, gain, clip, rotation == 90);
                        }
                    }
                    if (std::memcmp(data.data(), ref.data(), data.size() * sizeof(float))) {
                        std::cerr << "RAW plane mismatch " << w << " x " << h << " rotation " << rotation << '\n';
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

} // namespace
