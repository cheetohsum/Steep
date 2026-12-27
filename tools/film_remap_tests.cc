// SPDX-License-Identifier: GPL-3.0-or-later
#include "rtengine/filmremap.h"

#include <iostream>
#include <vector>

namespace {
struct Image {
    using Plane = std::vector<std::vector<float>>;
    int W, H;
    Plane L, a, b;
    Image(int w, int h) : W(w), H(h), L(h, std::vector<float>(w)), a(L), b(L) {}
};
}

int main()
{
    // Include tiny, unaligned and partial edge cells, lightness steps,
    // saturated highlights and non-zero chroma corrections.
    float worst = 0;
    for (int step : {2, 3, 4}) {
        for (int w : {1, 2, 3, 4, 5, 6, 12, 13, 14, 15, 64, 65, 66, 67, 127, 130, 1558, 4099}) {
            Image original(w, 69), base((w + step - 1) / step, (69 + step - 1) / step), delta(base.W, base.H);
            for (int y = 0; y < original.H; ++y) {
                for (int x = 0; x < w; ++x) {
                    original.L[y][x] = ((x + y) % 7 == 0) ? 65535.f : float((x * 307 + y * 911) % 42000);
                    original.a[y][x] = float(x * 11);
                    original.b[y][x] = float(-y * 3);
                }
            }
            for (int y = 0; y < base.H; ++y) {
                for (int x = 0; x < base.W; ++x) {
                    base.L[y][x] = x < base.W / 2 ? 1000.f : 35000.f;
                    delta.L[y][x] = float((x * 317 + y * 277) % 8000 - 4000);
                    delta.a[y][x] = float(20 * x - 55);
                    delta.b[y][x] = float(73 - 40 * y);
                }
            }
            Image fast = original;
            for (int y = 0; y < original.H; ++y) {
                rtengine::filmremap::applyRow(original, base, delta, y, step, false);
                rtengine::filmremap::applyRow(fast, base, delta, y, step, true);
                for (auto channel : {&Image::L, &Image::a, &Image::b}) {
                    for (int x = 0; x < w; ++x) {
                        const float error = std::abs((original.*channel)[y][x] - (fast.*channel)[y][x]);
                        if (!(error <= .02f)) {
                            std::cerr << "Film remap difference " << error << " at " << x << "," << y << " step " << step << " width " << w << '\n';
                            return 1;
                        }
                        worst = std::max(worst, error);
                    }
                }
            }
        }
    }
    std::cout << "Film Lab preview max channel difference (16-bit scale): " << worst << '\n';
}
