// SPDX-License-Identifier: GPL-3.0-or-later
// No GTK initialization. Use only a disposable trace in a private directory.
#include "rtgui/workerpriority.h"
#include "rtengine/memguard.h"
// Match rawimagesource.cc where the RAW fopen overload is already visible.
#include "rtengine/myfile.h"
#include "rtengine/opentrace.h"

#include <iostream>
#include <thread>

int main()
{
    using rtengine::MemGuard;
    const auto physical = MemGuard::physicalMemoryBytes();
    const auto own = MemGuard::processPrivateBytes();
    const auto available = MemGuard::commitHeadroomBytes();
    std::cout << "RAM=" << physical << " process=" << own << " headroom=" << available << '\n';
    if (!physical || !own || available == ~0ULL || !MemGuard::budgetBytes()) {
        return 1;
    }

    char* dir = g_dir_make_tmp("steep-trace-XXXXXX", nullptr);
    if (!dir || !g_setenv("USERPROFILE", dir, TRUE) || !g_setenv("HOME", dir, TRUE)) return 2;
    FILE* trace = rtengine::openSelectionTrace();
    if (!trace) return 3;
    std::fputs("test", trace);
    std::fclose(trace);
    char* path = g_build_filename(dir, "steep-fileSel.log", nullptr);
    const bool ok = g_file_test(path, G_FILE_TEST_IS_REGULAR) && g_remove(path) == 0 && g_rmdir(dir) == 0;
    g_free(path);
    g_free(dir);
    if (!ok) return 4;

    bool restored = true;
    std::thread worker([&]() {
#if defined(__linux__)
        const int initial = sched_getscheduler(0);
#endif
        steep::setWorkerPriority(steep::WorkerPriority::Background);
        steep::setWorkerPriority(steep::WorkerPriority::Normal);
#if defined(__linux__)
        restored = sched_getscheduler(0) == initial;
#endif
    });
    worker.join();
    return restored ? 0 : 5;
}
