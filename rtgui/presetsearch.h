// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <clocale>
#include <string>
#include <unordered_map>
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
            byPath_.reserve(cards.size());
            for (const auto& card : cards) {
                const auto* entry = card.first;
                const auto key = path(entry);
                rows_.push_back({entry, key.casefold().raw(), entry->label.collate_key()});
                // A collation-equivalent key resolves to the first original
                // card, exactly as the old linear history lookup did.
                byPath_.emplace(key.collate_key(), entry);
            }
            ready_ = true;
        }

        if (query.empty()) {
            for (const auto& key : recent) {
                const auto it = byPath_.find(key.collate_key());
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
    struct Row {
        const Entry* entry;
        std::string foldedPath;
        std::string titleKey;
    };
    std::vector<Row> rows_;
    std::unordered_map<std::string, const Entry*> byPath_;
    std::string language_;
    std::string locale_;
    bool ready_ = false;
};

} // namespace steep
