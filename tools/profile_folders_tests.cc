// SPDX-License-Identifier: GPL-3.0-or-later
// Standalone, headless. Build with C++14 and pkg-config glibmm-2.4.
#include "rtengine/profilefolders.h"

#include <glib/gstdio.h>
#include <glibmm/init.h>
#include <iostream>
#include <stdexcept>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace {
using Glib::ustring;
using Scan = rtengine::detail::ProfileFolders;
using Paths = std::vector<ustring>;

void check(bool ok, int line)
{
    if (!ok) {
        throw std::runtime_error("Profile folder regression at line " + std::to_string(line));
    }
}
#define CHECK(x) check((x), __LINE__)

struct Fixture {
    Paths files;
    Paths dirs;

    Fixture()
    {
        gchar* root = g_dir_make_tmp("steep-profile-XXXXXX", nullptr);
        CHECK(root);
        dirs.emplace_back(root);
        g_free(root);
    }

    ustring add(const ustring& parent, const ustring& name, bool folder = false)
    {
        const ustring path = Glib::build_filename(parent, name);
        if (folder) {
            CHECK(g_mkdir(path.c_str(), 0700) == 0);
            dirs.push_back(path);
        } else {
            CHECK(g_file_set_contents(path.c_str(), "[Version]\nVersion=350\n", -1, nullptr));
            files.push_back(path);
        }
        return path;
    }

    ~Fixture()
    {
        for (const auto& file : files) {
            g_remove(file.c_str());
        }
        for (auto p = dirs.rbegin(); p != dirs.rend(); ++p) {
            g_rmdir(p->c_str());
        }
    }
};

// The original walk, independent of ProfileFolders and its load slots.
void reference(const ustring& path, Paths& files)
{
    Glib::Dir dir(path);
    for (const auto& filename : dir) {
        const ustring name = filename;
        const ustring full = Glib::build_filename(path, name);
        if (Glib::file_test(full, Glib::FILE_TEST_IS_DIR)) {
            reference(full, files);
        } else {
            const auto dot = name.find_last_of('.');
            if (dot != ustring::npos && dot == name.length() - 4 && name.substr(dot).casefold() == ".pp3") {
                files.push_back(full);
            }
        }
    }
}

void replay(Scan& scan, const ustring& path, Paths& files, unsigned depth = 0)
{
    const auto* entries = scan.read(path, depth);
    CHECK(entries);
    for (const auto& entry : *entries) {
        if (entry.directory) {
            replay(scan, entry.path, files, depth + 1);
        } else {
            if (depth <= 16) {
                CHECK(entry.slot < scan.files.size() && scan.files[entry.slot] == entry.path);
            } else {
                CHECK(entry.slot == ustring::npos);
            }
            files.push_back(entry.path);
        }
    }
}
} // namespace

int main()
{
    Glib::init();
    Fixture f;
    const auto root = f.dirs.front();
    const auto user = f.add(root, "User", true);
    const auto group = f.add(user, "Look-\xc3\xa9.pp3", true);
    const auto bundled = f.add(root, "Global", true);
    f.add(group, "Grain-\xe7\x89\x87.pP3");
    f.add(group, "Empty", true);
    f.add(user, "My.look.PP3");
    f.add(user, "Ignore.pp3.bak");
    f.add(user, "No extension");
    f.add(bundled, "My.look.PP3");
    const auto gone = f.add(bundled, "Gone.pp3");

    // Compare the exact discovery order and spelling of non-ASCII entries,
    // including a surrogate pair on Windows, against the GLib walker.
    const auto unicode = f.add(root, "Profiles \xf0\x9f\x93\xb7", true);
    const auto sub = f.add(unicode, "A.pp3", true);
    f.add(sub, "Tone \xf0\x9f\x8e\x9e.Pp3");
    f.add(unicode, "Acce\xcc\x81nt.pp3");
    f.add(unicode, "\xe7\x89\x87.pp3");
    f.add(unicode, "Draft.pp3.tmp");
    Paths unicodeFiles, replayed;
    reference(unicode, unicodeFiles);
    Scan unicodeScan(".pp3");
    unicodeScan.collect(unicode);
    replay(unicodeScan, unicode, replayed);
    CHECK(unicodeFiles.size() == 3 && unicodeScan.files == unicodeFiles && replayed == unicodeFiles);

    Scan scan(".pp3");
    scan.collect(user);
    scan.collect(bundled);
    scan.collect(group); // Overlapping roots share discovery work.
    Paths expected, actual;
    reference(user, expected);
    reference(bundled, expected);
    CHECK(expected.size() == 4 && scan.files == expected);
    reference(group, expected);
    replay(scan, user, actual);
    replay(scan, bundled, actual);
    replay(scan, group, actual);
    CHECK(actual == expected);
    CHECK(!scan.read("", 0));
    CHECK(!scan.read(gone, 0)); // A regular file cannot be opened as a folder.
    CHECK(scan.read(user, 0) && !scan.read(user, 1) && scan.read(user, 0));

    // A rename between loading and replay must not reuse the old PP3 slot.
    g_usleep(10000);
    const ustring fresh = Glib::build_filename(bundled, "New.pp3");
    CHECK(g_rename(gone.c_str(), fresh.c_str()) == 0);
    f.files.push_back(fresh);
    const auto* changed = scan.read(bundled, 0);
    CHECK(changed && changed->size() == 2);
    for (const auto& item : *changed) {
        CHECK(item.path != gone && item.slot == ustring::npos);
    }

    const auto empty = f.add(bundled, "Removed", true);
    scan.collect(empty);
    CHECK(g_rmdir(empty.c_str()) == 0 && !scan.read(empty, 0));
    CHECK(g_mkdir(empty.c_str(), 0700) == 0 && scan.read(empty, 0));

    auto nested = group;
    for (int i = 0; i < 18; ++i) {
        nested = f.add(nested, "d", true);
    }
    const auto deep = f.add(nested, "Deep.pp3");
    Scan reload(".pp3");
    reload.collect(user);
    reload.collect(bundled);
    CHECK(reload.files.size() == 4);
    CHECK(std::find(reload.files.begin(), reload.files.end(), fresh) != reload.files.end());
    CHECK(std::find(reload.files.begin(), reload.files.end(), deep) == reload.files.end());
    expected.clear();
    actual.clear();
    reference(user, expected);
    reference(bundled, expected);
    replay(reload, user, actual);
    replay(reload, bundled, actual);
    CHECK(expected == actual && expected.size() == 5);

#ifndef _WIN32
    const ustring alias = Glib::build_filename(user, "Alias");
    const ustring loop = Glib::build_filename(group, "Loop");
    CHECK(symlink(group.c_str(), alias.c_str()) == 0);
    f.files.push_back(alias);
    CHECK(symlink(user.c_str(), loop.c_str()) == 0);
    f.files.push_back(loop);
    const auto broken = Glib::build_filename(user, "Broken");
    CHECK(symlink("missing-target", broken.c_str()) == 0);
    f.files.push_back(broken);
    const auto fileLink = Glib::build_filename(user, "Linked.pp3");
    CHECK(symlink(fresh.c_str(), fileLink.c_str()) == 0);
    f.files.push_back(fileLink);
    Scan links(".pp3");
    links.collect(user);
    CHECK(links.files.size() == 4);
    CHECK(std::find(links.files.begin(), links.files.end(), fileLink) != links.files.end());
    CHECK(links.read(user, 0) && links.read(alias, 1));
    CHECK(!links.read(Glib::build_filename(alias, "Loop"), 2));
#endif
    std::cout << "Profile discovery order, load slots, roots, invalidation, cycles and deep fallback passed\n";
}
