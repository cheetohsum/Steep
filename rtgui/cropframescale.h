#pragma once

#include <algorithm>
#include <cstring>
#include <memory>
#include <gdk-pixbuf/gdk-pixbuf.h>
#ifdef _OPENMP
#include <omp.h>
#endif

namespace steep {
namespace cropframe {

using Pixels = std::shared_ptr<GdkPixbuf>;

// No GTK or display connection. Source memory is borrowed for this call
// only. Each returned pixel buffer owns its storage, including at 1:1.
inline Pixels prepare(const unsigned char* rgb, int width, int height,
                      int limitWidth, int limitHeight, float zoom)
{
    if (!rgb || width <= 0 || height <= 0 || !(zoom > 0.f)) {
        return {};
    }
    const int w = std::min(limitWidth, int(width * zoom));
    const int h = std::min(limitHeight, int(height * zoom));
    if (w < 1 || h < 1) {
        return {};
    }
    auto* dest = gdk_pixbuf_new(GDK_COLORSPACE_RGB, false, 8, w, h);
    if (!dest) {
        return {};
    }
    Pixels output(dest, g_object_unref);
    if (zoom == 1.f) {
        auto* data = gdk_pixbuf_get_pixels(dest);
        const int stride = gdk_pixbuf_get_rowstride(dest);
        for (int y = 0; y < h; ++y) {
            std::memcpy(data + y * stride, rgb + y * width * 3, 3 * w);
        }
        return output;
    }

    auto* borrowed = gdk_pixbuf_new_from_data(rgb, GDK_COLORSPACE_RGB, false, 8, width, height,
                                               3 * width, nullptr, nullptr);
    if (!borrowed) {
        return {};
    }
    Pixels source(borrowed, g_object_unref);
    // Keep GdkPixbuf's existing filter and global pixel origin in every
    // band. Writes are disjoint. Small windows avoid creating a team.
    int bands = 1;
#ifdef _OPENMP
    if (w * h >= 300000) {
        bands = std::min(4, omp_get_max_threads());
    }
    #pragma omp parallel for schedule(static) num_threads(bands) if (bands > 1)
#endif
    for (int i = 0; i < bands; ++i) {
        const int y = i * h / bands;
        const int end = (i + 1) * h / bands;
        gdk_pixbuf_scale(source.get(), dest, 0, y, w, end - y, 0, 0, zoom, zoom, GDK_INTERP_TILES);
    }
    return output;
}

} // namespace cropframe
} // namespace steep
