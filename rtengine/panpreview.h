#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <cstdlib>
#include <vector>

namespace rtengine {

// A 1:1 pan can reuse both pointwise colour conversions. Compare the actual
// final Lab samples, so even neighborhood effects or a changed mask cannot
// leak stale pixels. Widths divisible by four avoid moving a SIMD tail into
// a vector lane. The changed strips are packed in order into full-width rows.
class PanOverlap {
    struct Row {
        int left, right;
        std::size_t offset;
    };
    std::vector<Row> rows;
    int width, height, dx, dy;
    std::size_t changed = 0;

public:
    PanOverlap(int w, int h, int dx, int dy)
        : width(w), height(h), dx(dx), dy(dy) {}

    template<class Lab>
    bool match(const Lab& current, const Lab& previous)
    {
        rows.clear();
        changed = 0;
        if (width % 4 || width <= 0 || height <= 0 || (!dx && !dy)
                || current.W != width || current.H != height || previous.W != width || previous.H != height
                || std::abs(dx) >= width || std::abs(dy) >= height) return false;

        // Keep the processing boundary on both sides of the overlap. Local
        // filters can produce different samples near either window's edge.
        const int left = std::max(0, -dx) + (dx ? 32 : 0);
        const int right = std::min(width, width - dx) - (dx ? 32 : 0);
        if (right <= left || 2LL * (right - left) * (height - std::abs(dy)) < 1LL * width * height) return false;
        rows.reserve(height);
        for (int y = 0; y < height; ++y) {
            const int source = y + dy;
            const auto equal = [&](float** now, float** old) {
                return std::memcmp(now[y] + left, old[source] + left + dx, (right - left) * sizeof(float)) == 0;
            };
            const bool same = source >= 0 && source < height && equal(current.L, previous.L)
                && equal(current.a, previous.a) && equal(current.b, previous.b);
            rows.push_back({same ? left : 0, same ? right : 0, changed});
            changed += same ? width - (right - left) : width;
        }
        return changed * 2 <= std::size_t(width) * height;
    }

    int packedHeight() const { return int((changed + width - 1) / width); }

    void pack(const float* src, float* dst) const
    {
        for (int y = 0; y < height; ++y) {
            const auto& r = rows[y];
            const float* line = src + std::size_t(y) * width;
            std::memcpy(dst + r.offset, line, r.left * sizeof(float));
            std::memcpy(dst + r.offset + r.left, line + r.right, (width - r.right) * sizeof(float));
        }
        std::fill(dst + changed, dst + std::size_t(packedHeight()) * width, 0.f);
    }

    void merge(unsigned char* image, const unsigned char* packed) const
    {
        // Move overlapping rows in the direction that preserves every source.
        for (int i = 0; i < height; ++i) {
            const int y = dy < 0 ? height - 1 - i : i;
            const auto& r = rows[y];
            auto* line = image + 3 * std::size_t(y) * width;
            if (r.right > r.left) {
                const auto* src = image + 3 * (std::size_t(y + dy) * width + (r.left + dx));
                std::memmove(line + 3 * r.left, src, 3 * (r.right - r.left));
            }
            std::memcpy(line, packed + 3 * r.offset, 3 * r.left);
            std::memcpy(line + 3 * r.right, packed + 3 * (r.offset + r.left), 3 * (width - r.right));
        }
    }
};
}
