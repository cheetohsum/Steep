// SPDX-License-Identifier: GPL-3.0-or-later
// Standalone folder refresh checks. No user files or GTK required.
#include "rtgui/folderrefresh.h"

#include <iostream>
#include <random>
#include <set>
#include <stdexcept>

namespace {

using Names = std::vector<std::string>;
using steep::browser::PendingPhotoChecks;
using steep::browser::folderListingChanged;

void check(bool condition)
{
    if (!condition) {
        throw std::runtime_error("folder refresh mismatch");
    }
}

std::string key(std::string name)
{
    for (char& c : name) {
        if (c == '\\') c = '/';
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }
    return name;
}

bool same(const std::string& a, const std::string& b)
{
    return a == b;
}

void omissions()
{
    Names entries = {"photo", "nested/photo", "missing", ".hidden", "empty", "unreadable/photo",
                     "quota/skipped", "unlisted", "dangling", "linked", "unknown", "PHOTO", "nested\\photo"};
    PendingPhotoChecks checks(entries);
    checks.listed("photo", true, false);
    checks.listed("nested/photo", true, false);
    checks.listed("new", true, false);
    checks.listed("dangling", false, true);
    checks.listed("linked", true, true);
    checks.listed("unknown", false, false);
    const std::set<std::string> gone = {"missing", "dangling", "PHOTO"};
    std::set<std::string> probes;
    std::set<std::string> missing;
    checks.checkRemaining([&](const std::string& path) {
        probes.insert(path);
        return !gone.count(path);
    }, missing);
    check(missing == gone);
    check(!probes.count("photo") && !probes.count("nested/photo") && probes.size() == entries.size() - 2);

    // If enumeration fails before yielding anything, every path must be
    // explicitly checked. No thumbnail should be lost due to omission alone.
    PendingPhotoChecks interrupted(entries);
    missing.clear();
    probes.clear();
    interrupted.checkRemaining([&](const std::string& path) {
        probes.insert(path);
        return true;
    }, missing);
    check(missing.empty() && probes.size() == entries.size());
}

void listingParity()
{
    // Cross-check against the original whole-list diff, including alias
    // collisions and duplicates, insertions, pure removals and reordering.
    std::mt19937 random(17);
    const Names choices = {"image", "IMAGE", "D:/IMG", "d:\\img", "bare", "x", "y", "z"};
    for (int i = 0; i < 5000; ++i) {
        Names before(random() % 16), after(random() % 16);
        for (auto& path : before) path = choices[random() % choices.size()];
        for (auto& path : after) path = choices[random() % choices.size()];
        std::set<std::string> previous;
        Names expected, actual;
        for (const auto& path : before) previous.insert(key(path));
        for (const auto& path : after) {
            if (!previous.count(key(path))) expected.push_back(path);
        }
        const bool changed = folderListingChanged(before, after, actual, same, key);
        check(changed == (before != after) && expected == actual);
    }
}

void largeFolder()
{
    Names photos;
    for (int i = 0; i < 10000; ++i) {
        photos.push_back("Photos/session/IMG_" + std::to_string(i) + ".RAF");
    }

    std::size_t stats = 0;
    std::size_t keys = 0;
    const auto exists = [&](const std::string&) { ++stats; return false; };
    const auto countedKey = [&](const std::string& path) { ++keys; return key(path); };
    Names additions;
    std::set<std::string> missing;
    PendingPhotoChecks unchanged(photos);
    for (const auto& path : photos) unchanged.listed(path, true, false);
    unchanged.checkRemaining(exists, missing);
    check(!folderListingChanged(photos, photos, additions, same, countedKey));
    check(stats == 0 && keys == 0 && missing.empty() && additions.empty());

    Names revised = photos;
    revised.erase(revised.begin() + 216);
    PendingPhotoChecks removed(photos);
    for (const auto& path : revised) removed.listed(path, true, false);
    removed.checkRemaining(exists, missing);
    check(folderListingChanged(photos, revised, additions, same, countedKey));
    check(stats == 1 && keys == 0 && missing.size() == 1 && missing.count(photos[216]));
    check(additions.empty());

    revised.insert(revised.begin() + 216, "Photos/session/NEW.RAF");
    check(folderListingChanged(photos, revised, additions, same, countedKey));
    check(additions == Names{revised[216]} && keys == 10001);
}

} // namespace

int main()
{
    omissions();
    listingParity();
    largeFolder();
    std::cout << "10,000 unchanged files: 0 per-file probes or keys, one deletion: 1 probe. "
                 "Partial scans, links and 5,000 listing comparisons passed.\n";
}
