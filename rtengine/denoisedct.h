// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cmath>
#include <new>

#include <fftw3.h>

namespace rtengine {

// A separable DCT-II / DCT-III with FFTW's unnormalised REDFT10/01 scaling.
// Plan one block geometry, independent of tile widths and worker count.
// Each execution owns its scratch space. Construct and destroy under fftwMutex.
template<int N>
class DenoiseDct {
    static_assert(N > 0 && N % 2 == 0, "DCT length must be even");
    static constexpr int half = N / 2;

    fftwf_plan forward;
    fftwf_plan inverse;
    float cosine[half + 1];
    float sine[half + 1];

    // Even samples in ascending order followed by odd samples in reverse.
    static int permute(int i)
    {
        return i < half ? 2 * i : 2 * (N - i) - 1;
    }

public:
    DenoiseDct()
    {
        alignas(64) float signal[N][N];
        alignas(64) fftwf_complex spectrum[half + 1][N];
        const int length = N;
        constexpr unsigned flags = FFTW_ESTIMATE | FFTW_DESTROY_INPUT;
        forward = fftwf_plan_many_dft_r2c(1, &length, N, *signal, nullptr, N, 1, *spectrum, nullptr, N, 1, flags);
        inverse = fftwf_plan_many_dft_c2r(1, &length, N, *spectrum, nullptr, N, 1, *signal, nullptr, N, 1, flags);
        if (!forward || !inverse) {
            if (forward) {
                fftwf_destroy_plan(forward);
            }
            if (inverse) {
                fftwf_destroy_plan(inverse);
            }
            throw std::bad_alloc();
        }

        for (int k = 0; k <= half; ++k) {
            const double angle = 1.5707963267948966 * k / N;
            cosine[k] = std::cos(angle);
            sine[k] = std::sin(angle);
        }
    }

    DenoiseDct(const DenoiseDct&) = delete;
    DenoiseDct& operator=(const DenoiseDct&) = delete;

    ~DenoiseDct()
    {
        fftwf_destroy_plan(forward);
        fftwf_destroy_plan(inverse);
    }

    template<bool Inverse>
    void transform(float* block) const
    {
        alignas(64) float signal[N][N];
        alignas(64) fftwf_complex spectrum[half + 1][N];

        // Transform all columns together. Transposing after each pass
        // applies the same operation to rows and restores the original axes.
        for (int pass = 0; pass < 2; ++pass) {
            if (!Inverse) {
                for (int i = 0; i < N; ++i) {
                    for (int j = 0; j < N; ++j) {
                        signal[i][j] = block[permute(i) * N + j];
                    }
                }
                fftwf_execute_dft_r2c(forward, *signal, *spectrum);

                // Rotate each conjugate pair by pi*k/(2*N). DC and
                // Nyquist are real and have no separate partner.
                for (int j = 0; j < N; ++j) {
                    signal[0][j] = 2.f * spectrum[0][j][0];
                    signal[half][j] = 2.f * cosine[half] * spectrum[half][j][0];
                }
                for (int k = 1; k < half; ++k) {
                    for (int j = 0; j < N; ++j) {
                        const float re = spectrum[k][j][0];
                        const float im = spectrum[k][j][1];
                        signal[k][j] = 2.f * (cosine[k] * re + sine[k] * im);
                        signal[N - k][j] = 2.f * (sine[k] * re - cosine[k] * im);
                    }
                }
            } else {
                for (int j = 0; j < N; ++j) {
                    spectrum[0][j][0] = block[j];
                    spectrum[0][j][1] = 0.f;
                    spectrum[half][j][0] = 2.f * cosine[half] * block[half * N + j];
                    spectrum[half][j][1] = 0.f;
                }
                for (int k = 1; k < half; ++k) {
                    for (int j = 0; j < N; ++j) {
                        const float lo = block[k * N + j];
                        const float hi = block[(N - k) * N + j];
                        spectrum[k][j][0] = cosine[k] * lo + sine[k] * hi;
                        spectrum[k][j][1] = sine[k] * lo - cosine[k] * hi;
                    }
                }
                fftwf_execute_dft_c2r(inverse, *spectrum, *signal);
            }

            for (int i = 0; i < N; ++i) {
                for (int j = 0; j < N; ++j) {
                    block[j * N + (Inverse ? permute(i) : i)] = signal[i][j];
                }
            }
        }
    }
};

} // namespace rtengine
