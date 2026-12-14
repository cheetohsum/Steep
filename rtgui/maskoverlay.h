#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace steep {

// Image-space tiles survive pan, zoom and pointer movement. The caller owns
// the premultiplied Cairo ARGB32 buffer. Contours stay in image coordinates
// so the outline can always be stroked at one screen pixel.
class MaskOverlay {
    static constexpr int side = 64;
    struct Edge {
        std::uint8_t x, y;
        bool vertical, horizontal;
    };
    struct Tile {
        bool dirty = true;
        std::vector<Edge> edges;
    };
    int width_ = 0, height_ = 0, columns_ = 0;
    std::vector<Tile> tiles_;

public:
    void reset(int width, int height)
    {
        width_ = width;
        height_ = height;
        columns_ = (width + side - 1) / side;
        tiles_.assign(columns_ * ((height + side - 1) / side), Tile{});
    }

    void invalidate(int x0, int y0, int x1, int y1)
    {
        // Right and bottom neighbours own the contours at a tile seam.
        for (int y = std::max(0, y0) / side; y * side < std::min(height_, y1 + 1); ++y) {
            for (int x = std::max(0, x0) / side; x * side < std::min(width_, x1 + 1); ++x) {
                tiles_[y * columns_ + x].dirty = true;
            }
        }
    }

    static std::uint32_t pixel(float value)
    {
        const float v = std::min(std::max(value, 0.f), 1.f);
        const unsigned alpha = unsigned(120.f + 85.f * v);
        const auto premultiply = [alpha](unsigned c) { return (c * alpha + 127) / 255; };
        return (alpha << 24) | (premultiply(unsigned(6.f + 249.f * v)) << 16)
               | (premultiply(unsigned(9.f + 25.f * v)) << 8) | premultiply(unsigned(16.f + 34.f * v));
    }

    template<typename Mask, typename Visit>
    int update(const Mask& mask, std::uint32_t* pixels, int stride,
               int x0, int y0, int x1, int y1, Visit visit)
    {
        int rebuilt = 0;
        for (int ty = y0 / side; ty * side < y1; ++ty) {
            for (int tx = x0 / side; tx * side < x1; ++tx) {
                Tile& tile = tiles_[ty * columns_ + tx];
                const int left = tx * side, top = ty * side;
                if (tile.dirty) {
                    ++rebuilt;
                    tile.edges.clear();
                    for (int y = top; y < std::min(top + side, height_); ++y) {
                        for (int x = left; x < std::min(left + side, width_); ++x) {
                            const float v = mask[y][x];
                            pixels[y * stride + x] = pixel(v);
                            if (x && y) {
                                const bool in = v >= 0.5f;
                                const bool vertical = in != (mask[y][x - 1] >= 0.5f);
                                const bool horizontal = in != (mask[y - 1][x] >= 0.5f);
                                if (vertical || horizontal) {
                                    tile.edges.push_back({std::uint8_t(x - left), std::uint8_t(y - top),
                                                          vertical, horizontal});
                                }
                            }
                        }
                    }
                    tile.dirty = false;
                }
                for (const auto& e : tile.edges) {
                    const int x = left + e.x, y = top + e.y;
                    if (x >= x0 && x < x1 && y >= y0 && y < y1) {
                        visit(x, y, e.vertical, e.horizontal);
                    }
                }
            }
        }
        return rebuilt;
    }
};

} // namespace steep
