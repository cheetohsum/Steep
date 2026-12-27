// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <cstring>
#include "labimage.h"

namespace rtengine {

// The prefix is private to a preview. Hash every bit of all three contiguous
// planes, including odd tails. Four independent streams let the processor
// overlap multiplies. memcpy avoids aliasing and alignment assumptions.
inline std::uint64_t localPreviewFingerprint(const float* pixels, std::size_t count)
{
    constexpr std::uint64_t prime = 1099511628211ULL;
    constexpr std::uint64_t seed = 14695981039346656037ULL;
    std::uint64_t lanes[4] = {seed, seed + 1, seed + 2, seed + 3};
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        std::uint64_t bits[4];
        std::memcpy(bits, pixels + i, sizeof(bits));
        for (int n = 0; n < 4; ++n) {
            lanes[n] = (lanes[n] ^ bits[n]) * prime;
        }
    }
    std::uint64_t hash = seed;
    for (const auto lane : lanes) {
        hash = (hash ^ (lane ^ (lane >> 32))) * prime;
    }
    for (; i < count; ++i) {
        std::uint32_t bits;
        std::memcpy(&bits, pixels + i, sizeof(bits));
        hash = (hash ^ bits) * prime;
    }
    return hash;
}

inline std::uint64_t localPreviewFingerprint(const LabImage& input)
{
    return localPreviewFingerprint(input.data, std::size_t(input.W) * input.H * 3);
}

} // namespace rtengine
