// No window or display. Compare the samples in every exposed strip to a
// single GDK scale of the full destination using the original pan offset.
#include "rtgui/navigatorpreview.h"
#include "rtgui/previewregions.h"

#include <gdk/gdk.h>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

using steep::preview::CoveredPixels;
using steep::preview::forEachUncovered;

bool navigatorCache()
{
    using steep::preview::NavigatorGeometry;
    using steep::preview::NavigatorRequest;

    // A portrait fit can truncate to one pixel less than the allocation's
    // height. The next pan still requests the exact same source raster.
    NavigatorRequest portrait{300, 180, 1, 7};
    auto shown = NavigatorGeometry::fit(portrait, 119, 179, .25);
    if (!(shown.request == portrait) || shown.offsetX != 90 || shown.offsetY != 0
        || !shown.overFrame(110, 30, 10, 20, 30, 40) || shown.overFrame(20, 30, 10, 20, 30, 40)
        || shown.frameVisible(0, 0, 119, 180) || !shown.frameVisible(10, 20, 30, 40)) {
        return false;
    }

    // Only the most recent revision and allocation matter on a new draw.
    for (int i = 0; i < 4; ++i) {
        auto changed = portrait;
        if (i == 0) ++changed.revision;
        if (i == 1) ++changed.scale;
        if (i == 2) ++changed.width;
        if (i == 3) ++changed.height;
        if (shown.request == changed) return false;
    }
    NavigatorRequest wide{300, 180, 2, 11};
    shown = NavigatorGeometry::fit(wide, 599, 199, .125);
    if (shown.width != 299.5 || shown.height != 99.5 || shown.offsetX != 0 || shown.offsetY != 40
        || shown.zoom != .125 || shown.frameVisible(0, 0, 300, 100)
        || !shown.overFrame(20, 70, 10, 20, 30, 40) || shown.overFrame(20, 30, 10, 20, 30, 40)) {
        return false;
    }

    wide.cropped = true;
    if (shown.request == wide) return false;
    wide.crop = {23, 41, 105, 92};
    wide.guide = 1;
    wide.overlay = {.1, .2, .3, .4};
    for (int i = 0; i < 4; ++i) {
        auto changed = wide;
        ++changed.crop[i];
        if (changed == wide) return false;
        changed = wide;
        changed.overlay[i] += .01;
        if (changed == wide) return false;
    }
    auto changedGuide = wide;
    ++changedGuide.guide;
    if (changedGuide == wide) return false;

    // A new handler may start on the same revision. No old geometry may
    // survive until its first successful fit.
    shown = {};
    return !(shown.request == portrait) && !shown.frameVisible(10, 20, 30, 40);
}

bool compare(GdkPixbuf* image, const CoveredPixels& covered, double zoom)
{
    constexpr int width = 83, height = 59, left = 5, top = 3;
    auto full = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, width, height);
    gdk_pixbuf_scale(image, full, 0, 0, width, height, -left, -top, zoom, zoom, GDK_INTERP_NEAREST);
    const auto data = gdk_pixbuf_get_pixels(full);
    const int stride = gdk_pixbuf_get_rowstride(full);
    std::vector<int> visits(width * height);
    bool ok = true;
    int count = 0;

    forEachUncovered(width, height, covered, [&](int x, int y, int w, int h) {
        if (++count > 4 || x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > width || y + h > height) {
            ok = false;
            return;
        }
        auto patch = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, w, h);
        gdk_pixbuf_scale(image, patch, 0, 0, w, h, -left - x, -top - y, zoom, zoom, GDK_INTERP_NEAREST);
        for (int j = 0; j < h; ++j) {
            const auto row = gdk_pixbuf_get_pixels(patch) + j * gdk_pixbuf_get_rowstride(patch);
            if (std::memcmp(data + (y + j) * stride + x * 3, row, w * 3)) {
                ok = false;
            }
            for (int i = 0; i < w; ++i) {
                ++visits[(y + j) * width + x + i];
            }
        }
        g_object_unref(patch);
    });

    g_object_unref(full);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const bool hidden = x >= covered.left && x < covered.right && y >= covered.top && y < covered.bottom;
            if (visits[y * width + x] != (hidden ? 0 : 1)) {
                ok = false;
            }
        }
    }
    return ok;
}

// Recreate the Cairo source bindings used by the canvas, with no GTK
// initialization. Compare the resulting RGB pixels, including alpha fades.
enum class Source { Direct, Retained, Converted };

std::vector<unsigned char> draw(GdkPixbuf* pixbuf, int scale, double alpha, Source source)
{
    const int w = gdk_pixbuf_get_width(pixbuf);
    const int h = gdk_pixbuf_get_height(pixbuf);
    auto target = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w + 48, h + 48);
    cairo_surface_set_device_scale(target, scale, scale);
    auto cr = cairo_create(target);
    cairo_set_source_rgb(cr, .25, .4, .625);
    cairo_paint(cr);
    constexpr int x = 3, y = 7;
    if (source == Source::Converted) {
        auto surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
        auto convert = cairo_create(surface);
        gdk_cairo_set_source_pixbuf(convert, pixbuf, 0, 0);
        cairo_set_operator(convert, CAIRO_OPERATOR_SOURCE);
        cairo_paint(convert);
        cairo_destroy(convert);
        cairo_surface_set_device_scale(surface, scale, scale);
        cairo_set_source_surface(cr, surface, x, y);
        cairo_surface_destroy(surface);
    } else {
        const bool direct = source == Source::Direct;
        gdk_cairo_set_source_pixbuf(cr, pixbuf, direct ? x : 0, direct ? y : 0);
        cairo_surface_t* surface = nullptr;
        cairo_pattern_get_surface(cairo_get_source(cr), &surface);
        cairo_surface_set_device_scale(surface, scale, scale);
        if (!direct) {
            cairo_surface_reference(surface);
            cairo_set_source_surface(cr, surface, x, y);
            cairo_surface_destroy(surface);
        }
    }

    cairo_rectangle(cr, x, y, w / scale, h / scale);
    cairo_clip(cr);
    cairo_paint_with_alpha(cr, alpha);
    cairo_destroy(cr);
    cairo_surface_flush(target);
    const auto data = cairo_image_surface_get_data(target);
    std::vector<unsigned char> bytes(data, data + cairo_image_surface_get_stride(target) * (h + 48));
    cairo_surface_destroy(target);
    return bytes;
}

} // namespace

int main()
{
    if (!navigatorCache()) {
        std::cerr << "Navigator cache or geometry mismatch\n";
        return 5;
    }
    using steep::preview::interior;
    const auto hidpi = interior(2.5, 4.25, 38.5, 28.75, 2);
    if (hidpi.left != 6 || hidpi.top != 10 || hidpi.right != 76 || hidpi.bottom != 56) {
        return 1;
    }
    int pixels = 0;
    forEachUncovered(1920, 1080, {-8, 0, 1912, 1080}, [&](int, int, int w, int h) {
        pixels += w * h;
    });
    if (pixels != 8640) return 2;

    auto source = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 201, 157);
    auto data = gdk_pixbuf_get_pixels(source);
    for (int y = 0; y < 157; ++y) {
        for (int x = 0; x < 201 * 3; ++x) {
            data[y * gdk_pixbuf_get_rowstride(source) + x] = (y * 53 + x * 149) & 255;
        }
    }
    const CoveredPixels cases[] = {
        {}, {-3, -4, 88, 65}, {-2, 0, 78, 59}, {4, 0, 90, 59},
        {0, -3, 83, 56}, {0, 3, 83, 62}, {2, 3, 80, 51},
        {2, 6, 88, 63}, {-9, -7, 73, 38}, {105, 29, 115, 47},
        {5, 3, 5, 18}, {7, 6, 8, 7}, hidpi
    };
    for (const auto& covered : cases) {
        for (double zoom : {0.625, 1.0, 1.25, 2.0, 3.7, 8.0}) {
            if (!compare(source, covered, zoom)) {
                std::cerr << "Preview region mismatch at zoom " << zoom << '\n';
                g_object_unref(source);
                return 3;
            }
        }
    }
    for (int width : {80, 103, 201}) {
        auto patch = gdk_pixbuf_new_subpixbuf(source, 0, 0, width, width / 2);
        for (int scale : {1, 2}) {
            for (double alpha : {1., .25, .89}) {
                const auto direct = draw(patch, scale, alpha, Source::Direct);
                for (Source cached : {Source::Retained, Source::Converted}) {
                    if (direct != draw(patch, scale, alpha, cached)) {
                        std::cerr << "Cairo cache mismatch for width " << width << " scale " << scale << '\n';
                        g_object_unref(patch);
                        g_object_unref(source);
                        return 4;
                    }
                }
            }
        }
        g_object_unref(patch);
    }
    g_object_unref(source);
    std::cout << "Navigator geometry, 78 preview region and 36 surface comparisons passed\n";
    return 0;
}
