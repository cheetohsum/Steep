// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <set>
#include <vector>

namespace steep {

// A favorite can also be visible in its original group. Resolve duplicates
// after ranking so an offscreen favorite cannot demote a visible original.
template<class Key>
class PresetViewport
{
public:
    explicit PresetViewport(int height) : height_(height) {}

    void add(Key key, int top, int height)
    {
        if (height_ <= 0 || height <= 0) {
            return;
        }
        const int bottom = top + height;
        const int distance = std::max(0, std::max(1 - bottom, 1 + top - height_));
        // Only prefetch up to one row beyond the viewport.
        if (distance <= height) {
            cards_.push_back({key, distance});
        }
    }

    std::vector<Key> ordered()
    {
        std::stable_sort(cards_.begin(), cards_.end(), [](const Card& a, const Card& b) {
            return a.distance < b.distance;
        });
        std::set<Key> seen;
        std::vector<Key> result;
        int neighbors = 0;
        for (const auto& card : cards_) {
            if (seen.insert(card.key).second) {
                if (card.distance && ++neighbors > 6) {
                    break;
                }
                result.push_back(card.key);
            }
        }
        return result;
    }

private:
    struct Card {
        Key key;
        int distance;
    };
    int height_;
    std::vector<Card> cards_;
};

// Saved keys are in star order and can include missing profiles. Keep the
// longest prefix of the requested list already present in that order, then
// append new entries. A regular toggle only touches the one changed card.
template<class Entry, class Key, class Lookup, class Remove, class Append>
void syncPresetFavourites(std::vector<Entry>& displayed, const std::vector<Key>& keys,
                          Lookup lookup, Remove remove, Append append)
{
    std::vector<Entry> desired;
    std::set<Entry> seen;
    for (const auto& key : keys) {
        const auto entry = lookup(key);
        if (entry && seen.insert(entry).second) {
            desired.push_back(entry);
        }
    }
    std::size_t retained = 0;
    for (auto entry : displayed) {
        if (retained < desired.size() && entry == desired[retained]) {
            ++retained;
        } else {
            remove(entry);
        }
    }
    for (; retained < desired.size(); ++retained) {
        append(desired[retained]);
    }
    displayed.swap(desired);
}

} // namespace steep
