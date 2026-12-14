// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#ifdef _WIN32
#include "rtengine/leanwindows.h"
#elif defined(__APPLE__)
#include <pthread/qos.h>
#elif defined(__linux__)
#include <sched.h>
#endif

namespace steep {

enum class WorkerPriority { Background, Normal, Foreground };

// Dedicated workers only. Never change the GTK thread or process priority.
// Failure is harmless: the queue still enforces foreground ordering.
inline void setWorkerPriority(WorkerPriority priority)
{
#ifdef _WIN32
    // The navigation code can also boost or demote a worker by handle.
    SetThreadPriority(GetCurrentThread(), priority == WorkerPriority::Background ? THREAD_PRIORITY_BELOW_NORMAL
        : priority == WorkerPriority::Foreground ? THREAD_PRIORITY_ABOVE_NORMAL : THREAD_PRIORITY_NORMAL);
#elif defined(__APPLE__)
    const auto qos = priority == WorkerPriority::Background ? QOS_CLASS_UTILITY
        : priority == WorkerPriority::Foreground ? QOS_CLASS_USER_INITIATED : QOS_CLASS_DEFAULT;
    static thread_local auto current = QOS_CLASS_UNSPECIFIED;
    if (current != qos && pthread_set_qos_class_self_np(qos, 0) == 0) {
        current = qos;
    }
#elif defined(__linux__) && defined(SCHED_BATCH)
    // BATCH yields wake-up preference to interactive tasks. Unlike raising
    // the nice value, this lets a visible job return to normal unprivileged.
    // Leave inherited non-default policies alone.
    static thread_local int current = sched_getscheduler(0) == SCHED_OTHER ? SCHED_OTHER : -1;
    const int wanted = priority == WorkerPriority::Background ? SCHED_BATCH : SCHED_OTHER;
    if (current >= 0 && current != wanted) {
        sched_param param{};
        if (sched_setscheduler(0, wanted, &param) == 0) {
            current = wanted;
        }
    }
#else
    (void)priority;
#endif
}

} // namespace steep
