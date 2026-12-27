// SPDX-License-Identifier: GPL-3.0-or-later
#include "rtgui/albumscan.h"

#include <iostream>
#include <stdexcept>
#include <unordered_set>

namespace {
using Scan = steep::browser::AlbumScan<std::string>;

void check(bool condition)
{
    if (!condition) {
        throw std::runtime_error("album scan regression");
    }
}

std::string key(const std::string& name)
{
    std::string result = name;
    for (auto& ch : result) {
        if (ch >= 'A' && ch <= 'Z') {
            ch += 'a' - 'A';
        }
    }
    return result;
}

bool noTimeout() { return false; }

void orderedBatches()
{
    std::vector<std::string> names;
    for (int i = 0; i < 10000; ++i) {
        names.emplace_back("img" + std::to_string(i));
    }
    Scan scan(names);
    names.clear(); // caller can release the album list immediately
    std::atomic<bool> cancelled{false};
    std::size_t queued = 0;
    int batches = 0;
    while (!scan.done()) {
        check(scan.read(cancelled, [](const std::string&) { return true; }, key, noTimeout));
        ++batches;
        check(scan.paths.size() == scan.keys.size());
        check(scan.paths.size() <= 256);
        if (batches == 1) check(scan.paths.size() == 1);
        if (batches >= 2 && batches <= 4) check(scan.paths.size() == 32);
        for (std::size_t i = 0; i < scan.paths.size(); ++i) {
            check(scan.paths[i] == "img" + std::to_string(queued++));
            check(scan.keys[i] == key(scan.paths[i]));
        }
        // The UI consumes both output vectors before the next dispatch.
        auto paths = std::move(scan.paths);
        auto keys = std::move(scan.keys);
        check(!paths.empty() && !keys.empty());
    }
    check(queued == 10000 && batches == 43);
}

void mixedAndMissing()
{
    std::atomic<bool> cancelled{false};
    int probes = 0;
    const auto exists = [&](const std::string& path) {
        ++probes;
        return path != "gone";
    };
    Scan empty({});
    check(empty.read(cancelled, exists, key, noTimeout) && empty.done() && empty.paths.empty());
    Scan missing(std::vector<std::string>(500, "gone"));
    check(missing.read(cancelled, exists, key, noTimeout));
    check(!missing.done() && missing.paths.empty() && probes == 256);
    check(missing.read(cancelled, exists, key, noTimeout));
    check(missing.done() && missing.paths.empty() && probes == 500);

    Scan scan({"", "gone", "A.jpg", "a.JPG", "B.jpg", "gone", "C.jpg", "A.jpg"});
    std::unordered_set<std::string> queued;
    std::vector<std::string> unique;
    while (!scan.done()) {
        int checks = 0;
        check(scan.read(cancelled, exists, key, [&]() { return ++checks == 2; }));
        check(checks <= 2);
        for (std::size_t i = 0; i < scan.paths.size(); ++i) {
            check(scan.keys[i] == key(scan.paths[i]));
            if (queued.insert(scan.keys[i]).second) {
                unique.push_back(scan.paths[i]);
            }
        }
    }
    check(unique == std::vector<std::string>({"A.jpg", "B.jpg", "C.jpg"}));
}

void cancellation()
{
    std::atomic<bool> cancelled{true};
    int probes = 0;
    const auto exists = [&](const std::string&) {
        if (++probes == 3) cancelled = true;
        return true;
    };
    Scan scan({"A", "B", "C", "D"});
    check(!scan.read(cancelled, exists, key, noTimeout) && probes == 0);
    cancelled = false;
    check(scan.read(cancelled, exists, key, noTimeout) && probes == 1);
    // An in-flight cancellation must discard the whole unpublished batch.
    check(!scan.read(cancelled, exists, key, noTimeout) && probes == 3);
    check(!scan.read(cancelled, exists, key, noTimeout) && probes == 3);
}
} // namespace

int main()
{
    orderedBatches();
    mixedAndMissing();
    cancellation();
    std::cout << "10,000 album paths, first hit, ordering, missing files, timeouts and cancellation passed\n";
}
