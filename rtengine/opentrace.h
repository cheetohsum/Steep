// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdio>
#include <glib.h>
#include <glib/gstdio.h>

namespace rtengine {

// Match tools/analyze_filesel_log.py. A backslash on Unix would put the
// trace beside the home directory and usually fail to open it altogether.
inline FILE* openSelectionTrace()
{
    const char* home = g_getenv("USERPROFILE");
    if (!home || !*home) {
        home = g_getenv("HOME");
    }
    char* path = g_build_filename(home && *home ? home : ".", "steep-fileSel.log", nullptr);
    // On Unix GLib aliases g_fopen to fopen. Unqualified lookup inside
    // the engine can select rtengine::fopen(const char*, bool) for RAWs.
    FILE* const file = ::g_fopen(path, "a");
    g_free(path);
    return file;
}

} // namespace rtengine
