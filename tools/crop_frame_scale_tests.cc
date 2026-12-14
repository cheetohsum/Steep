// Headless, no GTK initialisation. Compare every active byte against the
// previous whole-frame scale, including clipped windows and padded rows.
#include "rtgui/cropframescale.h"
#include <chrono>
#include <cstdio>
#include <vector>

int main()
{
    using steep::cropframe::Pixels;
    using steep::cropframe::prepare;
    using Clock = std::chrono::steady_clock;
    if (prepare(nullptr, 1, 1, 1, 1, 1.f)) {
        return 1;
    }
    int count = 0;
    for (int width : {97, 1558, 2078}) {
        const int height = width * 2 / 3;
        std::vector<unsigned char> source(width * height * 3);
        for (size_t i = 0; i < source.size(); ++i) {
            source[i] = (i * 73 + (i >> 5) * 7) & 255;
        }
        Pixels raw(gdk_pixbuf_new_from_data(source.data(), GDK_COLORSPACE_RGB, false, 8,
                                             width, height, width * 3, nullptr, nullptr), g_object_unref);
        for (float scale : {10.f / 19, 30.f / 37, 40.f / 41, 1.f, 1.25f, 2.f}) {
            const int w = std::min(1919, int(width * scale) - 1);
            const int h = std::min(1091, int(height * scale) - 2);
            const auto start = Clock::now();
            Pixels ref(gdk_pixbuf_new(GDK_COLORSPACE_RGB, false, 8, w, h), g_object_unref);
            gdk_pixbuf_scale(raw.get(), ref.get(), 0, 0, w, h, 0, 0, scale, scale, GDK_INTERP_TILES);
            const auto middle = Clock::now();
            auto result = prepare(source.data(), width, height, w, h, scale);
            const auto end = Clock::now();
            if (!result || gdk_pixbuf_get_width(result.get()) != w || gdk_pixbuf_get_height(result.get()) != h) {
                return 2;
            }
            for (int y = 0; y < h; ++y) {
                if (std::memcmp(gdk_pixbuf_get_pixels(result.get()) + y * gdk_pixbuf_get_rowstride(result.get()),
                                gdk_pixbuf_get_pixels(ref.get()) + y * gdk_pixbuf_get_rowstride(ref.get()), w * 3)) {
                    std::fprintf(stderr, "Mismatch at width=%d zoom=%f row=%d\n", width, scale, y);
                    return 3;
                }
            }
            std::printf("%dx%d zoom=%.4f whole=%.2fms prepared=%.2fms\n", w, h, scale,
                        std::chrono::duration<double, std::milli>(middle-start).count(),
                        std::chrono::duration<double, std::milli>(end-middle).count());
            ++count;
        }
    }
    std::printf("%d frame comparisons passed\n", count);
}
