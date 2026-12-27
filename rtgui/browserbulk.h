// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace steep {
namespace browser {

// A photo can move successfully even if a later cache or PP3 operation
// throws. Reconcile those successes exactly once, after using the selection.
template<class Path, class Entries, class Transfer, class Reconcile>
void transferSelection(const Entries& entries, Transfer transfer, Reconcile reconcile)
{
    std::set<Path> moved;
    try {
        for (auto* entry : entries) {
            transfer(entry, moved);
        }
    } catch (...) {
        if (!moved.empty()) reconcile(moved);
        throw;
    }
    if (!moved.empty()) reconcile(moved);
}

// The browser uses original filenames. The catalog also accepts aliases
// of those paths, so use its normalised keys when compacting its lists.
template<class Path, class PathKey>
void removeCatalogPaths(const std::set<Path>& moved, std::vector<Path>& files,
                        std::unordered_set<std::string>& queued, PathKey key)
{
    if (moved.empty()) return;
    std::unordered_set<std::string> keys;
    keys.reserve(moved.size());
    for (const auto& path : moved) {
        const auto value = key(path);
        keys.insert(value);
        queued.erase(value);
    }
    files.erase(std::remove_if(files.begin(), files.end(), [&](const Path& path) {
        return keys.count(key(path)) != 0;
    }), files.end());
}

// Compact both vectors once. A removed anchor need not be selected, and
// selection order may be different from the order in the grid.
template<class Entry, class Paths, class Detach>
bool detachEntries(std::vector<Entry*>& grid, std::vector<Entry*>& selected,
                   Entry*& clicked, Entry*& anchor, const Paths& names, Detach detach)
{
    const auto end = std::remove_if(grid.begin(), grid.end(), [&](Entry* entry) {
        if (!names.count(entry->filename)) return false;
        if (clicked == entry) clicked = nullptr;
        if (anchor == entry) anchor = nullptr;
        entry->selected = false;
        detach(entry);
        return true;
    });
    if (end == grid.end()) return false;
    grid.erase(end, grid.end());
    const auto first = std::remove_if(selected.begin(), selected.end(),
        [](const Entry* entry) { return !entry->selected; });
    if (first == selected.end()) return false;
    selected.erase(first, selected.end());
    return true;
}

} // namespace browser
} // namespace steep
