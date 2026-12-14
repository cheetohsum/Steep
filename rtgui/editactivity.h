#pragma once

#include <atomic>
#include <glib.h>

namespace steep {

// GUI events renew a short quiet period. Worker pools only read the
// deadline. A missing release, photo switch or destroyed widget cannot
// leave background work permanently paused.
class EditActivity {
    std::atomic<gint64> until_{0};

public:
    void note(gint64 now = g_get_monotonic_time())
    {
        until_.store(now + 200000, std::memory_order_relaxed);
    }

    bool active(gint64 now = g_get_monotonic_time()) const
    {
        return now < until_.load(std::memory_order_relaxed);
    }
};

inline EditActivity& editActivity()
{
    static EditActivity activity;
    return activity;
}

} // namespace steep
