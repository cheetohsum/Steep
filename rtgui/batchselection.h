// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <unordered_map>
#include <vector>

namespace steep
{

enum class BatchAction { Cancel, Head, Tail };

// Caller holds entryRW. The writer and the next running job can both be
// pinned at the front. Only dereference live queue entries, never a pointer
// from a selection that could already have finished. Return cancelled jobs
// once each in selection order for profile release and deferred deletion.
template<class Entry>
std::vector<Entry*> changeBatchSelection(std::vector<Entry*>& queue,
                                         const std::vector<Entry*>& selection,
                                         BatchAction action)
{
    if (queue.empty() || selection.empty()) {
        return {};
    }

    std::vector<Entry*> taken(selection.size(), nullptr);
    if (selection.size() == 1) {
        // Individual row buttons need no hash table.
        const auto pos = std::find(queue.begin(), queue.end(), selection.front());
        if (pos == queue.end() || (*pos)->processing) {
            return {};
        }
        taken.front() = *pos;
        queue.erase(pos);
    } else {
        std::unordered_map<Entry*, std::size_t> positions;
        positions.reserve(selection.size());
        for (std::size_t i = 0; i < selection.size(); ++i) {
            // Repeated head inserts ran in reverse order. If the same job
            // occurs twice, head keeps its first position, tail its last.
            const auto slot = positions.emplace(selection[i], i);
            if (!slot.second && action == BatchAction::Tail) {
                slot.first->second = i;
            }
        }
        queue.erase(std::remove_if(queue.begin(), queue.end(), [&](Entry* entry) {
            if (entry->processing) {
                return false;
            }
            const auto slot = positions.find(entry);
            if (slot == positions.end()) {
                return false;
            }
            taken[slot->second] = entry;
            return true;
        }), queue.end());
        taken.erase(std::remove(taken.begin(), taken.end(), nullptr), taken.end());
    }

    if (action == BatchAction::Cancel) {
        return taken;
    }

    // Erasing keeps the original capacity. The untouched rows retain their
    // order and the selected rows move as one contiguous block.
    const auto dest = action == BatchAction::Head
        ? std::find_if(queue.begin(), queue.end(), [](Entry* entry) { return !entry->processing; })
        : queue.end();
    queue.insert(dest, taken.begin(), taken.end());
    return {};
}

} // namespace steep
