// Cache inputs and display coordinates for the Navigator's fitted preview.
#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <tuple>

namespace steep {
namespace preview {

// Compare the requested widget allocation, never the rounded fitted image.
// Pan and viewport zoom only change the live frame drawn over this raster.
struct NavigatorRequest {
    int width = 0;
    int height = 0;
    int scale = 1;
    std::uint64_t revision = 0;
    bool cropped = false;
    std::array<int, 4> crop{};
    int guide = 0;
    std::array<double, 4> overlay{};

    bool operator==(const NavigatorRequest& other) const
    {
        return std::tie(width, height, scale, revision, cropped, crop, guide, overlay)
            == std::tie(other.width, other.height, other.scale, other.revision,
                        other.cropped, other.crop, other.guide, other.overlay);
    }
};

struct NavigatorGeometry {
    NavigatorRequest request;
    double width = 0;
    double height = 0;
    int offsetX = 0;
    int offsetY = 0;
    double zoom = 0;

    // The surface size is in device pixels. Both Cairo (after setting device
    // scale) and pointer events use logical pixels, including the margins.
    static NavigatorGeometry fit(const NavigatorRequest& req, int deviceWidth, int deviceHeight, double zoom)
    {
        const double width = double(deviceWidth) / req.scale;
        const double height = double(deviceHeight) / req.scale;
        return {req, width, height, int((req.width - width) / 2), int((req.height - height) / 2), zoom};
    }

    bool frameVisible(int x, int y, int w, int h) const
    {
        return zoom > 0 && (x > 0 || y > 0 || w < std::round(width) || h < std::round(height));
    }

    bool overFrame(double px, double py, int x, int y, int w, int h) const
    {
        px -= offsetX;
        py -= offsetY;
        return px > x - 6 && px < x + w - 1 + 6 && py > y - 6 && py < y + h - 1 + 6;
    }
};

} // namespace preview
} // namespace steep
