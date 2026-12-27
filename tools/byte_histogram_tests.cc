// SPDX-License-Identifier: GPL-3.0-or-later
#include "rtengine/bytehistogram.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <random>
#include <vector>

namespace {
struct TestGamma {
    mutable int reads = 0;
    float operator[](float sample) const
    {
        ++reads;
        return sample * sample / 65535.f;
    }
};

template<bool WB>
bool check(const std::vector<unsigned char>& data, int width, int shift)
{
    const int height = data.size() / (3 * width);
    using Bins = std::vector<unsigned>;
    Bins expected(65536 >> shift), actual(expected.size());
    TestGamma reference, gamma;
    double sum[3] = {};
    int accepted = 0;
    // Exercise the merge performed by workers on disjoint row ranges.
    rtengine::bytehistogram::Counts counts[2];
    for (int y = 0; y < height; ++y) {
        const auto* row = data.data() + 3 * width * y;
        counts[y % 2].addRow<WB>(row, width);
        for (int x = 0; x < width; ++x) {
            float values[3];
            for (int c = 0; c < 3; ++c) {
                values[c] = row[3 * x + c] * 257;
                expected[static_cast<int>(reference[values[c]]) >> shift] += WB && c == 1 ? 2 : 1;
            }
            if (WB && *std::max_element(values, values + 3) <= 64000.f) {
                for (int c = 0; c < 3; ++c) {
                    sum[c] += values[c];
                }
                ++accepted;
            }
        }
    }
    for (const auto& part : counts) {
        part.accumulate(gamma, shift, actual);
    }
    return actual == expected && gamma.reads <= 512
        && accepted == counts[0].accepted + counts[1].accepted
        && sum[0] == (counts[0].red + counts[1].red) * 257
        && sum[1] == (counts[0].green + counts[1].green) * 257
        && sum[2] == (counts[0].blue + counts[1].blue) * 257;
}
} // namespace

int main()
{
    std::mt19937 rng(341);
    for (int width : {1, 3, 257, 2053}) {
        std::vector<unsigned char> data(width * 3 * 29);
        for (auto& v : data) {
            v = rng() % 256;
        }
        for (size_t i = 0; i < std::min<size_t>(data.size(), 768); ++i) {
            data[i] = i / 3;
        }
        for (int shift : {0, 3, 7}) {
            if (!check<false>(data, width, shift) || !check<true>(data, width, shift)) {
                return 1;
            }
        }
    }
    if (!check<true>({249,249,249, 250,1,0, 2,250,5, 1,0,250, 255,255,255}, 5, 3)) {
        return 1;
    }
    std::cout << "8-bit exposure, weighted WB, highlight rejection and bin merges passed\n";
}
