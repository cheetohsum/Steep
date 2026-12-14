#pragma once

#include <fcntl.h>
#include <string>
#include <glib.h>
#include <glib/gstdio.h>
#ifdef _WIN32
#include "rtengine/leanwindows.h"
#else
#include <unistd.h>
#endif

namespace steep {

enum class ExportPolicy { Unique, ReplaceOrNumber, Replace, Create };

namespace export_detail {

inline bool publish(const std::string& from, const std::string& to, bool replace)
{
#ifdef _WIN32
    auto src = g_utf8_to_utf16(from.c_str(), -1, nullptr, nullptr, nullptr);
    auto dst = g_utf8_to_utf16(to.c_str(), -1, nullptr, nullptr, nullptr);
    const bool moved = src && dst && MoveFileExW(
        reinterpret_cast<LPCWSTR>(src), reinterpret_cast<LPCWSTR>(dst),
        MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0));
    g_free(src);
    g_free(dst);
    return moved;
#else
    // link creates a new name atomically or fails if it was taken mid-encode.
    // The temporary name is unlinked by the caller.
    return replace ? g_rename(from.c_str(), to.c_str()) == 0
                   : ::link(from.c_str(), to.c_str()) == 0;
#endif
}

} // namespace export_detail

// Encode once, publish only on success. The encoder must close its files
// before returning true. Returns the actual output path, or empty on failure.
template<class Encoder>
std::string writeExport(const std::string& target, ExportPolicy policy, Encoder encode)
{
    if (target.empty()) {
        return {};
    }
    const auto base = target.find_last_of(G_DIR_SEPARATOR_S "/") + 1;
    const auto dot = target.find_last_of('.');
    const auto split = dot != std::string::npos && dot > base ? dot : target.size();
    const auto ext = target.substr(split);
    auto uuid = g_uuid_string_random();
    const auto temp = target.substr(0, base) + ".steep-" + uuid + ext;
    g_free(uuid);

    const int fd = g_open(temp.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0666);
    if (fd < 0) {
        return {};
    }
    struct Cleanup {
        const std::string& path;
        ~Cleanup() { g_remove(path.c_str()); }
    } cleanup{temp};

    GStatBuf info;
    if (!g_close(fd, nullptr) || !encode(temp) ||
        g_stat(temp.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_size == 0) {
        return {};
    }

    const int attempts = (policy == ExportPolicy::Replace || policy == ExportPolicy::Create) ? 1 : 100;
    for (int i = 0; i < attempts; ++i) {
        const auto path = i ? target.substr(0, split) + "-" + std::to_string(i) + ext : target;
        if (export_detail::publish(temp, path, !i && (policy == ExportPolicy::Replace || policy == ExportPolicy::ReplaceOrNumber))) {
            return path;
        }
        // Preserve the locked-file fallback, but never mask unrelated I/O errors.
        if (!g_file_test(path.c_str(), G_FILE_TEST_EXISTS)) {
            break;
        }
    }
    return {};
}

} // namespace steep
