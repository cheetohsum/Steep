// SPDX-License-Identifier: GPL-3.0-or-later
// Standalone C++14. Uses generated names only, with no GTK or filesystem I/O.
#include "rtgui/browserbulk.h"

#include <chrono>
#include <iostream>
#include <stdexcept>

namespace {
using namespace steep::browser;
using Name = std::string;
using Names = std::set<Name>;

struct Entry {
    Name filename;
    bool selected;
};

void check(bool ok)
{
    if (!ok) throw std::runtime_error("bulk move regression");
}

void partialTransfers()
{
    Entry a{"A", true}, b{"B", true}, c{"C", true}, d{"D", false};
    const std::vector<Entry*> order{&a, &b, &c};
    Names moved;
    int calls = 0;
    const auto reconcile = [&](const Names& paths) { moved = paths; ++calls; };
    // Copy, same-directory skip, or a move returning false: nothing to remove.
    transferSelection<Name>(order, [](Entry*, Names&) {}, reconcile);
    check(calls == 0);
    for (bool afterSource : {false, true}) {
        calls = 0;
        int attempted = 0;
        bool caught = false;
        try {
            transferSelection<Name>(order, [&](Entry* e, Names& paths) {
                ++attempted;
                if (e == &b && !afterSource) throw std::runtime_error("source");
                paths.insert(e->filename);
                if (e == &b) throw std::runtime_error("sidecar");
            }, reconcile);
        } catch (const std::runtime_error&) {
            caught = true;
        }
        check(caught && attempted == 2 && calls == 1);
        check(moved == (afterSource ? Names{"A", "B"} : Names{"A"}));
    }

    std::vector<Entry*> grid{&a, &b, &c, &d};
    std::vector<Entry*> selected{&c, &a, &b};
    auto* clicked = &c;
    auto* anchor = &d; // an unselected range anchor
    std::vector<Entry*> detached;
    const auto remove = [&](Entry* e) { detached.push_back(e); };
    check(detachEntries(grid, selected, clicked, anchor, Names{"D", "A"}, remove));
    check(!anchor && clicked == &c && !a.selected && !d.selected);
    check(grid == std::vector<Entry*>({&b, &c}) && selected == std::vector<Entry*>({&c, &b}));
    check(detached == std::vector<Entry*>({&a, &d}));
    check(!detachEntries(grid, selected, clicked, anchor, Names{"D"}, remove));
    check(detachEntries(grid, selected, clicked, anchor, Names{"B", "C"}, remove));
    check(!clicked && selected.empty() && grid.empty() && detached.size() == 4);
}

struct Catalog {
    std::vector<Entry> storage;
    std::vector<Entry*> grid, selected;
    std::vector<Name> files;
    std::unordered_set<Name> queued;
    std::size_t keys = 0, batches = 0, removed = 0;

    // ASCII subset of the production case-fold and slash normalisation.
    static Name folded(Name path)
    {
        for (char& c : path) {
            if ('A' <= c && c <= 'Z') c += 'a' - 'A';
            else if (c == '\\') c = '/';
        }
        return path;
    }

    explicit Catalog(int n)
    {
        storage.reserve(n);
        for (int i = 0; i < n; ++i) {
            Name path = "E:\\Album\\DSC_" + std::to_string(i) + ".NEF";
            storage.push_back({path, i % 5 == 0});
            grid.push_back(&storage.back());
            if (storage.back().selected) selected.push_back(grid.back());
            files.push_back(i % 2 ? path : folded(path));
            queued.insert(folded(path));
        }
        std::reverse(selected.begin(), selected.end());
    }

    void oneByOne()
    {
        const auto order = selected;
        for (auto* e : order) {
            const auto it = std::find_if(grid.begin(), grid.end(),
                [&](Entry* item) { return item->filename == e->filename; });
            grid.erase(it);
            selected.erase(std::find(selected.begin(), selected.end(), e));
            e->selected = false;
            ++removed;
            ++batches;
            ++keys;
            const auto key = folded(e->filename);
            queued.erase(key);
            files.erase(std::remove_if(files.begin(), files.end(), [&](const Name& path) {
                ++keys;
                return folded(path) == key;
            }), files.end());
        }
    }

    void bulk()
    {
        const auto order = selected;
        Entry* clicked = selected.front();
        Entry* anchor = selected.back();
        transferSelection<Name>(order, [](Entry* e, Names& moved) {
            moved.insert(e->filename);
        }, [&](const Names& moved) {
            ++batches;
            removeCatalogPaths(moved, files, queued, [&](const Name& path) {
                ++keys;
                return folded(path);
            });
            check(detachEntries(grid, selected, clicked, anchor, moved, [&](Entry*) { ++removed; }));
        });
        check(!clicked && !anchor);
    }
};
} // namespace

int main()
{
    partialTransfers();
    using Clock = std::chrono::steady_clock;
    using Ms = std::chrono::duration<double, std::milli>;
    // Fresh inputs per run. Timings cover just the in-memory catalog work.
    for (int n : {1000, 5000, 10000}) {
        Catalog old(n), next(n);
        const auto start = Clock::now();
        old.oneByOne();
        const auto mid = Clock::now();
        next.bulk();
        const auto end = Clock::now();
        const std::size_t count = n / 5;
        check(old.files == next.files && old.queued == next.queued && old.grid.size() == next.grid.size());
        check(old.selected.empty() && next.selected.empty() && next.removed == count);
        check(old.batches == count && next.batches == 1);
        check(old.keys == count + count * n - count * (count - 1) / 2);
        check(next.keys == count + n);
        for (std::size_t i = 0; i < old.grid.size(); ++i) {
            check(old.grid[i]->filename == next.grid[i]->filename);
        }
        std::cout << n << " files, " << count << " moves: " << old.keys << " -> "
                  << next.keys << " key calls, " << old.batches << " -> " << next.batches
                  << " batches, " << Ms(mid - start).count() << " -> "
                  << Ms(end - mid).count() << " ms\n";
    }
}
