#pragma once

#include "exportfile.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <vector>

namespace steep {
namespace maskstorage {

constexpr std::uint32_t version = 4;
constexpr unsigned defaultMiB = 4096;
constexpr std::uint64_t MiB = 1024 * 1024;

struct Registry {
    std::mutex mutex;
    std::map<std::string, unsigned> active;
    std::mutex scan;
    std::map<std::string, std::uint64_t> upperBound;
};

inline Registry& registry()
{
    static Registry* const state = new Registry;
    return *state;
}

class InUse {
    std::string path;
public:
    explicit InUse(const std::string& file) : path(file)
    {
        auto& r = registry();
        std::lock_guard<std::mutex> lock(r.mutex);
        ++r.active[path];
    }
    InUse(const InUse&) = delete;
    ~InUse()
    {
        auto& r = registry();
        std::lock_guard<std::mutex> lock(r.mutex);
        if (--r.active[path] == 0) {
            r.active.erase(path);
        }
    }
};

inline std::string limitPath(const std::string& dir)
{
    return dir + G_DIR_SEPARATOR_S "mask-limit-mib";
}

inline unsigned limitMiB(const std::string& dir)
{
    auto* file = dir.empty() ? nullptr : g_fopen(limitPath(dir).c_str(), "rb");
    if (!file) {
        return defaultMiB;
    }
    unsigned value = 0;
    const bool valid = std::fscanf(file, "%u", &value) == 1 && value <= 1048576;
    std::fclose(file);
    return valid ? value : defaultMiB;
}

inline bool setLimit(const std::string& dir, unsigned value)
{
    if (dir.empty() || value > 1048576 || g_mkdir_with_parents(dir.c_str(), 0755) != 0) {
        return false;
    }
    return !writeExport(limitPath(dir), ExportPolicy::Replace, [&](const std::string& path) {
        return g_file_set_contents(path.c_str(), std::to_string(value).c_str(), -1, nullptr);
    }).empty();
}

inline bool generatedName(const std::string& name)
{
    const auto n = name.size();
    return n > 37 && name.compare(n - 4, 4, ".aim") == 0 && name[n - 37] == '.'
        && name.find_first_not_of("0123456789abcdef", n - 36) == n - 4;
}

enum class Action { Inspect, Prune, Clear };

// Called on disk workers. Check both name and signature. Never traverse a
// subdirectory, follow a symlink or treat an interrupted write as a mask.
inline std::uint64_t maintain(const std::string& dir, Action action, const std::string& published = {})
{
    if (dir.empty()) {
        return 0;
    }
    auto& state = registry();
    std::lock_guard<std::mutex> scan(state.scan);
    const auto limit = limitMiB(dir) * MiB;
    auto known = state.upperBound.find(dir);
    if (!published.empty() && known != state.upperBound.end()) {
        GStatBuf info{};
        if (g_stat(published.c_str(), &info) == 0) {
            known->second += info.st_size;
            if (!limit || known->second <= limit) {
                return known->second;
            }
        }
    }
    GDir* folder = g_dir_open(dir.c_str(), 0, nullptr);
    if (!folder) {
        return 0;
    }
    struct Item {
        std::string path;
        std::uint64_t bytes;
        std::time_t used;
        bool obsolete;
    };
    std::vector<Item> items;
    std::uint64_t total = 0;
    while (const char* name = g_dir_read_name(folder)) {
        if (!generatedName(name)) {
            continue;
        }
        const auto path = dir + G_DIR_SEPARATOR_S + name;
        GStatBuf info{};
        if (g_file_test(path.c_str(), G_FILE_TEST_IS_SYMLINK) || g_stat(path.c_str(), &info)
                || !S_ISREG(info.st_mode)) {
            continue;
        }
        auto* file = g_fopen(path.c_str(), "rb");
        if (!file) {
            continue;
        }
        char magic[4];
        std::uint32_t v = 0;
        const bool valid = std::fread(magic, 1, 4, file) == 4 && !std::memcmp(magic, "SAIM", 4)
            && std::fread(&v, sizeof(v), 1, file) == 1 && v && v <= version;
        std::fclose(file);
        if (valid) {
            items.push_back({path, std::uint64_t(info.st_size), info.st_mtime, v < version});
            total += info.st_size;
        }
    }
    g_dir_close(folder);
    if (action != Action::Inspect) {
        std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
            return a.obsolete != b.obsolete ? a.obsolete : a.used < b.used;
        });
        for (const auto& item : items) {
            if (action == Action::Prune && !item.obsolete && (!limit || total <= limit)) {
                break;
            }
            std::lock_guard<std::mutex> lock(state.mutex);
            GStatBuf info{};
            if (!state.active.count(item.path) && !g_stat(item.path.c_str(), &info)
                    && info.st_mtime == item.used && std::uint64_t(info.st_size) == item.bytes
                    && g_remove(item.path.c_str()) == 0) {
                total -= item.bytes;
            }
        }
    }
    state.upperBound[dir] = total;
    return total;
}
}
}
