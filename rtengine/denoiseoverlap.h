// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <vector>

namespace rtengine {

// Every DCT block has the same two masks. After the leading boundary the
// combined weights repeat at the block stride, even in a clipped last tile.
// Store short, contiguous rows so the final division still vectorizes.
template<int Size, int Step, int Radius>
class DenoiseOverlap {
    static_assert(Size > 0 && Step > 0 && Radius >= 0, "Invalid DCT geometry");

    int width = 0;
    std::vector<float> weights;

public:
    template<class Mask>
    void init(int w, int h, const Mask& input, const Mask& output)
    {
        width = w;
        const int rows = std::min(h, Size + Step);
        const int cols = std::min(w, Size + Step);
        weights.assign(static_cast<std::size_t>(rows) * w, 0.f);

        // Accumulate in precisely the original serial block order. Starting
        // at -Radius * Step matters for the first few rows and columns.
        for (int top = -Radius * Step; top < rows; top += Step) {
            for (int i = std::max(0, -top); i < std::min(Size, rows - top); ++i) {
                float* row = weights.data() + (top + i) * w;
                for (int left = -Radius * Step; left < cols; left += Step) {
                    for (int j = std::max(0, -left); j < std::min(Size, cols - left); ++j) {
                        row[left + j] += input[i][j] * output[i][j];
                    }
                }
            }
        }

        for (int y = 0; y < rows; ++y) {
            float* row = weights.data() + y * w;
            for (int x = cols; x < w; ++x) {
                row[x] = row[x - Step];
            }
        }
    }

    const float* operator[](int y) const
    {
        const int row = y < Size ? y : Size + (y - Size) % Step;
        return weights.data() + row * width;
    }
};

} // namespace rtengine
