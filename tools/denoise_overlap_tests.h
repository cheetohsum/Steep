// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "rtengine/denoisedct.h"
#include "rtengine/denoiseoverlap.h"

#include <array>
#include <stdexcept>
#include <vector>

// Compare both transforms independently with the previous FFTW definitions.
// A round trip alone could hide a mirrored axis or a scaling error.
inline void checkDenoiseDct()
{
    constexpr int n = 64;
    constexpr int count = n * n;
    rtengine::DenoiseDct<n> dct;
    alignas(64) float input[count], reference[count], actual[count];

    auto checkError = [&](const float* expected, float scale) {
        double error = 0.0;
        double energy = 0.0;
        for (int k = 0; k < count; ++k) {
            const double d = actual[k] * scale - expected[k];
            error += d * d;
            energy += double(expected[k]) * expected[k];
        }
        if (!(error <= 1.e-12 * energy)) {
            throw std::runtime_error("Denoise DCT relative RMS error exceeds 1 ppm");
        }
    };

    for (bool inverse : {false, true}) {
        const auto kind = inverse ? FFTW_REDFT01 : FFTW_REDFT10;
        fftwf_plan plan = fftwf_plan_r2r_2d(n, n, input, reference, kind, kind, FFTW_ESTIMATE | FFTW_PRESERVE_INPUT);
        if (!plan) {
            throw std::runtime_error("Could not plan reference DCT");
        }
        for (int scene = 0; scene < 6; ++scene) {
            for (int k = 0; k < count; ++k) {
                const int x = k % n;
                const int y = k / n;
                switch (scene) {
                    case 0: input[k] = 0.f; break;
                    case 1: input[k] = 32768.f; break;
                    case 2: input[k] = (x == 7 && y == 15) ? 65535.f : 0.f; break;
                    case 3: input[k] = (x + y) % 2 ? -100.f : 100.f; break;
                    case 4: input[k] = x > 2 * y ? 65535.f : -1024.f; break;
                    default: input[k] = (k * 379 + x * y * 19) % 65536 - 32768; break;
                }
            }
            std::copy_n(input, count, actual);
            fftwf_execute(plan);
            if (inverse) {
                dct.transform<true>(actual);
            } else {
                dct.transform<false>(actual);
            }
            checkError(reference, 1.f);
            if (!inverse) {
                dct.transform<true>(actual);
                checkError(input, 1.f / (4 * count));
            }
        }
        fftwf_destroy_plan(plan);
    }
}

inline void checkDenoiseOverlap()
{
    constexpr int size = 64;
    constexpr int step = 25;
    std::array<std::array<float, size>, size> in, out;
    for (int i = 0; i < size; ++i) {
        for (int j = 0; j < size; ++j) {
            in[i][j] = ((i * 3 + j * 13) % 59 + 1) / 60.f;
            out[i][j] = ((i * 17 + j * 7) % 47 + 1) / 48.f;
        }
    }

    rtengine::DenoiseOverlap<size, step, 1> weights;
    for (int h : {1, 25, 63, 64, 88, 89, 90, 355}) {
        for (int w : {1, 14, 24, 25, 26, 64, 89, 90, 1024}) {
            weights.init(w, h, in, out);
            std::vector<float> reference(w * h, 0.f);
            // Reproduce the old single-worker full-frame accumulation.
            for (int top = -step; top < h; top += step) {
                for (int i = 0; i < size; ++i) {
                    if (top + i < 0 || top + i >= h) {
                        continue;
                    }
                    for (int left = -step; left < w; left += step) {
                        for (int j = 0; j < size; ++j) {
                            if (left + j >= 0 && left + j < w) {
                                reference[(top + i) * w + left + j] += in[i][j] * out[i][j];
                            }
                        }
                    }
                }
            }
            for (int y = 0; y < h; ++y) {
                if (!std::equal(weights[y], weights[y] + w, reference.data() + y * w)) {
                    throw std::runtime_error("DCT overlap weights changed at a tile boundary");
                }
            }
        }
    }
}
