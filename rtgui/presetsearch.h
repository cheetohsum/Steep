// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <clocale>
#include <string>
#ifdef __APPLE__
#include <map>
#else
#include <unordered_map>
#endif
#include <vector>

#include <glibmm/ustring.h>

namespace steep {

// One index per preset grid. Only canonical cards participate, never the
// second copy of a starred card. Drop it before the store replaces entries.
template<class Entry>
class PresetSearch
{
public:
    void clear()
    {
        rows_.clear();
        byPath_.clear();
        ready_ = false;
    }

    template<class Cards, class Path>
    void filter(const Cards& cards, Path path, const Glib::ustring& language,
                const Glib::ustring& query, const std::vector<Glib::ustring>& recent,
                std::vector<const Entry*>& matches)
    {
        matches.clear();
        if (query.empty() && recent.empty()) {
            return;
        }

        // GLib's sort keys belong to the active collation locale. A language
        // change can also affect the labels without changing LC_COLLATE.
        const char* locale = std::setlocale(LC_COLLATE, nullptr);
        if (!locale) {
            locale = "";
        }
        if (!ready_ || language_ != language.raw() || locale_ != locale) {
            clear();
            language_ = language.raw();
            locale_ = locale;
            rows_.reserve(cards.size());
#ifndef __APPLE__
            byPath_.reserve(cards.size());
#endif
            for (const auto& card : cards) {
                const auto* entry = card.first;
                const auto key = path(entry);
                rows_.push_back({entry, key.casefold().raw(), sortKey(entry->label)});
                // A collation-equivalent key resolves to the first original
                // card, exactly as the old linear history lookup did.
                byPath_.emplace(sortKey(key), entry);
            }
            ready_ = true;
        }

        if (query.empty()) {
            for (const auto& key : recent) {
                const auto it = byPath_.find(sortKey(key));
                if (it != byPath_.end()) {
                    matches.push_back(it->second);
                }
            }
            return;
        }

        const auto folded = query.casefold();
        std::vector<const Row*> hits;
        for (const auto& row : rows_) {
            if (row.foldedPath.find(folded.raw()) != std::string::npos) {
                hits.push_back(&row);
            }
        }
        // Sort just the matching subset in the original card-map order.
        // Sorting the full index up front could reorder tied labels.
        std::sort(hits.begin(), hits.end(), [](const Row* a, const Row* b) {
            return a->titleKey < b->titleKey;
        });
        for (const auto* row : hits) {
            matches.push_back(row->entry);
        }
    }

private:
    // On macOS, bytewise comparison of generated collation keys can
    // disagree with Glib::ustring::compare. Use the original comparator
    // for both labels and history there, still indexing each path once.
#ifdef __APPLE__
    using SortKey = Glib::ustring;
    static const SortKey& sortKey(const Glib::ustring& text) { return text; }
    std::map<SortKey, const Entry*> byPath_;
#else
    using SortKey = std::string;
    static SortKey sortKey(const Glib::ustring& text) { return text.collate_key(); }
    std::unordered_map<SortKey, const Entry*> byPath_;
#endif

    struct Row {
        const Entry* entry;
        std::string foldedPath;
        SortKey titleKey;
    };
    std::vector<Row> rows_;
    std::string language_;
    std::string locale_;
    bool ready_ = false;
};

} // namespace steep
