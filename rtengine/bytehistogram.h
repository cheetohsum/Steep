// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>

namespace rtengine {
namespace bytehistogram {

// Count byte values before applying the transfer function. For an 8-bit
// source the float LUT has only 256 distinct inputs, even for large photos.
struct Counts {
    std::array<unsigned, 256> bins{};
    std::uint64_t red = 0, green = 0, blue = 0;
    int accepted = 0;

    template<bool WhiteBalance>
    void addRow(const unsigned char* rgb, int width)
    {
        for (int x = 0; x < width; ++x, rgb += 3) {
            const unsigned r = rgb[0], g = rgb[1], b = rgb[2];
            ++bins[r];
            bins[g] += WhiteBalance ? 2 : 1;
            ++bins[b];

            // Exposure includes all samples. Only WB rejects highlights.
            constexpr unsigned maxWB = 64000 / 257;
            if (WhiteBalance && r <= maxWB && g <= maxWB && b <= maxWB) {
                red += r;
                green += g;
                blue += b;
                ++accepted;
            }
        }
    }

    template<class Gamma, class Histogram>
    void accumulate(const Gamma& gamma, int compression, Histogram& histogram) const
    {
        for (int i = 0; i < 256; ++i) {
            if (bins[i]) {
                // Match the original float lookup and truncate before shifting.
                const int level = static_cast<int>(gamma[float(i * 257)]);
                histogram[level >> compression] += bins[i];
            }
        }
    }
};

} // namespace bytehistogram
} // namespace rtengine
