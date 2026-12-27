// SPDX-License-Identifier: GPL-3.0-or-later
#include "rtgui/browserwork.h"

#include <iostream>

namespace {
struct Tile {
    bool filtered = false;
    bool selected = true;
    int releases = 0;
    void releaseOffscreenBuffers() { ++releases; }
};
}

int main()
{
    using namespace steep::browser;
    std::vector<Tile> photos(10000);
    std::vector<Tile*> entries;
    for (auto& photo : photos) entries.push_back(&photo);

    // Selection order can differ from the current sort order.
    std::vector<Tile*> selected(entries.rbegin(), entries.rend());
    auto* anchor = entries[30];
    auto* clicked = entries[31];
    for (std::size_t i = 0; i < photos.size(); ++i) photos[i].filtered = i % 3 != 0;
    if (!pruneSelection(selected, clicked, anchor) || clicked || anchor != entries[30]) return 1;
    if (selected.size() != 3334 || selected.front() != entries[9999] || selected.back() != entries[0]) return 2;
    if (pruneSelection(selected, clicked, anchor)) return 3;
    for (auto& photo : photos) {
        if (photo.filtered == photo.selected) return 4;
        photo.filtered = true;
    }
    if (!pruneSelection(selected, clicked, anchor) || anchor || !selected.empty()) return 5;

    // Clearing a filter must not repopulate the selection. A viewport
    // midway through a folder never pulls in the first 64 images.
    for (auto& photo : photos) photo.filtered = false;
    if (pruneSelection(selected, clicked, anchor) || !selected.empty()) return 6;
    std::vector<Tile*> viewport(entries.begin() + 5000, entries.begin() + 5032);
    useInitialTilesIfEmpty(viewport, entries);
    if (viewport.size() != 32 || viewport.front() != entries[5000]) return 7;
    viewport.clear();
    photos[0].filtered = true;
    useInitialTilesIfEmpty(viewport, entries);
    if (viewport.size() != 63 || viewport.front() != entries[1] || viewport.back() != entries[63]) return 8;

    std::size_t cursor = 0, peak = 0;
    for (int frame = 0; frame < 90; ++frame) {
        const auto start = cursor;
        evictSlice(entries, cursor, 5000, 5031);
        peak = std::max(peak, cursor - start);
    }
    if (cursor != entries.size() || peak > 112) return 9;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (photos[i].releases != int(i < 4850 || i > 5181)) return 10;
    }
    entries.resize(600);
    evictSlice(entries, cursor, 0, 20);
    if (cursor != 7 || photos[0].releases != 1) return 11;
    entries.resize(100);
    evictSlice(entries, cursor, 0, 20);
    if (cursor != 0) return 12;

    const std::vector<std::string> dirs{"Day 1", "Day 2", "folder.pp3"};
    int visited = 0;
    const auto key = [&](const std::string& name) { ++visited; return name; };
    FolderChanges changes;
    for (int i = 0; i < 1000; ++i) changes.record(std::to_string(i) + ".pp3");
    if (changes.affectsTree(dirs, key) || visited != 3) return 13;
    changes.record("folder.pp3");
    if (!changes.affectsTree(dirs, key)) return 14;
    changes.record("");
    changes.record("file.temp");
    visited = 0;
    if (!changes.affectsTree(dirs, key) || visited != 0) return 15;
    // A rapid reversal must suppress the redundant RAW decode as well
    // as a forward scrub. A slow actual load, non-RAW or ordinary pause
    // resets the hint; comparison rendering itself remains independent.
    using Ms = std::chrono::milliseconds;
    const auto t = std::chrono::steady_clock::time_point{} + Ms(1000);
    RawSelectionBurst burst;
    if (burst.active(t)) return 16;
    burst.record(true, t); // A
    if (burst.active(t)) return 17;
    burst.record(true, t + Ms(250)); // B
    if (!burst.active(t + Ms(300))) return 18;
    burst.record(true, t + Ms(500)); // A again
    if (!burst.active(t + Ms(550)) || burst.active(t + Ms(1001))) return 19;
    burst.record(true, t + Ms(1100));
    if (burst.active(t + Ms(1150))) return 20;
    burst.record(false, t + Ms(1175));
    burst.record(true, t + Ms(1225));
    if (burst.active(t + Ms(1300))) return 21;

    // Prioritize only selected visible photos. Preserve both groups'
    // order and leave the selection itself intact for history.
    const std::vector<Tile*> original{entries[4], entries[3], entries[2], entries[1]};
    auto work = original;
    visibleFirst(work, std::vector<Tile*>{entries[1], entries[3], entries[5]});
    if (work != std::vector<Tile*>{entries[3], entries[1], entries[4], entries[2]}) return 22;
    if (original.front() != entries[4] || original.back() != entries[1]) return 23;

    std::cout << "10,000 tiles, max sweep slice " << peak
              << ", selection, viewport, directory changes and RAW bursts passed\n";
}
