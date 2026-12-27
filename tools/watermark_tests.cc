// SPDX-License-Identifier: GPL-3.0-or-later
// Export-only raster checks. No GTK initialization or display is required.
#include "rtgui/watermarkrenderer.h"
#include "rtengine/iimage.h"

#include <cstdio>
#include <cstring>
#include <stdexcept>

#include <gdkmm/pixbuf.h>
#include <gdkmm/wrap_init.h>
#include <giomm/init.h>
#include <glib/gstdio.h>
#include <glibmm/miscutils.h>

namespace
{

class TestImage final : public rtengine::IImagefloat
{
public:
    TestImage(int w, int h, int seed)
    {
        allocate(w, h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                r(y, x) = (seed + x * 51 + y) * 1.25f;
                g(y, x) = (seed + y * 83 + x) * 2.33f;
                b(y, x) = 65535.0f - 1.33f * (seed + x + 5 * y);
            }
        }
    }

    bool same(const TestImage& other) const
    {
        if (getWidth() != other.getWidth() || getHeight() != other.getHeight()) {
            return false;
        }
        const auto bytes = getWidth() * sizeof(float);
        for (int y = 0; y < getHeight(); ++y) {
            if (std::memcmp(r(y), other.r(y), bytes) || std::memcmp(g(y), other.g(y), bytes)
                || std::memcmp(b(y), other.b(y), bytes)) {
                return false;
            }
        }
        return true;
    }

    MyMutex& getMutex() override { throw std::logic_error("unexpected image lock"); }
    cmsHPROFILE getProfile() const override { return nullptr; }
    int saveToFile(const Glib::ustring&) const override { return -1; }
    int saveAsPNG(const Glib::ustring&, int) const override { return -1; }
    int saveAsJPEG(const Glib::ustring&, int, int) const override { return -1; }
    int saveAsTIFF(const Glib::ustring&, int, bool, bool, bool) const override { return -1; }
    void setSaveProgressListener(rtengine::ProgressListener*) override {}
};

void writeLogo(const Glib::ustring& path, int size)
{
    auto logo = Gdk::Pixbuf::create(Gdk::COLORSPACE_RGB, true, 8, size, 11);
    for (int y = 0; y < logo->get_height(); ++y) {
        auto* p = logo->get_pixels() + y * logo->get_rowstride();
        for (int x = 0; x < size; ++x, p += 4) {
            p[0] = 7 * x;
            p[1] = 19 * y;
            p[2] = x + 17 * size;
            p[3] = (x + 3 * y) % 4 * 85;
        }
    }
    logo->save(path, "png");
}

} // namespace

int main()
{
    Gio::init();
    Gdk::wrap_init();
    int failures = 0;
    auto check = [&](bool ok, const char* label) {
        std::printf("%s  %s\n", ok ? "PASS" : "FAIL", label);
        failures += !ok;
    };

    WatermarkOptions opts;
    opts.enabled = true;
    opts.text = u8"Caf\u00e9";
    opts.sizePercent = 9.25;
    std::shared_ptr<const WatermarkOverlay> cache;
    auto compare = [&](const char* label, int w = 321, int h = 197) {
        const auto old = cache;
        TestImage first(w, h, 100), ref(w, h, 2500), hit(w, h, 2500);
        applyWatermark(&first, opts, &cache);
        const auto filled = cache;
        applyWatermark(&ref, opts);
        applyWatermark(&hit, opts, &cache);
        check(filled && old != filled && cache == filled && ref.same(hit), label);
    };

    compare("text and stroke with a different destination photo");
    opts.text = u8"Cr\u00e8me";
    compare("changed text");
    opts.fontFamily = "Serif";
    compare("changed font family");
    opts.fontItalic = true;
    opts.fontBold = true;
    opts.sizeMode = 0;
    opts.fontSize = 26;
    compare("fixed size and styled font");
    opts.textR = 0.1;
    opts.textA = 0.45;
    opts.opacity = 0.72;
    compare("fractional color and opacity");
    opts.shadowEnabled = true;
    opts.shadowBlur = 8;
    opts.shadowOffsetX = -5;
    compare("negative offset and blurred shadow");
    opts.rotation = -31.5;
    compare("rotated");
    opts.position = 0;
    opts.marginX = 237;
    opts.marginY = 113;
    compare("clipping at image edges");
    compare("changed output dimensions", 99, 133);
    opts.opacity = 0;
    compare("fully transparent", 99, 133);

    auto* dir = g_dir_make_tmp("steep-watermark-XXXXXX", nullptr);
    if (!dir) {
        return 1;
    }
    opts.position = 4;
    opts.opacity = 0.81;
    opts.imageEnabled = true;
    opts.imageSizePercent = 20;
    opts.imagePath = Glib::build_filename(dir, "logo.png");
    writeLogo(opts.imagePath, 7);
    for (int i = 0; i < 4; ++i) {
        opts.imagePlacement = i;
        compare("transparent logo + text placement");
    }
    opts.text.clear();
    compare("logo only");
    TestImage original(321, 197, 350), replacement(321, 197, 350), blank(321, 197, 350);
    applyWatermark(&original, opts, &cache);
    writeLogo(opts.imagePath, 19);
    compare("logo file replaced at the same path");
    applyWatermark(&replacement, opts, &cache);
    check(!original.same(replacement) && !replacement.same(blank), "new logo changes pixels");
    g_remove(opts.imagePath.c_str());
    applyWatermark(&blank, opts, &cache);
    check(!cache && blank.same(TestImage(321, 197, 350)), "removed logo cannot leave a stale overlay");
    check(g_rmdir(dir) == 0, "temporary logo cleaned up");
    g_free(dir);
    return failures ? 1 : 0;
}
