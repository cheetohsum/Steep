#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <glib.h>
#include <glib/gstdio.h>

namespace steep {

// Tiny RGB previews. Read all covers in one local read. Shard hover strips
// so advancing by one photo never rewrites the entire collection. IO workers
// own all disk access. The stores are shared across the two album browsers.
class AlbumPreviewCache {
public:
    struct Image {
        std::string rgb;
        std::uint64_t stamp = 0;
        int width = 0;
    };
    using Entry = std::shared_ptr<const Image>;

    explicit AlbumPreviewCache(const std::string& root) : dir(root.empty() ? "" : root + "/album-previews") {}

    static AlbumPreviewCache& shared(const std::string& root)
    {
        // The IO lanes can outlive individual browsers and static UI state.
        static auto* cache = new AlbumPreviewCache(root);
        return *cache;
    }

    void clear()
    {
        std::lock_guard<std::mutex> guard(mutex);
        buckets.clear();
        if (dir.empty()) return;
        g_remove((dir + "/covers-v1").c_str());
        for (int i = 0; i < 32; ++i) g_remove((dir + "/hover-v1-" + std::to_string(i)).c_str());
    }

    static std::string key(const std::string& path)
    {
        gchar* hex = g_compute_checksum_for_string(G_CHECKSUM_SHA256, path.data(), path.size());
        std::string result(hex);
        g_free(hex);
        return result;
    }

    Entry get(const std::string& id, int height)
    {
        std::lock_guard<std::mutex> guard(mutex);
        Bucket& b = bucket(id, height);
        const auto it = b.entries.find(id);
        if (it == b.entries.end()) return {};
        b.order.splice(b.order.end(), b.order, it->second.second);
        return it->second.first;
    }

    void put(const std::string& id, int height, Entry image)
    {
        if (!image || !valid(id, height, *image)) return;
        std::lock_guard<std::mutex> guard(mutex);
        Bucket& b = bucket(id, height);
        if (b.entries.count(id)) b.erase(id);
        b.append(id, image);
        while (b.bytes > b.limit) b.erase(b.order.front());
        b.dirty = true;
    }

    void flush()
    {
        std::lock_guard<std::mutex> guard(mutex);
        for (auto& item : buckets) {
            auto& b = item.second;
            if (!b.dirty || dir.empty()) continue;
            if (g_mkdir_with_parents(dir.c_str(), 0700)) return;
            std::string data;
            data.reserve(b.bytes);
            for (const auto& id : b.order) {
                const auto& im = *b.entries.at(id).first;
                data += id;
                const guint64 stamp = GUINT64_TO_LE(im.stamp);
                data.append(reinterpret_cast<const char*>(&stamp), sizeof(stamp));
                data.push_back(static_cast<char>(im.width));
                data += im.rgb;
            }
            if (g_file_set_contents(item.first.c_str(), data.data(), data.size(), nullptr)) b.dirty = false;
        }
    }

private:
    static constexpr size_t header = 64 + 8 + 1;
    static bool valid(const std::string& id, int height, const Image& im)
    {
        return id.size() == 64 && (height == 32 || height == 48) && im.width > 0 && im.width <= 192
            && im.rgb.size() == size_t(3 * height * im.width);
    }

    struct Bucket {
        std::list<std::string> order;
        std::map<std::string, std::pair<Entry, std::list<std::string>::iterator>> entries;
        size_t bytes = 0, limit = 0;
        bool dirty = false;
        void erase(const std::string& id)
        {
            auto it = entries.find(id);
            bytes -= header + it->second.first->rgb.size();
            order.erase(it->second.second);
            entries.erase(it);
        }
        void append(const std::string& id, Entry image)
        {
            bytes += header + image->rgb.size();
            entries.emplace(id, std::make_pair(image, order.insert(order.end(), id)));
        }
    };
    std::mutex mutex;
    std::string dir;
    std::map<std::string, Bucket> buckets;

    Bucket& bucket(const std::string& id, int height)
    {
        const auto file = dir + (height == 32 ? "/covers-v1" : "/hover-v1-" + std::to_string(g_str_hash(id.c_str()) % 32));
        auto& b = buckets[file];
        if (b.limit) return b;
        b.limit = height == 32 ? 4 * 1024 * 1024 : 128 * 1024;
        GStatBuf info{};
        if (dir.empty() || g_stat(file.c_str(), &info) != 0 || info.st_size <= 0 ||
            static_cast<guint64>(info.st_size) > b.limit) return b;
        gchar* raw = nullptr;
        gsize size = 0;
        if (!g_file_get_contents(file.c_str(), &raw, &size, nullptr)) return b;
        std::unique_ptr<gchar, decltype(&g_free)> owned(raw, g_free);
        if (size > b.limit) return b;
        size_t pos = 0;
        while (size - pos >= header) {
            std::string hash(raw + pos, 64);
            pos += 64;
            guint64 stamp;
            std::memcpy(&stamp, raw + pos, sizeof(stamp));
            pos += sizeof(stamp);
            const int width = static_cast<unsigned char>(raw[pos++]);
            const size_t count = size_t(width) * height * 3;
            if (!width || width > 192 || size - pos < count || b.entries.count(hash)) break;
            b.append(hash, std::make_shared<Image>(Image{std::string(raw + pos, count), GUINT64_FROM_LE(stamp), width}));
            pos += count;
        }
        return b;
    }
};

} // namespace steep
