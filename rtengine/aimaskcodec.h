#pragma once

#include <algorithm>
#include <cstdint>
#include <cstddef>

namespace rtengine {
namespace aimaskcodec {

// Split the row differences into low and high bytes before compression.
// A smooth mask has long repeated runs in the high-byte stream. The first
// sample in each row uses zero as its predictor.
inline std::uint16_t encode(float value)
{
    return static_cast<std::uint16_t>(std::max(0.f, std::min(value, 1.f)) * 65535.f + .5f);
}

inline float decode(std::uint16_t value)
{
    return value / 65535.f;
}

inline void pack(const float* row, int width, unsigned char* bytes)
{
    std::uint16_t last = 0;
    for (int x = 0; x < width; ++x) {
        const auto v = encode(row[x]);
        const auto delta = static_cast<std::uint16_t>(v - last);
        bytes[x] = static_cast<unsigned char>(delta);
        bytes[width + x] = static_cast<unsigned char>(delta >> 8);
        last = v;
    }
}

inline void unpack(const unsigned char* bytes, int width, float* row)
{
    std::uint16_t last = 0;
    for (int x = 0; x < width; ++x) {
        last = static_cast<std::uint16_t>(last + bytes[x] + (bytes[width + x] << 8));
        row[x] = decode(last);
    }
}

} // namespace aimaskcodec
} // namespace rtengine
