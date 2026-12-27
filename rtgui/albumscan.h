// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace steep {
namespace browser {

// One owner at a time. The IO lane fills a batch and the UI hands the
// paths and their precomputed keys to the normal preview queue in order.
template<class Path>
class AlbumScan {
    std::vector<Path> files_;
    std::size_t next_ = 0;
    std::size_t found_ = 0;

public:
    std::vector<Path> paths;
    std::vector<std::string> keys;

    explicit AlbumScan(const std::vector<Path>& files) : files_(files) {}

    bool done() const { return next_ == files_.size(); }

    template<class Exists, class Key, class Expired>
    bool read(const std::atomic<bool>& cancelled, Exists exists, Key key, Expired expired)
    {
        paths.clear();
        keys.clear();
        // Queue the first hit immediately, then fill the viewport in
        // small batches before switching to bulk transfers. Bound probes
        // as well as hits, since an album can contain only missing files.
        const std::size_t limit = found_ == 0 ? 1 : (found_ < 97 ? 32 : 256);
        const auto start = next_;
        while (!done() && next_ - start < 256 && paths.size() < limit) {
            if (cancelled.load()) {
                return false;
            }
            auto& path = files_[next_++];
            if (!path.empty() && exists(path)) {
                keys.push_back(key(path));
                paths.push_back(std::move(path));
                ++found_;
            }
            if (expired()) {
                break;
            }
        }
        return !cancelled.load();
    }
};

} // namespace browser
} // namespace steep
