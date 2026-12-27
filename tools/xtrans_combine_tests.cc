// SPDX-License-Identifier: GPL-3.0-or-later
// X-Trans direction selection against the original per-pixel average.
#include "rtengine/xtranscombine.h"
#include "raw_sensor_tests.h"

#include <array>
#include <cstring>
#include <iostream>
#include <random>

namespace {
constexpr int size = 114;
float rgb[8][size][size][3];
uint8_t score[8][size][size];
uint8_t threshold[size];

// Match the actual tile loop, including the shortest final tile and a
// full-sized final tile with an expanded output range.
bool testBoundary(int directions, int top, int left, int height, int width, uint8_t poison)
{
    const int rows = std::min(size, height - top - 3);
    const int cols = std::min(size, width - left - 3);
    const bool bottom = height - top < size + 4;
    const bool right = width - left < size + 4;
    const auto sample = [](int d, int y, int x) { return (7 * d + 3 * y + x) % 10; };
    std::memset(score, poison, sizeof(score));
    for (int d = 0; d < directions; ++d) {
        for (int y = 6; y < rows - 6; ++y) {
            for (int x = 6; x < cols - 6; ++x) {
                score[d][y][x] = sample(d, y, x);
            }
        }
    }
    rtengine::xtrans::extendHomogeneity(score, directions, rows, cols, top < 8, left < 8, bottom, right);

    // Check the union of all 5x5 windows, including every corner.
    const int endY = (bottom ? height - top + 2 : rows) - 8;
    const int endX = (right ? width - left + 2 : cols) - 8;
    for (int d = 0; d < directions; ++d) {
        for (int y = std::min(top, 8) - 2; y < endY + 2; ++y) {
            for (int x = std::min(left, 8) - 2; x < endX + 2; ++x) {
                if (score[d][y][x] != sample(d, std::max(6, std::min(y, rows - 7)), std::max(6, std::min(x, cols - 7)))) {
                    return false;
                }
            }
        }
    }
    return true;
}

template<int directions>
bool test(std::mt19937& rng, int start, int end, int trial)
{
    std::uniform_real_distribution<float> sample(-50000.f, 120000.f);
    const int row = trial % size;
    std::array<std::array<float, size>, 3> expected;
    for (auto& plane : expected) {
        plane.fill(-7.f);
    }
    auto actual = expected;

    for (int x = start; x < end; ++x) {
        uint8_t hm[8] = {};
        uint8_t best = 0;
        for (int d = 0; d < directions; ++d) {
            for (float& channel : rgb[d][row][x]) {
                channel = sample(rng);
            }
            // Exercise the all-zero, tied, and high unsigned score cases.
            hm[d] = score[d][row][x] = x % 7 == 0 ? 0 : x % 5 == 0 ? 255 : rng() % 256;
            best = std::max(best, hm[d]);
        }
        threshold[x] = best - (best >> 3);
        for (int d = 4; d < directions; ++d) {
            if (hm[d - 4] < hm[d]) {
                hm[d - 4] = 0;
            } else if (hm[d - 4] > hm[d]) {
                hm[d] = 0;
            }
        }

        float sum[4] = {};
        for (int d = 0; d < directions; ++d) {
            if (hm[d] >= threshold[x]) {
                for (int k = 0; k < 3; ++k) {
                    sum[k] += rgb[d][row][x][k];
                }
                ++sum[3];
            }
        }
        for (int k = 0; k < 3; ++k) {
            expected[k][x] = std::max(0.f, sum[k] / sum[3]);
        }
    }
    rtengine::xtrans::combineRow<directions>(rgb, score, threshold, row, start, end,
        actual[0].data(), actual[1].data(), actual[2].data());
    for (int k = 0; k < 3; ++k) {
        if (std::memcmp(actual[k].data(), expected[k].data(), size * sizeof(float))) {
            return false;
        }
    }
    return true;
}
} // namespace

int main()
{
    if (!checkRawZeros() || !checkRawScale<true>() || !checkRawScale<false>() || !checkRawPlanes()) {
        return 1;
    }
    std::cout << "RAW zero detection, level scaling, full-size extraction and rotated planes passed\n";
    for (int top : {3, 3 + size - 16}) {
        for (int left : {3, 3 + size - 16}) {
            for (int h : {20, 51, size + 3, size + 4}) {
                for (int w : {20, 67, size + 3, size + 4}) {
                    for (int directions : {4, 8}) {
                        if (!testBoundary(directions, top, left, top + h, left + w, 0xff)
                            || !testBoundary(directions, top, left, top + h, left + w, 0x55)) {
                            std::cerr << "X-Trans boundary mismatch at " << top << ", " << left
                                      << " with " << w << " x " << h << " remaining\n";
                            return 1;
                        }
                    }
                }
            }
        }
    }
    std::mt19937 rng(3197);
    for (int start : {3, 8}) {
        for (int end = start; end <= size; ++end) {
            if (!test<4>(rng, start, end, end) || !test<8>(rng, start, end, end)) {
                std::cerr << "X-Trans direction mismatch in [" << start << ", " << end << ")\n";
                return 1;
            }
        }
    }
    std::cout << "X-Trans 4/8 directions, ties, clipping and partial tiles passed\n";
}
