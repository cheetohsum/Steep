// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>

#include "imagefloat.h"

namespace rtengine {
namespace repaircolor {

// Input ICC transforms operate independently on each RGB triple. For a
// sparse correction keep the same scan order but omit unchanged triples.
// RAW and any spatial conversion must keep the full patch geometry.
template<class Convert>
bool workingDelta(int width, int height, bool pointwise,
                  const std::array<const float*, 3>& source,
                  const std::array<const float*, 3>& delta,
                  const std::array<float*, 3>& output,
                  const Convert& convert)
{
    const std::size_t pixels = std::size_t(width) * height;
    const auto changed = [&](std::size_t i) {
        return delta[0][i] != 0.f || delta[1][i] != 0.f || delta[2][i] != 0.f;
    };

    std::size_t count = pixels;
    if (pointwise) {
        count = 0;
        for (std::size_t i = 0; i < pixels; ++i) {
            count += changed(i);
        }
    }
    // Avoid indexing overhead on dense fills. Keep rows contiguous so
    // normalization and the color transform use their normal kernels.
    const bool compact = count < pixels - pixels / 4;
    const int rows = compact ? int((count + width - 1) / width) : height;
    if (!rows) {
        for (auto* plane : output) {
            std::fill_n(plane, pixels, 0.f);
        }
        return true;
    }
    Imagefloat original(width, rows), repaired(width, rows);
    if (original.getWidth() != width || repaired.getWidth() != width
            || original.getHeight() != rows || repaired.getHeight() != rows) {
        return false;
    }

    // The final compact row can be partial. Never let the transform see
    // uninitialized input, including padding we will discard on unpack.
    if (compact && count % width) {
        for (int x = int(count % width); x < width; ++x) {
            original.r(rows - 1, x) = original.g(rows - 1, x) = original.b(rows - 1, x) = 0.f;
            repaired.r(rows - 1, x) = repaired.g(rows - 1, x) = repaired.b(rows - 1, x) = 0.f;
        }
    }
    int row = 0, col = 0;
    for (std::size_t i = 0; i < pixels; ++i) {
        if (compact && !changed(i)) {
            output[0][i] = output[1][i] = output[2][i] = 0.f;
            continue;
        }
        original.r(row, col) = source[0][i];
        original.g(row, col) = source[1][i];
        original.b(row, col) = source[2][i];
        repaired.r(row, col) = source[0][i] + delta[0][i];
        repaired.g(row, col) = source[1][i] + delta[1][i];
        repaired.b(row, col) = source[2][i] + delta[2][i];
        if (++col == width) {
            col = 0;
            ++row;
        }
    }

    // Nonlinear profiles require transforming both colors, never the delta.
    convert(original);
    convert(repaired);
    row = col = 0;
    for (std::size_t i = 0; i < pixels; ++i) {
        if (compact && !changed(i)) {
            continue;
        }
        output[0][i] = repaired.r(row, col) - original.r(row, col);
        output[1][i] = repaired.g(row, col) - original.g(row, col);
        output[2][i] = repaired.b(row, col) - original.b(row, col);
        if (++col == width) {
            col = 0;
            ++row;
        }
    }
    return true;
}

} // namespace repaircolor
} // namespace rtengine
