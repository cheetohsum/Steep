// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <lcms2.h>

#include "alignedbuffer.h"

namespace rtengine {
namespace repaircolor {

// Both directions use TYPE_RGB_FLT and cmsFLAGS_NOCACHE. Pack a complete
// row before writing it back so the inverse transform can run in place.
// Keep division before LCMS and multiplication after it in the same order
// as the Imagefloat path, including for negative and above-white values.
inline bool transform(cmsHTRANSFORM profile, int width, int height,
                      const float* srcR, const float* srcG, const float* srcB,
                      float* dstR, float* dstG, float* dstB)
{
    bool ok = true;
#ifdef _OPENMP
    #pragma omp parallel reduction(&&:ok)
#endif
    {
        AlignedBuffer<float> row(std::size_t(width) * 3);
#ifdef _OPENMP
        #pragma omp for schedule(dynamic, 16)
#endif
        for (int y = 0; y < height; ++y) {
            if (!row.data) {
                ok = false;
                continue;
            }

            const std::size_t base = std::size_t(y) * width;
            float* p = row.data;
            for (int x = 0; x < width; ++x) {
                *p++ = srcR[base + x] / 65535.f;
                *p++ = srcG[base + x] / 65535.f;
                *p++ = srcB[base + x] / 65535.f;
            }

            cmsDoTransform(profile, row.data, row.data, width);
            p = row.data;
            for (int x = 0; x < width; ++x) {
                dstR[base + x] = *p++ * 65535.f;
                dstG[base + x] = *p++ * 65535.f;
                dstB[base + x] = *p++ * 65535.f;
            }
        }
    }
    return ok;
}

} // namespace repaircolor
} // namespace rtengine
