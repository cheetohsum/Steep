// Standalone, no GTK initialization. Link glib-2.0.
#include "../rtgui/albumpreviewcache.h"
#include <chrono>
#include <iostream>
#include <stdexcept>

using Cache = steep::AlbumPreviewCache;

static void check(bool value)
{
    if (!value) throw std::runtime_error("album cache check failed");
}

static Cache::Entry make(int i, int h)
{
    auto image = std::make_shared<Cache::Image>();
    image->stamp = i + 1;
    image->width = h * 3 / 2;
    image->rgb.assign(image->width * h * 3, char(i));
    return image;
}

int main()
{
    auto* tmp = g_dir_make_tmp("steep-album-tests-XXXXXX", nullptr);
    check(tmp);
    const std::string dir(tmp);
    g_free(tmp);
    const auto id = [](int i) { return Cache::key("album/photo-" + std::to_string(i)); };
    {
        Cache store(dir);
        for (int i = 0; i < 200; ++i) store.put(id(i), 32, make(i, 32));
        for (int i = 0; i < 5; ++i) store.put(id(i), 48, make(i, 48));
        store.flush();
    }
    {
        Cache reopened(dir);
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 200; ++i) {
            const auto entry = reopened.get(id(i), 32);
            check(entry && entry->stamp == guint64(i + 1) && entry->rgb == make(i, 32)->rgb);
        }
        std::cout << "Restored 200 covers in "
                  << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-start).count() << " ms\n";
        check(reopened.get(id(2), 48)->width == 72);
        check(!reopened.get(id(30), 48));
        reopened.put(id(2), 32, make(240, 32));
        reopened.flush();
    }
    {
        Cache updated(dir);
        check(updated.get(id(2), 32)->stamp == 241);
        check(updated.get(id(2), 48)->stamp == 3);
        check(!updated.get(id(225), 32));
        for (int i = 200; i < 1400; ++i) updated.put(id(i), 32, make(i, 32));
        updated.flush();
    }
    const std::string covers = dir + "/album-previews/covers-v1";
    {
        Cache bounded(dir);
        check(!bounded.get(id(0), 32));
        check(bool(bounded.get(id(1399), 32)));
        GStatBuf info;
        check(g_stat(covers.c_str(), &info) == 0 && info.st_size <= 4*1024*1024);
    }
    check(g_file_set_contents(covers.c_str(), "truncated", -1, nullptr));
    {
        Cache broken(dir);
        check(!broken.get(id(1399), 32));
        broken.put(id(0), 32, make(0,32));
        broken.flush();
    }
    Cache recovered(dir);
    check(bool(recovered.get(id(0),32)));
    recovered.clear();
    check(!recovered.get(id(0),32) && !Cache(dir).get(id(0),32));
    check(!Cache(dir).get(id(2), 48));
    g_rmdir((dir + "/album-previews").c_str());
    g_rmdir(dir.c_str());
    std::cout << "Reopen, hover isolation, update, eviction, clearing and truncated-file checks passed\n";
}
