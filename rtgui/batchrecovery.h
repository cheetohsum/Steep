// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <string>
#include <unordered_map>

#include <glib/gstdio.h>

namespace steep
{

// queue.csv names one private recovery profile per job. Both old and new
// readers skip rows with missing profiles. Removing a committed job's PP3
// retires that row even if the process stops before the next checkpoint.
// Access only under the same lock as the queue.
class BatchRecovery
{
public:
    // New submissions have UUIDs. Older queues can share a profile if two
    // names collided. Keep it until the last such job leaves the queue.
    void restored(const std::string& path)
    {
        ++restored_[path];
    }

    bool release(const std::string& path)
    {
        auto it = restored_.find(path);
        if (it == restored_.end()) {
            return true;
        }
        if (--it->second) {
            return false;
        }
        restored_.erase(it);
        return true;
    }

    // Only call after the output was published. A shared or undeletable
    // profile needs an immediate CSV rewrite to prevent replay. Otherwise
    // compact at half size, for fewer than 2N rows written over a full run.
    bool commit(const std::string& path, std::size_t remaining)
    {
        const bool retired = !path.empty() && release(path) && g_remove(path.c_str()) == 0;
        ++stale_;
        return !retired || retry_ || stale_ >= remaining;
    }

    bool checkpoint(bool saved)
    {
        retry_ = !saved;
        if (saved) {
            stale_ = 0;
        }
        return saved;
    }

private:
    std::unordered_map<std::string, std::size_t> restored_;
    std::size_t stale_ = 0;
    bool retry_ = false;
};

} // namespace steep
