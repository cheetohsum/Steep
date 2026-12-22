#include "rtengine/masksampling.h"
#include "rtengine/aimaskcodec.h"
#include "rtengine/aimaskviews.h"
#include "rtengine/maskpaint.h"
#include "rtgui/maskoverlay.h"

#include <iostream>
#include <limits>
#include <stdexcept>

namespace
{
void check(bool value, const char* label)
{
    if (!value) throw std::runtime_error(label);
    std::cout << "PASS " << label << '\n';
}
}

int main()
{
    using rtengine::masksampling::atPixel;
    try {
        // Every 16-bit code, wrapped deltas in both directions and a
        // non-aligned tail. The 0.5 decision must survive rounding.
        constexpr int samples = 65539;
        std::vector<float> values(samples), decoded(samples);
        std::vector<unsigned char> packed(2 * samples);
        for (int i = 0; i < 65536; ++i) {
            values[i] = ((i * 7919) & 65535) / 65535.f;
        }
        values[65536] = std::nextafter(.5f, 0.f);
        values[65537] = .5f;
        values[65538] = std::nextafter(.5f, 1.f);
        rtengine::aimaskcodec::pack(values.data(), samples, packed.data());
        rtengine::aimaskcodec::unpack(packed.data(), samples, decoded.data());
        check(std::equal(values.begin(), values.begin() + 65536, decoded.begin()),
              "all probability codes round trip across positive and negative deltas");
        check(decoded[65536] < .5f && decoded[65537] >= .5f && decoded[65538] >= .5f,
              "cache quantization preserves the half coverage threshold");

        array2D<float> ramp(128, 96);
        for (int y = 0; y < 96; ++y) for (int x = 0; x < 128; ++x)
            ramp[y][x] = .6f * (x + .5f) / 128 + .4f * (y + .5f) / 96;
        bool exact = true;
        for (int y = 0; y < 96; ++y) for (int x = 0; x < 128; ++x)
            exact &= atPixel(ramp, 128, 96, x, y, 128, 96) == ramp[y][x];
        check(exact, "same-resolution sampling leaves mask pixels unchanged");

        for (const auto size : {std::pair<int, int>{6144, 4096}, {4096, 6144}, {6001, 4003}}) {
            double error = 0;
            for (int step : {1, 2, 3, 6, 8}) {
                for (int y = 64; y < size.second / step - 64; y += 31)
                    for (int x = 64; x < size.first / step - 64; x += 37) {
                        const double expected = .6 * (x + .5) * step / size.first +
                                                .4 * (y + .5) * step / size.second;
                        error = std::max(error, std::abs(atPixel(ramp, 128, 96, x * step, y * step,
                                                                size.first, size.second, step) - expected));
                    }
            }
            check(error < 1e-6, "landscape/portrait/odd-size previews sample the same physical mask locations");
        }

        array2D<float> edge(128, 96);
        for (int y = 0; y < 96; ++y) for (int x = 0; x < 128; ++x)
            edge[y][x] = x < 64 ? 0.f : 1.f;
        check(atPixel(edge, 128, 96, 3071, 2048, 6144, 4096) < .5f &&
                  atPixel(edge, 128, 96, 3072, 2048, 6144, 4096) > .5f &&
                  std::abs(atPixel(edge, 128, 96, 3071, 2048, 6144, 4096) +
                           atPixel(edge, 128, 96, 3072, 2048, 6144, 4096) - 1.f) < 1e-6,
              "full-resolution mask boundary stays centered instead of shifting left");

        bool cropAligned = true;
        for (int step : {1, 2, 3, 6}) for (int y = 0; y < 91; ++y) for (int x = 0; x < 173; ++x) {
            const int cropX = 233, cropY = 127, workX = 17, workY = 9;
            const int globalX = (x + workX + cropX) * step, globalY = (y + workY + cropY) * step;
            const auto a = atPixel(ramp, 128, 96, globalX, globalY, 6144, 4096, step);
            double reference = 0;
            for (int dy = 0; dy < step; ++dy) for (int dx = 0; dx < step; ++dx)
                reference += atPixel(ramp, 128, 96, globalX + dx, globalY + dy, 6144, 4096);
            cropAligned &= std::abs(a - reference / (step * step)) < 1e-6;
        }
        check(cropAligned, "crop and local work-area offsets agree with full-resolution coverage");

        array2D<float> opaque(128, 96);
        opaque.fill(1.f);
        bool borders = true;
        for (int step : {1, 3, 7}) for (int y : {0, (4003 - 1) / step * step})
            for (int x : {0, (6001 - 1) / step * step})
                borders &= atPixel(opaque, 128, 96, x, y, 6001, 4003, step) == 1.f;
        check(borders, "masks cover all image corners including partial preview pixels");
        check(atPixel(opaque, 128, 96, -1, 0, 6001, 4003) == 0 &&
                  atPixel(opaque, 128, 96, 6001, 0, 6001, 4003) == 0 &&
                  atPixel(opaque, 128, 96, 0, 4003, 6001, 4003) == 0 &&
                  atPixel(opaque, 128, 96, 0, 0, 6001, 4003, 0) == 0 &&
                  atPixel(opaque, 128, 96, std::numeric_limits<double>::quiet_NaN(), 0, 6001, 4003) == 0,
              "out-of-image and invalid coordinates remain unselected");

        array2D<float> brush(128, 96);
        brush.fill(0.f);
        rtengine::MaskPaint paint;
        rtengine::MaskStroke stroke;
        stroke.radius = .1;
        stroke.hardness = .3;
        stroke.points = {{52.5 / 128, 30.5 / 96}};
        paint.strokes.push_back(stroke);
        paint.apply(brush, 128, 96, false);
        double sum = 0, cx = 0, cy = 0;
        for (int y = 0; y < 768; ++y) for (int x = 0; x < 1024; ++x) {
            const auto a = atPixel(brush, 128, 96, x, y, 1024, 768);
            sum += a; cx += (x + .5) * a; cy += (y + .5) * a;
        }
        check(sum > 0 && std::abs(cx / sum - 420) < .001 && std::abs(cy / sum - 244) < .001,
              "manual corrections on AI masks stay centered at their saved brush position");
        // Odd dimensions and a padded row expose stale neighbours and
        // incorrect assumptions about stride in the overlay cache.
        constexpr int w = 131, h = 75, stride = 137;
        array2D<float> mask(w, h);
        mask.fill(0.f);
        steep::MaskOverlay tiles;
        tiles.reset(w, h);
        std::vector<std::uint32_t> wash(stride * h, 0);
        std::vector<int> contours(w * h);
        auto render = [&](int expected) {
            std::fill(contours.begin(), contours.end(), 0);
            const int built = tiles.update(mask, wash.data(), stride, 0, 0, w, h,
                [&](int x, int y, bool v, bool hor) { contours[y*w+x] = int(v) + 2*int(hor); });
            if (built != expected) return false;
            for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
                const bool in = mask[y][x] >= .5f;
                const int edgeFlags = x && y ? int(in != (mask[y][x-1] >= .5f))
                    + 2*int(in != (mask[y-1][x] >= .5f)) : 0;
                if (wash[y*stride+x] != steep::MaskOverlay::pixel(mask[y][x])
                    || contours[y*w+x] != edgeFlags || wash[y*stride+w]) return false;
            }
            return true;
        };
        check(render(6) && render(0), "hover reuses all wash and outline tiles");
        mask[63][63] = 1.f;
        tiles.invalidate(63, 63, 64, 64);
        check(render(4) && render(0), "a dab repairs both sides of tile seams");
        mask[63][63] = 0.f;
        tiles.invalidate(63, 63, 64, 64);
        check(render(4), "restoring an undo patch removes the old outline");
        mask[h-1][w-1] = .75f;
        tiles.invalidate(w-1, h-1, w+8, h+8);
        check(render(1), "a corner dab rebuilds only the clipped corner tile");

        for (bool add : {false, true}) for (int points : {100, 1000, 10000}) {
            constexpr int width = 62, height = 39;
            array2D<float> reference(width, height), live(width, height);
            reference.fill(add ? 0.f : 1.f);
            live.fill(add ? 0.f : 1.f);
            rtengine::MaskPaint whole, part;
            stroke.add = add;
            stroke.strength = .87;
            stroke.points.clear();
            whole.strokes.push_back(stroke);
            part.strokes.push_back(stroke);
            auto& path = whole.strokes.front().points;
            for (int i = 0; i < points; ++i) {
                path.push_back({.5 + .54 * std::cos(i * .09), .5 + .42 * std::sin(i * .11)});
                part.strokes.front().points.assign(i ? path.end()-2 : path.begin(), path.end());
                part.apply(live, width, height, false);
            }
            whole.apply(reference, width, height, false);
            float worst = 0.f;
            for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
                worst = std::max(worst, std::abs(live[y][x] - reference[y][x]));
            }
            check(worst < 1.e-6f, "incremental brush matches full replay");
        }
        std::cout << "Mask sampling tests passed\n";
        {
            // A photo of buildings with a far-off bus, a rock only a close-up
            // calls a vehicle, a wall only the whole photo does, and a bag
            // nobody can name.
            namespace views = rtengine::aimaskviews;
            constexpr int W = 600, H = 400;
            std::vector<array2D<float>> maps(views::kClasses);
            for (auto& map : maps) map(W, H, ARRAY2D_CLEAR_DATA);
            views::Grid close[2];
            for (auto& g : close) g.reset(W, H);
            const auto fill = [&](int x0, int y0, int x1, int y1, int cls, float whole, float a, float b) {
                for (int y = y0; y < y1; ++y) {
                    for (int x = x0; x < x1; ++x) {
                        for (int c = 0; c < views::kClasses; ++c) maps[c][y][x] = close[0].p[c][y * W + x] = close[1].p[c][y * W + x] = 0.f;
                        maps[cls][y][x] = whole;
                        maps[4][y][x] += 1.f - whole;
                        close[0].p[cls][y * W + x] = a;
                        close[0].p[4][y * W + x] += 1.f - a;
                        close[1].p[cls][y * W + x] = b;
                        close[1].p[4][y * W + x] += 1.f - b;
                    }
                }
            };
            fill(0, 0, W, H, 4, 1.f, 1.f, 1.f);
            fill(100, 100, 130, 115, views::kVehicle, .25f, .9f, .8f);
            fill(300, 100, 380, 160, views::kVehicle, .01f, .95f, .95f);
            fill(450, 100, 520, 160, views::kVehicle, .7f, .01f, .01f);
            for (int y = 250; y < 330; ++y) {
                for (int x = 200; x < 260; ++x) {
                    const float is[views::kClasses] = {.15f, .3f, 0.f, .35f, .1f, 0.f, 0.f, .1f};
                    for (int c = 0; c < views::kClasses; ++c) maps[c][y][x] = close[0].p[c][y * W + x] = close[1].p[c][y * W + x] = is[c];
                }
            }
            const views::Grid whole = views::shrink(maps);
            const views::Grid votes = views::votes(whole, close[0], close[1]);
            bool askedBag = false;
            for (const auto& points : views::questions(whole, votes)) {
                askedBag = askedBag || (points[0][0] * W > 200 && points[0][0] * W < 260 && points[0][1] * H > 250 && points[0][1] * H < 330);
            }
            check(askedBag, "a thing without a name is outlined");
            views::Outline bag;
            bag.score = .95f;
            for (int y = 0; y < views::kLogits; ++y) {
                for (int x = 0; x < views::kLogits; ++x) {
                    const float px = (x + .5f) * W / views::kLogits, py = (y + .5f) * H / views::kLogits;
                    bag.logits.push_back(px > 200 && px < 260 && py > 250 && py < 330 ? 12.f : -12.f);
                }
            }
            check(views::usable(bag, true), "a firm outline is usable");
            views::settle(maps, whole, close[0], close[1], votes, {bag}, false);
            check(maps[views::kVehicle][107][115] > .8f, "a far-off vehicle both close-ups see is found");
            check(maps[views::kVehicle][130][340] < .1f, "a close-up alone does not make a vehicle");
            check(maps[views::kVehicle][130][485] < .1f, "a vehicle no close-up sees is dropped");
            check(maps[views::kObject][290][230] > .9f && maps[views::kPerson][290][230] < .05f && maps[3][290][230] < .05f,
                  "a thing without a name is an object, not a person or a plant");
            bool whole1 = true;
            for (int y = 0; y < H; ++y) {
                for (int x = 0; x < W; ++x) {
                    float sum = 0.f;
                    for (const auto& map : maps) sum += map[y][x];
                    whole1 = whole1 && std::fabs(sum - 1.f) < .01f;
                }
            }
            check(whole1, "class shares still add up to one");
        }
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
    return 0;
}
