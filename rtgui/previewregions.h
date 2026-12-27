// Shared geometry for the temporary preview drawn underneath a panned frame.
#pragma once

#include <algorithm>
#include <cmath>

namespace steep {
namespace preview {

struct CoveredPixels {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
};

// The old full blit clips to whole logical pixels, including on HiDPI.
// Round inwards so a partially covered pixel keeps its background.
inline CoveredPixels interior(double left, double top, double right, double bottom, int scale)
{
    return {int(std::ceil(left)) * scale, int(std::ceil(top)) * scale,
            int(std::floor(right)) * scale, int(std::floor(bottom)) * scale};
}

// Emit at most four non-overlapping rectangles in device pixels, relative
// to the original full blit. Empty coverage requests the original blit.
template<class Emit>
void forEachUncovered(int width, int height, const CoveredPixels& covered, Emit emit)
{
    if (width <= 0 || height <= 0) {
        return;
    }
    const int x0 = std::max(0, covered.left);
    const int y0 = std::max(0, covered.top);
    const int x1 = std::min(width, covered.right);
    const int y1 = std::min(height, covered.bottom);
    if (x1 <= x0 || y1 <= y0) {
        emit(0, 0, width, height);
        return;
    }
    if (y0 > 0) emit(0, 0, width, y0);
    if (x0 > 0) emit(0, y0, x0, y1 - y0);
    if (x1 < width) emit(x1, y0, width - x1, y1 - y0);
    if (y1 < height) emit(0, y1, width, height - y1);
}

} // namespace preview
} // namespace steep
