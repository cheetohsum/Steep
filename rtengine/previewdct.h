#pragma once
#include <cmath>
#include <vector>
#include <fftw3.h>
#ifdef _OPENMP
#include <omp.h>
#endif

namespace rtengine {
namespace previewdct {

// Large prime factors can make FFTW's real cosine transform very slow.
// For previews, factor the same DCT into a complex FFT of the even samples
// followed by the reversed odd samples. No padding or change of field of view.
inline bool slowRowLength(int width)
{
    // FFTW already handles odd widths such as 1039 efficiently.
    if (width < 512 || (width & 1)) {
        return false;
    }
    for (int d = 2; d < 128; ++d) {
        while (width % d == 0) {
            width /= d;
        }
    }
    return width > 1;
}

class PreviewRows
{
    const int width;
    const int stride;
    const int threads;
    std::vector<float> cosine, sine;
    fftwf_complex* buffer;
    fftwf_plan plan;

public:
    PreviewRows(int w, int team)
        : width(w), stride((w + 15) & ~15), threads(team), cosine(w), sine(w),
          buffer(fftwf_alloc_complex(static_cast<size_t>(stride) * team)),
          plan(buffer ? fftwf_plan_dft_1d(w, buffer, buffer, FFTW_FORWARD, FFTW_ESTIMATE) : nullptr)
    {
        for (int k = 0; k < w; ++k) {
            const double phase = 3.14159265358979323846 * k / (2.0 * w);
            cosine[k] = std::cos(phase);
            sine[k] = std::sin(phase);
        }
    }
    PreviewRows(const PreviewRows&) = delete;
    PreviewRows& operator=(const PreviewRows&) = delete;

    ~PreviewRows()
    {
        if (plan) {
            fftwf_destroy_plan(plan);
        }
        fftwf_free(buffer);
    }
    bool valid() const { return plan != nullptr; }

    template<bool columns = false>
    void apply(float* plane, int height, bool inverse) const
    {
#ifdef _OPENMP
        #pragma omp parallel for num_threads(threads) schedule(static) if (threads > 1)
#endif
        for (int y = 0; y < height; ++y) {
            auto* row = plane + (columns ? y : static_cast<size_t>(y) * width);
            const size_t pitch = columns ? height : 1;
            auto* z = buffer;
#ifdef _OPENMP
            z += omp_get_thread_num() * stride;
#endif
            if (inverse) {
                // Conjugate the spectrum to reuse the forward plan. Taking
                // the real part gives the unnormalised REDFT01 (2N round trip).
                z[0][0] = row[0];
                z[0][1] = 0.f;
                for (int k = 1; k < width; ++k) {
                    z[k][0] = row[k * pitch] * cosine[k] + row[(width - k) * pitch] * sine[k];
                    z[k][1] = row[(width - k) * pitch] * cosine[k] - row[k * pitch] * sine[k];
                }
            } else {
                for (int x = 0; x < width; ++x) {
                    const int j = (x & 1) ? width - 1 - x / 2 : x / 2;
                    z[j][0] = row[x * pitch];
                    z[j][1] = 0.f;
                }
            }
            fftwf_execute_dft(plan, z, z);
            if (inverse) {
                for (int x = 0; x < width; ++x) {
                    row[x * pitch] = z[(x & 1) ? width - 1 - x / 2 : x / 2][0];
                }
            } else {
                for (int k = 0; k < width; ++k) {
                    row[k * pitch] = 2.f * (z[k][0] * cosine[k] + z[k][1] * sine[k]);
                }
            }
        }
    }
};

} // namespace previewdct
} // namespace rtengine
