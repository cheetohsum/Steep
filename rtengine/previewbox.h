// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>
#include <new>
#include <utility>

namespace rtengine {

// Keep pre-WB box sums for two recurring geometries (navigator and crop).
// Populated under getImageMutex. A one-off geometry only records its key.
class PreviewBoxes {
public:
    struct Geometry {
        int x, y, w, h, skip, maxx, maxy;

        bool operator==(const Geometry& g) const
        {
            return x == g.x && y == g.y && w == g.w && h == g.h
                && skip == g.skip && maxx == g.maxx && maxy == g.maxy;
        }
    };

    struct RGB { float r, g, b; };

    struct Entry {
        Geometry key{};
        std::unique_ptr<RGB[]> data;
        bool ready = false;
        int left = 0, top = 0, right = 0, bottom = 0;

        bool reusable(int x, int y) const
        {
            return ready && (y >= bottom || y + key.skip <= top || x >= right || x + key.skip <= left);
        }

        void finish()
        {
            ready = true;
            left = right = top = bottom = 0;
        }
    };

    Entry* acquire(const Geometry& key)
    {
        const auto pixels = std::size_t(key.w) * key.h;
        if (key.skip <= 1 || key.w <= 0 || key.h <= 0 || pixels > 2 * 1024 * 1024) {
            return nullptr;
        }
        if (!(current.key == key)) {
            std::swap(current, other);
            if (!(current.key == key)) {
                current = Entry{};
                current.key = key;
                return nullptr;
            }
        }
        if (!current.data) {
            current.data.reset(new (std::nothrow) RGB[pixels]);
        }
        return current.data ? &current : nullptr;
    }

    // Opposed recovery edits just one rectangle. Both the previous and new
    // rectangles matter if a WB change moves the recovered area.
    void dirty(int x, int y, int w, int h)
    {
        if (w <= 0 || h <= 0) {
            return;
        }
        for (auto* e : {&current, &other}) {
            if (e->ready) {
                e->left = e->right ? std::min(e->left, x) : x;
                e->top = e->bottom ? std::min(e->top, y) : y;
                e->right = std::max(e->right, x + w);
                e->bottom = std::max(e->bottom, y + h);
            }
        }
    }

    void reset()
    {
        current = Entry{};
        other = Entry{};
    }

    std::size_t bytes() const
    {
        std::size_t total = 0;
        for (const auto* e : {&current, &other}) {
            if (e->data) {
                total += std::size_t(e->key.w) * e->key.h * sizeof(RGB);
            }
        }
        return total;
    }
private:
    Entry current, other;
};

} // namespace rtengine
