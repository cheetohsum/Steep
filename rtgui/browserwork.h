// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <string>
#include <unordered_set>
#include <vector>

namespace steep {
namespace browser {

// GTK thread only. A rapid A -> B -> A reversal and a sequence of
// filmstrip clicks both compete with the speculative second RAW decode.
// Expire the hint if the real open is delayed (e.g. a cold disk).
class RawSelectionBurst
{
    using Clock = std::chrono::steady_clock;
    Clock::time_point last{};
    bool consecutive = false;

public:
    static constexpr int windowMs = 500;

    void record(bool raw, Clock::time_point now)
    {
        consecutive = raw && last != Clock::time_point{}
            && now - last <= std::chrono::milliseconds(int(windowMs));
        last = raw ? now : Clock::time_point{};
    }

    bool active(Clock::time_point now) const
    {
        return consecutive && now - last <= std::chrono::milliseconds(int(windowMs));
    }
};

// Called on GTK before the worker takes thumbnail references. Never
// send widget pointers to the worker or mutate the browser selection.
template<class Entry, class Base>
void visibleFirst(std::vector<Entry*>& work, const std::vector<Base*>& visible)
{
    if (visible.empty() || work.size() < 2) return;
    const std::unordered_set<Base*> onScreen(visible.begin(), visible.end());
    std::stable_partition(work.begin(), work.end(),
        [&](Entry* item) { return onScreen.count(item) != 0; });
}

// Monitor bursts usually remove regular files. A directory addition or
// unknown change always wins over the cheaper name-only check.
class FolderChanges
{
    bool rescan = false;
    std::unordered_set<std::string> removed;

public:
    void record(const std::string& removedName)
    {
        if (removedName.empty()) {
            rescan = true;
            removed.clear();
        } else if (!rescan) {
            removed.insert(removedName);
        }
    }

    template<class Rows, class Name>
    bool affectsTree(const Rows& rows, Name name) const
    {
        if (rescan) return true;
        for (const auto& row : rows) {
            if (removed.count(name(row))) return true;
        }
        return false;
    }
};

// Keep selection order and the range anchor. Erasing each rejection as the
// folder is filtered would repeatedly move the tail of a large selection.
template<class Entry>
bool pruneSelection(std::vector<Entry*>& selected, Entry*& lastClicked, Entry*& anchor)
{
    bool keepAnchor = false;
    const auto end = std::remove_if(selected.begin(), selected.end(), [&](Entry* entry) {
        if (!entry->filtered) {
            if (entry == anchor) keepAnchor = true;
            return false;
        }
        entry->selected = false;
        if (entry == lastClicked) lastClicked = nullptr;
        return true;
    });
    if (!keepAnchor) anchor = nullptr;
    if (end == selected.end()) return false;
    selected.erase(end, selected.end());
    return true;
}

template<class Entry>
void useInitialTilesIfEmpty(std::vector<Entry*>& viewport, const std::vector<Entry*>& drawable)
{
    if (!viewport.empty()) return;
    const auto count = std::min<std::size_t>(drawable.size(), 64);
    viewport.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (!drawable[i]->filtered) viewport.push_back(drawable[i]);
    }
}

// Spread the old 90-frame sweep across frames instead of taking thousands of
// entry locks in a single paint. Preserve the same nearby thumbnail buffers.
template<class Entry>
void evictSlice(const std::vector<Entry*>& entries, std::size_t& cursor,
                std::size_t firstVisible, std::size_t lastVisible)
{
    constexpr std::size_t margin = 150;
    constexpr std::size_t interval = 90;
    const auto size = entries.size();
    if (size < 400) {
        cursor = 0;
        return;
    }
    if (cursor >= size) cursor = 0;
    const auto end = std::min(size, cursor + (size + interval - 1) / interval);
    const auto lo = firstVisible > margin ? firstVisible - margin : 0;
    const auto hi = lastVisible + margin + 1;
    while (cursor < end) {
        if (cursor < lo || cursor >= hi) entries[cursor]->releaseOffscreenBuffers();
        ++cursor;
    }
}

} // namespace browser
} // namespace steep
