// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_set>

#include <glib/gstdio.h>
#include <glibmm/miscutils.h>
#include <glibmm/ustring.h>

namespace imagescan {

// The directory walk already sees PP3 names. Fold the basename only to
// avoid missing case aliases on Windows or macOS. A hit is a candidate:
// the actual read still uses the photo's exact path and ".pp3" suffix.
struct FolderSidecars {
    std::unordered_set<std::string> photos;
    std::uint64_t stamp = 0;

    void add(const Glib::ustring& name)
    {
        const auto dot = name.raw().rfind('.');
        photos.insert(Glib::ustring(name.raw().substr(0, dot)).casefold().normalize().raw());
    }

    bool mayHave(const Glib::ustring& path) const
    {
        return !stamp || (!photos.empty()
            && photos.count(Glib::ustring(Glib::path_get_basename(path.raw())).casefold().normalize().raw()));
    }
};

namespace detail {

// Minimal line scanner over a keyfile's [General] section: reads integer and
// boolean values without constructing a Glib::KeyFile. Returns false if the
// section is absent. Stops at the next section header.
struct GeneralValues {
    long rank = -1;
    long rating = -1;
    long colorLabel = -1;
    long pickLabel = LONG_MIN;
    int supported = -1; // -1 unknown, 0 false, 1 true
};

inline bool scanGeneralSection(const char* data, size_t length, GeneralValues& values, bool& ended)
{
    const char* pos = data;
    const char* const end = data + length;
    bool inGeneral = false;
    bool sawGeneral = false;

    const auto lineValue = [](const char* line, const char* lineEnd, const char* key, size_t keyLen) -> const char* {
        if (static_cast<size_t>(lineEnd - line) <= keyLen || strncmp(line, key, keyLen) != 0 || line[keyLen] != '=') {
            return nullptr;
        }

        return line + keyLen + 1;
    };

    while (pos < end) {
        const char* lineEnd = pos;

        while (lineEnd < end && *lineEnd != '\n' && *lineEnd != '\r') {
            ++lineEnd;
        }

        if (pos < lineEnd) {
            if (*pos == '[') {
                if (inGeneral) {
                    ended = true;
                    break; // [General] ended
                }

                inGeneral = strncmp(pos, "[General]", 9) == 0;
                sawGeneral = sawGeneral || inGeneral;
            } else if (inGeneral) {
                if (const char* v = lineValue(pos, lineEnd, "Rank", 4)) {
                    values.rank = strtol(v, nullptr, 10);
                } else if (const char* v2 = lineValue(pos, lineEnd, "Rating", 6)) {
                    values.rating = strtol(v2, nullptr, 10);
                } else if (const char* v3 = lineValue(pos, lineEnd, "ColorLabel", 10)) {
                    values.colorLabel = strtol(v3, nullptr, 10);
                } else if (const char* v4 = lineValue(pos, lineEnd, "PickLabel", 9)) {
                    values.pickLabel = strtol(v4, nullptr, 10);
                } else if (const char* v5 = lineValue(pos, lineEnd, "Supported", 9)) {
                    values.supported = strncmp(v5, "true", 4) == 0 ? 1 : 0;
                }
            }
        }

        while (lineEnd < end && (*lineEnd == '\n' || *lineEnd == '\r')) {
            ++lineEnd;
        }

        pos = lineEnd;
    }

    return sawGeneral;
}

// Steep writes [General] near the beginning. Do not read megabytes of
// masks to discover a rating. Fall back to the original complete scan
// for unusual section ordering, a split key/header or a long section.
inline bool readGeneral(const Glib::ustring& path, GeneralValues& values)
{
    std::unique_ptr<std::FILE, decltype(&std::fclose)> stream(g_fopen(path.c_str(), "rb"), &std::fclose);
    if (!stream) {
        return false;
    }
    char prefix[4096 + 1];
    const auto length = std::fread(prefix, 1, sizeof(prefix) - 1, stream.get());
    prefix[length] = '\0';
    bool ended = false;
    GeneralValues first;
    const bool found = scanGeneralSection(prefix, length, first, ended);
    if (!std::ferror(stream.get()) && (ended || std::feof(stream.get()))) {
        values = first;
        return found;
    }

    stream.reset();
    gchar* raw = nullptr;
    gsize fullLength = 0;
    if (!g_file_get_contents(path.c_str(), &raw, &fullLength, nullptr)) {
        return false;
    }
    const bool ok = scanGeneralSection(raw, fullLength, values, ended);
    g_free(raw);
    return ok;
}

} // namespace detail
} // namespace imagescan
