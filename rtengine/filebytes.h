// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace rtengine {
namespace fileio {

// The size is only a hint. A replacement, a concurrent write or a stream
// without a reported length must not leave zero padding or lose trailing data.
inline std::vector<std::uint8_t> readBytes(std::FILE* file, std::uint64_t hint)
{
    // Bound the initial allocation even for a sparse or stale size. Larger
    // inputs and streams grow as bytes actually become available.
    const auto initial = std::min<std::uint64_t>(hint, 64u * 1024 * 1024);
    std::vector<std::uint8_t> result(initial);
    if (initial) {
        const auto got = std::fread(result.data(), 1, result.size(), file);
        if (std::ferror(file)) {
            return {};
        }
        result.resize(got);
        if (std::feof(file)) {
            return result;
        }
    }

    std::uint8_t chunk[16384];
    while (const auto got = std::fread(chunk, 1, sizeof(chunk), file)) {
        result.insert(result.end(), chunk, chunk + got);
    }
    if (std::ferror(file)) {
        return {};
    }
    return result;
}

} // namespace fileio
} // namespace rtengine
