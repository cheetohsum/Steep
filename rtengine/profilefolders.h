// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <glib/gstdio.h>
#if defined(__linux__) || defined(__APPLE__)
#include <cerrno>
#include <dirent.h>
#endif
#endif
#include <glibmm/fileutils.h>
#include <glibmm/miscutils.h>

namespace rtengine {
namespace detail {

// Lives only for one ProfileStore rebuild. The two consumers (parallel file
// loading and ordered menu construction) share the same directory listings.
class ProfileFolders
{
public:
    struct Entry {
        Glib::ustring name;
        Glib::ustring path;
        bool directory;
        std::size_t slot = Glib::ustring::npos;
    };

    explicit ProfileFolders(const Glib::ustring& suffix) : extension(suffix) {}

    void collect(const Glib::ustring& path, unsigned depth = 0)
    {
        // Keep the old limit on speculative loads. The menu walk can still
        // discover deeper profiles and load them synchronously.
        if (depth > 16) {
            return;
        }
        if (auto* entries = read(path, depth)) {
            for (auto& entry : *entries) {
                if (entry.directory) {
                    collect(entry.path, depth + 1);
                } else if (entry.slot == Glib::ustring::npos) {
                    entry.slot = files.size();
                    files.push_back(entry.path);
                }
            }
        }
    }

    std::vector<Glib::ustring> files;

    std::vector<Entry>* read(const Glib::ustring& path, unsigned depth)
    {
        if (path.empty() || depth > 255) {
            return nullptr;
        }

        // A link to a sibling is a distinct menu path. Only suppress links
        // back to an ancestor of this particular depth-first walk.
        const auto stamp = revision(path);
        const auto& id = std::get<0>(stamp);
        ancestors.resize(depth);
        if (id.second && std::find(ancestors.begin(), ancestors.end(), id) != ancestors.end()) {
            return nullptr;
        }
        ancestors.push_back(id);

        auto& folder = folders[path.raw()];
        if (id.second && folder.stamp == stamp) {
            return &folder.entries;
        }

        // A directory may change or disappear while the workers load PP3s.
        // Discard its slots too, so replacements are loaded from the new list.
        folder = {};
        try {
#if defined(_WIN32) || defined(__linux__) || defined(__APPLE__)
            // Reuse the type information from enumeration. On an incomplete
            // listing start over with GLib, never mix two partial results.
            if (id.second && readNative(path, folder.entries)) {
                folder.stamp = stamp;
                return &folder.entries;
            }
            folder.entries.clear();
#endif
            Glib::Dir dir(path);
            for (const auto& filename : dir) {
                const Glib::ustring name = filename;
                if (name == "." || name == "..") {
                    continue;
                }
                const Glib::ustring full = Glib::build_filename(path, name);
                const bool directory = Glib::file_test(full, Glib::FILE_TEST_IS_DIR);
                if (directory || isProfile(name)) {
                    folder.entries.push_back({name, full, directory});
                }
            }
            folder.stamp = stamp;
            return &folder.entries;
        } catch (const Glib::Exception&) {
            folder = {};
            return nullptr;
        }
    }

private:
#ifdef _WIN32
    static std::unique_ptr<gunichar2, decltype(&g_free)> widePath(const Glib::ustring& path)
    {
        return {g_utf8_to_utf16(path.c_str(), -1, nullptr, nullptr, nullptr), g_free};
    }

    bool readNative(const Glib::ustring& path, std::vector<Entry>& entries) const
    {
        const auto pattern = widePath(Glib::build_filename(path, "*"));
        if (!pattern) {
            return false;
        }
        WIN32_FIND_DATAW data;
        const HANDLE handle = FindFirstFileW(reinterpret_cast<const wchar_t*>(pattern.get()), &data);
        if (handle == INVALID_HANDLE_VALUE) {
            return false;
        }
        const std::unique_ptr<void, decltype(&FindClose)> search(handle, FindClose);
        do {
            const std::unique_ptr<gchar, decltype(&g_free)> filename(
                g_utf16_to_utf8(reinterpret_cast<const gunichar2*>(data.cFileName),
                                -1, nullptr, nullptr, nullptr), g_free);
            if (!filename) {
                return false;
            }
            const Glib::ustring name(filename.get());
            if (name == "." || name == "..") {
                continue;
            }
            // Follow the target of junctions and symlinks just as the GLib walk does.
            const auto full = Glib::build_filename(path, name);
            const bool directory = data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT
                ? Glib::file_test(full, Glib::FILE_TEST_IS_DIR)
                : (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (directory || isProfile(name)) {
                entries.push_back({name, full, directory});
            }
        } while (FindNextFileW(search.get(), &data));
        return GetLastError() == ERROR_NO_MORE_FILES;
    }
#elif defined(__linux__) || defined(__APPLE__)
    bool readNative(const Glib::ustring& path, std::vector<Entry>& entries) const
    {
        const auto closeDirectory = [](DIR* dir) { closedir(dir); };
        const std::unique_ptr<DIR, decltype(closeDirectory)> dir(opendir(path.c_str()), closeDirectory);
        if (!dir) {
            return false;
        }
        for (;;) {
            // Other calls in the loop can change errno, including a stat on
            // a broken link. Only a failure of readdir invalidates the list.
            errno = 0;
            const auto* item = readdir(dir.get());
            if (!item) {
                return errno == 0;
            }
            const Glib::ustring name(item->d_name);
            if (name == "." || name == "..") {
                continue;
            }
            const auto full = Glib::build_filename(path, name);
            // Some filesystems do not provide d_type. Follow symlinks just
            // as the GLib walk does, retaining the ancestor cycle check.
            const bool directory = item->d_type == DT_UNKNOWN || item->d_type == DT_LNK
                ? Glib::file_test(full, Glib::FILE_TEST_IS_DIR)
                : item->d_type == DT_DIR;
            if (directory || isProfile(name)) {
                entries.push_back({name, full, directory});
            }
        }
    }
#endif

    bool isProfile(const Glib::ustring& name) const
    {
        const auto dot = name.find_last_of('.');
        return dot != Glib::ustring::npos && name.size() - dot == extension.size()
            && name.substr(dot).casefold() == extension;
    }

    using Identity = std::pair<guint64, guint64>;
    using Revision = std::tuple<Identity, guint64, guint64>;

    // Follow links for identity, and retain sub-second changes. A failed
    // lookup leaves the ID zero, forcing a fresh directory read.
    static Revision revision(const Glib::ustring& path)
    {
#ifdef _WIN32
        const auto name = widePath(path);
        if (!name) {
            return {};
        }
        const HANDLE handle = CreateFileW(reinterpret_cast<const wchar_t*>(name.get()),
            FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return {};
        }
        BY_HANDLE_FILE_INFORMATION info;
        const auto ok = GetFileInformationByHandle(handle, &info);
        CloseHandle(handle);
        if (!ok) {
            return {};
        }
        return {{info.dwVolumeSerialNumber, (guint64(info.nFileIndexHigh) << 32) | info.nFileIndexLow},
            info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime};
#else
        GStatBuf st;
        if (g_stat(path.c_str(), &st) != 0) {
            return {};
        }
#ifdef __APPLE__
        const auto modified = st.st_mtimespec;
        const auto changed = st.st_ctimespec;
#else
        const auto modified = st.st_mtim;
        const auto changed = st.st_ctim;
#endif
        const auto ns = [](const timespec& t) { return guint64(t.tv_sec) * 1000000000ULL + t.tv_nsec; };
        return {{st.st_dev, st.st_ino}, ns(modified), ns(changed)};
#endif
    }

    struct Folder {
        Revision stamp;
        std::vector<Entry> entries;
    };
    Glib::ustring extension;
    std::vector<Identity> ancestors;
    std::unordered_map<std::string, Folder> folders;
};

} // namespace detail
} // namespace rtengine
