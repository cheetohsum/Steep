// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "rt_math.h"

namespace rtengine {

// Extend each side of the repeating sensor pattern by one cell. A 3x3
// neighborhood can then be read without wrapping nine separate coordinates.
class FastXTrans {
    int color[8][8];

public:
    explicit FastXTrans(const int (&pattern)[6][6])
    {
        for (int y = 0; y < 8; ++y) {
            for (int x = 0; x < 8; ++x) {
                color[y][x] = pattern[(y + 5) % 6][(x + 5) % 6];
            }
        }
    }

    // Keep the original scan order and weights, including the separate
    // normalization for solitary and paired greens. The center is always
    // copied directly from RAW, so its zero-weight contribution is unused.
    template<bool Blend>
    void row(int y, int begin, int end, const float* above, const float* raw, const float* below,
             float* red, float* green, float* blue, const float* blend = nullptr) const
    {
        const auto* rows = color + y % 6;
        int phase = begin % 6;
        for (int x = begin; x < end; ++x) {
            float sum[3] = {};
            sum[rows[0][phase]]     += above[x - 1] * 0.25f;
            sum[rows[0][phase + 1]] += above[x]     * 0.5f;
            sum[rows[0][phase + 2]] += above[x + 1] * 0.25f;
            sum[rows[1][phase]]     += raw[x - 1]   * 0.5f;
            sum[rows[1][phase + 2]] += raw[x + 1]   * 0.5f;
            sum[rows[2][phase]]     += below[x - 1] * 0.25f;
            sum[rows[2][phase + 1]] += below[x]     * 0.5f;
            sum[rows[2][phase + 2]] += below[x + 1] * 0.25f;

            const int center = rows[1][phase + 1];
            if (center != 1) {
                sum[1] *= 0.5f;
            } else if (rows[1][phase] != rows[1][phase + 2]) {
                sum[0] *= 1.3333333f;
                sum[2] *= 1.3333333f;
            }
            sum[center] = raw[x];

            red[x] = Blend ? intp(blend[x], red[x], sum[0]) : sum[0];
            green[x] = Blend ? intp(blend[x], green[x], sum[1]) : sum[1];
            blue[x] = Blend ? intp(blend[x], blue[x], sum[2]) : sum[2];
            phase = phase == 5 ? 0 : phase + 1;
        }
    }
};

} // namespace rtengine
