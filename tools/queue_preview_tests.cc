// Headless regression tests for thumbnail scheduling and editor panel state.
#include "rtgui/exifselection.h"
#include "rtgui/presetviewport.h"
#include "rtgui/presetsearch.h"
#include "rtgui/queuepreview.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>

namespace {
void check(bool condition, const char* description)
{
    if (!condition) {
        std::cerr << description << '\n';
        std::exit(1);
    }
}

void checkPresetSearch()
{
    struct Entry {
        Glib::ustring group;
        Glib::ustring label;
    };
    std::vector<Entry> entries = {
        {u8"Porträt", u8"Straße"}, {"Color", u8"Café"}, {"Color", u8"Cafe\u0301"},
        {"Color", u8"東京"}, {"Color", u8"Μπλε"}, {"Other", "Warm"},
        {"Other", "Warm"}, {"Other", "WARM"}
    };
    // More than the sort algorithm's small-range threshold, with many ties.
    for (int i = 0; i < 80; ++i) {
        entries.push_back({i % 2 ? "Mono" : "Film", "Warm " + std::to_string(i % 5)});
    }
    using Cards = std::vector<std::pair<const Entry*, int>>;
    Cards cards;
    for (const auto& entry : entries) {
        cards.emplace_back(&entry, 0);
    }
    const auto key = [](const Entry* e) { return e->group + "/" + e->label; };
    std::vector<Glib::ustring> recent;
    std::vector<const Entry*> actual;
    steep::PresetSearch<Entry> index;
    Glib::ustring language = "English";
    std::size_t pathReads = 0;
    const auto verify = [&](const Glib::ustring& input) {
        std::vector<const Entry*> expected;
        const auto folded = input.casefold();
        if (folded.empty()) {
            for (const auto& saved : recent) {
                for (const auto& card : cards) {
                    if (saved == key(card.first)) {
                        expected.push_back(card.first);
                        break;
                    }
                }
            }
        } else {
            for (const auto& card : cards) {
                if (key(card.first).casefold().find(folded) != Glib::ustring::npos) {
                    expected.push_back(card.first);
                }
            }
            std::sort(expected.begin(), expected.end(), [](const Entry* a, const Entry* b) {
                return a->label < b->label;
            });
        }
        index.filter(cards, [&](const Entry* entry) { ++pathReads; return key(entry); },
                     language, input, recent, actual);
        if (actual != expected) {
            std::cerr << "Preset query '" << input.raw() << "' returned " << actual.size()
                      << " entries, expected " << expected.size() << '\n';
            const auto mismatch = std::mismatch(actual.begin(), actual.end(), expected.begin(), expected.end());
            if (mismatch.first != actual.end() && mismatch.second != expected.end()) {
                std::cerr << "First different path: " << key(*mismatch.first).raw()
                          << " instead of " << key(*mismatch.second).raw() << '\n';
            }
            check(false, "preset search order or history changed");
        }
    };
    verify("");
    check(!pathReads, "unused search built an index");
    recent = {"missing", key(&entries[6]), key(&entries[2]), key(&entries.back())};
    for (const auto* term : {"", "Warm", "m/", "FILM/Warm 3", "no-match", "STRASSE", u8"PORTRÄT",
                             u8"東京", u8"ΜΠΛΕ", u8"CAFE\u0301", u8"café", "/", ""}) {
        verify(term);
    }
    check(pathReads == cards.size(), "repeat searches read profile paths again");
    entries[0].label = "Renamed";
    language = "Deutsch";
    verify("renamed");
    check(actual.size() == 1 && pathReads == 2 * cards.size(), "language change did not reindex");
    index.clear();
    cards.erase(cards.begin(), cards.begin() + 8);
    verify("renamed");
    check(actual.empty(), "removed entry retained across profile reload");
    verify("");
    check(actual.size() == 1, "missing recent presets retained after reload");
}

void checkFavouriteChanges()
{
    std::vector<int> order;
    std::vector<int> liveCards;
    int added = 0, removed = 0;
    const auto refresh = [&](const std::vector<int>& keys) {
        added = removed = 0;
        steep::syncPresetFavourites(order, keys,
            [](int key) { return key > 0 && key <= 300 ? key : 0; },
            [&](int entry) {
                const auto pos = std::find(liveCards.begin(), liveCards.end(), entry);
                check(pos != liveCards.end(), "removed missing favourite");
                liveCards.erase(pos);
                ++removed;
            },
            [&](int entry) {
                check(std::find(liveCards.begin(), liveCards.end(), entry) == liveCards.end(),
                      "duplicate favourite card");
                liveCards.push_back(entry);
                ++added;
            });
        check(order == liveCards, "favourite model out of sync with cards");
    };
    refresh({-1, 400});
    check(order.empty() && !added && !removed, "missing presets showed a favourites group");
    refresh({3, -1, 1, 3, 9});
    check(order == std::vector<int>({3, 1, 9}) && added == 3 && !removed,
          "incorrect saved order or duplicate keys");
    refresh({3, 1, 9});
    check(!added && !removed, "unchanged stars rebuilt on map");
    refresh({3, 9});
    check(order == std::vector<int>({3, 9}) && !added && removed == 1,
          "removing a middle favourite replaced other cards");
    refresh({3, 9, 1});
    check(order == std::vector<int>({3, 9, 1}) && added == 1 && !removed,
          "restarring did not append");
    refresh({9, 1, 3});
    check(order == std::vector<int>({9, 1, 3}) && added == 1 && removed == 1,
          "another tab's star order did not reconcile");
    refresh({});
    check(order.empty() && removed == 3 && !added, "last favourite did not clear");
    std::vector<int> saved;
    unsigned int state = 412;
    for (int i = 0; i < 2000; ++i) {
        state = state * 1664525u + 1013904223u;
        const int key = 1 + int((state >> 8) % 300);
        auto it = std::find(saved.begin(), saved.end(), key);
        if (it == saved.end()) {
            saved.push_back(key);
        } else {
            saved.erase(it);
        }
        refresh(saved);
        check(order == saved && added + removed == 1, "a toggle changed unrelated cards");
    }
}
}

int main()
{
    checkPresetSearch();
    checkFavouriteChanges();
    steep::PresetViewport<int> hidden(0);
    hidden.add(7, 0, 50);
    check(hidden.ordered().empty(), "hidden presets scheduled work");
    steep::PresetViewport<int> presets(200);
    presets.add(7, -55, 55); // the same preset is visible in its original group
    presets.add(1, -45, 55);
    presets.add(2, 199, 55);
    presets.add(7, 50, 55);
    presets.add(3, 200, 55);
    presets.add(4, -56, 55);
    presets.add(5, -111, 55);
    presets.add(6, 255, 55);
    presets.add(8, 0, 0);
    check(presets.ordered() == std::vector<int>({1, 2, 7, 3, 4}),
          "preset visibility, distance or duplicate favorite");
    steep::PresetViewport<int> wide(80);
    for (int i = 1; i <= 25; ++i) {
        wide.add(i, 80, 80);
    }
    wide.add(0, 0, 80);
    check(wide.ordered() == std::vector<int>({0, 1, 2, 3, 4, 5, 6}),
          "visible presets first, then six neighbors at most");

    steep::QueueProgressDamage damage;
    check(damage.request(1), "first progress did not schedule paint");
    for (int i = 0; i < 1000; ++i) {
        check(!damage.request(1), "duplicate progress paint");
    }
    check(!damage.request(2) && damage.take() == 2 && damage.take() == 0,
          "next job lost or stale damage retained");
    check(damage.request(3) && damage.take() == 3, "progress did not rearm");

    steep::ExifSelection exif;
    std::vector<std::string> keys{"previous-photo"};
    exif.set({"*"});
    exif.write(keys);
    check(keys == std::vector<std::string>({"*"}), "EXIF all tags");
    exif.set({});
    exif.write(keys);
    check(keys.empty(), "empty EXIF selection became all tags");
    exif.set({"Photo", "Image", "GPSInfo", "Image"});
    for (int i = 0; i < 30; ++i) {
        exif.write(keys);
        check(keys == std::vector<std::string>({"GPSInfo", "Image", "Photo"}),
              "EXIF canonical order changed");
    }
    exif.set({"Image"});
    exif.write(keys);
    check(keys == std::vector<std::string>({"Image"}), "stale EXIF keys after reset");

    using Jobs = steep::QueuePreviewJobs<int>;
    const steep::QueuePreviewTarget small{75, 1, 1};
    const steep::QueuePreviewTarget large{140, 1, 1};
    const steep::QueuePreviewTarget retina{75, 2, 1};
    const steep::QueuePreviewResult pixels{1, {12, 34, 56}};

    std::vector<std::size_t> neighbors;
    auto collect = [&](std::size_t i) { neighbors.push_back(i); };
    steep::queuePreviewNeighbors(0, 0, 0, 0, collect);
    check(neighbors.empty(), "empty viewport scheduled work");
    steep::queuePreviewNeighbors(10, 0, 3, 4, collect);
    check(neighbors == std::vector<std::size_t>({4, 5}), "left edge prefetch");
    neighbors.clear();
    steep::queuePreviewNeighbors(10, 7, 9, 3, collect);
    check(neighbors == std::vector<std::size_t>({6, 5}), "right edge prefetch");
    neighbors.clear();
    steep::queuePreviewNeighbors(10000, 5000, 5039, 40, collect);
    check(neighbors.size() == 32 && neighbors[0] == 5040 && neighbors[1] == 4999,
          "bounded, nearest-first prefetch");

    Jobs jobs;
    auto viewport = [&](std::size_t start) {
        jobs.beginViewport();
        for (auto i = start; i < start + 20; ++i) {
            jobs.request(i, small, 0, true);
        }
        steep::queuePreviewNeighbors(10000, start, start + 19, 20,
            [&](std::size_t i) { jobs.request(i, small, 0, false); });
        jobs.endViewport();
    };
    viewport(0);
    const auto active = jobs.take();
    check(active.id == 0, "first visible row");
    viewport(8000);
    check(!jobs.finish(active, pixels), "stale viewport delivery");
    viewport(8010);
    viewport(8010);
    for (int i = 0; i < 20; ++i) {
        auto next = jobs.take();
        check(next.id == Jobs::Id(8010 + i), "visible rows outrank existing prefetch");
    }
    auto neighbor = jobs.take();
    check(neighbor.id == 8030 && !jobs.finish(neighbor, pixels), "prefetch triggered a paint");
    check(jobs.request(8030, small, 0, true).pixels == pixels.pixels,
          "a prefetched result must be ready on first visible paint");
    jobs.beginViewport();
    jobs.endViewport();
    check(!jobs.pending(), "canceled viewport kept pending work");

    jobs.beginViewport();
    jobs.request(1, small, 0, true);
    jobs.request(1, large, 1, true);
    jobs.request(2, small, 0, true);
    jobs.cancel(2);
    jobs.endViewport();
    auto first = jobs.take();
    check(first.target == large && first.inputs == 1 && !jobs.pending(), "pending replacement/cancel");
    jobs.request(1, large, 1, true);
    check(!jobs.pending(), "duplicate of active job");
    jobs.request(1, small, 1, true);
    jobs.request(1, large, 1, true);
    check(!jobs.finish(first, pixels), "resize A-B-A accepted obsolete generation");
    auto replacement = jobs.take();
    check(jobs.finish(replacement, pixels), "matching visible delivery did not request paint");
    check(jobs.request(1, small, 1, true).pixels.empty(), "wrong logical height published");
    auto at1x = jobs.take();
    jobs.request(1, retina, 1, true);
    check(!jobs.finish(at1x, pixels), "wrong DPI accepted");
    auto at2x = jobs.take();
    jobs.cancel(1);
    check(!jobs.finish(at2x, pixels) && !jobs.pending(), "canceled active job published");

    jobs.request(3, small, 1, true);
    check(!jobs.finish(jobs.take(), {}), "failed image scheduled redraw");
    jobs.request(3, small, 1, true);
    check(!jobs.pending(), "failed image retried on every paint");
    jobs.request(3, {75, 1, 0}, 1, true);
    check(jobs.pending(), "interpolation change did not invalidate");
    auto finalJob = jobs.take();
    check(jobs.finish(finalJob, pixels), "fresh generation failed");
    const auto finalResult = jobs.request(3, finalJob.target, 1, true);
    check(finalResult.width == 1 && finalResult.pixels == pixels.pixels && !jobs.pending(),
          "delivered pixels changed or requeued");
    return 0;
}
