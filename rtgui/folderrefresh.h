// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace steep {
namespace browser {

// A listing proves presence only for exact regular-file paths. An omitted
// name may be filtered, hidden, empty, outside the recursion quota, or in
// an unreadable directory. Only an explicit failed probe proves absence.
class PendingPhotoChecks {
    std::unordered_set<std::string> unresolved_;

public:
    explicit PendingPhotoChecks(std::vector<std::string> names)
    {
        unresolved_.reserve(names.size());
        for (auto& name : names) {
            unresolved_.insert(std::move(name));
        }
    }

    void listed(const std::string& path, bool regular, bool symlink)
    {
        if (regular && !symlink) {
            unresolved_.erase(path);
        }
    }

    template<class Exists, class Missing>
    void checkRemaining(Exists exists, Missing& missing) const
    {
        for (const auto& path : unresolved_) {
            if (!exists(path)) {
                missing.emplace(path);
            }
        }
    }
};

// Keep listing order and the catalog's alias rules. A repeat notification
// with the same exact paths needs neither a fresh index nor a replacement
// copy. Only additions can require comparison with the old canonical keys.
template<class Path, class SamePath, class PathKey>
bool folderListingChanged(const std::vector<Path>& previous, const std::vector<Path>& listing,
                          std::vector<Path>& additions, SamePath same, PathKey key)
{
    const auto difference = std::mismatch(previous.begin(), previous.end(), listing.begin(), listing.end(), same);
    if (difference.second == listing.end()) {
        return difference.first != previous.end();
    }

    auto stop = listing.end();
    auto oldEnd = previous.end();
    while (stop != difference.second && oldEnd != difference.first && same(*(stop - 1), *(oldEnd - 1))) {
        --stop;
        --oldEnd;
    }
    if (stop != difference.second) {
        std::unordered_set<std::string> existing;
        existing.reserve(previous.size());
        for (const auto& path : previous) {
            existing.insert(key(path));
        }
        for (auto it = difference.second; it != stop; ++it) {
            if (!existing.count(key(*it))) {
                additions.push_back(*it);
            }
        }
    }
    return true;
}

} // namespace browser
} // namespace steep
