// SPDX-License-Identifier: GPL-3.0-or-later
// Compare both X-Trans fast paths with the original scalar neighborhood loop.
#include "rtengine/xtransfast.h"

#include <chrono>
#include <cstring>
#include <iostream>
#include <random>
#include <vector>

namespace {

template<bool Blend>
void reference(const int (&pattern)[6][6], int y, int begin, int end,
               const float* above, const float* raw, const float* below,
               float* red, float* green, float* blue, const float* blend)
{
    const float* src[] = {above, raw, below};
    const float weight[][3] = {{.25f, .5f, .25f}, {.5f, 0.f, .5f}, {.25f, .5f, .25f}};
    const auto color = [&](int r, int c) { return pattern[r % 6][c % 6]; };
    for (int x = begin; x < end; ++x) {
        float sum[3] = {};
        for (int v = -1; v <= 1; ++v) {
            for (int h = -1; h <= 1; ++h) {
                sum[color(y + v, x + h)] += src[v + 1][x + h] * weight[v + 1][h + 1];
            }
        }
        switch (color(y, x)) {
        case 0:
            sum[0] = raw[x];
            sum[1] *= .5f;
            break;
        case 1:
            sum[1] = raw[x];
            if (color(y, x - 1) != color(y, x + 1)) {
                sum[0] *= 1.3333333f;
                sum[2] *= 1.3333333f;
            }
            break;
        case 2:
            sum[1] *= .5f;
            sum[2] = raw[x];
            break;
        }
        red[x] = Blend ? rtengine::intp(blend[x], red[x], sum[0]) : sum[0];
        green[x] = Blend ? rtengine::intp(blend[x], green[x], sum[1]) : sum[1];
        blue[x] = Blend ? rtengine::intp(blend[x], blue[x], sum[2]) : sum[2];
    }
}

template<bool Blend>
bool check(int width, int height, int dy, int dx, bool bench)
{
    const int sensor[6][6] = {
        {1, 2, 1, 1, 0, 1}, {0, 1, 0, 2, 1, 2}, {1, 2, 1, 1, 0, 1},
        {1, 0, 1, 1, 2, 1}, {2, 1, 2, 0, 1, 0}, {1, 0, 1, 1, 2, 1}
    };
    int pattern[6][6];
    for (int y = 0; y < 6; ++y) {
        for (int x = 0; x < 6; ++x) {
            pattern[y][x] = sensor[(y + dy) % 6][(x + dx) % 6];
        }
    }
    const rtengine::FastXTrans filter(pattern);
    const int size = width * height;
    std::vector<float> raw(size), mix(size), expected(3 * size);
    std::mt19937 rng(17);
    std::uniform_real_distribution<float> sample(-65535.f, 130000.f);
    for (float& f : raw) f = sample(rng);
    for (float& f : expected) f = sample(rng);
    for (float& f : mix) f = (rng() % 9) * .125f;
    auto actual = expected;
    const int pad = Blend ? 8 : 1;
    for (int pass = 0; pass < 2; ++pass) {
        const auto start = std::chrono::steady_clock::now();
        for (int y = pad; y < height - pad; ++y) {
            const float* src = raw.data() + y * width;
            float* r = (pass ? actual : expected).data() + y * width;
            const float* mask = mix.data() + y * width;
            if (pass) {
                filter.row<Blend>(y, pad, width - pad, src - width, src, src + width,
                                  r, r + size, r + 2 * size, Blend ? mask : nullptr);
            } else {
                reference<Blend>(pattern, y, pad, width - pad, src - width, src, src + width,
                                 r, r + size, r + 2 * size, mask);
            }
        }
        if (bench) {
            const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - start;
            std::cout << "blend=" << Blend << (pass ? " cached=" : " reference=") << elapsed.count() << " ms\n";
        }
    }
    return std::memcmp(actual.data(), expected.data(), 3 * size * sizeof(float)) == 0;
}

} // namespace

int main(int argc, char** argv)
{
    for (int dy = 0; dy < 6; ++dy) {
        for (int dx = 0; dx < 6; ++dx) {
            for (int width : {3, 16, 17, 42, 127, 258}) {
                if (!check<false>(width, 31, dy, dx, false) || !check<true>(width, 31, dy, dx, false)) {
                    std::cerr << "X-Trans mismatch at " << dy << ',' << dx << " width " << width << '\n';
                    return 1;
                }
            }
        }
    }
    if (argc == 2 && !std::strcmp(argv[1], "--bench")) {
        if (!check<false>(6232, 1024, 0, 0, true) || !check<true>(6232, 1024, 0, 0, true)) return 1;
    }
    std::cout << "X-Trans fast and dual interpolation match across all phases\n";
}
