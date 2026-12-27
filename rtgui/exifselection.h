// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <string>
#include <unordered_set>
#include <vector>

namespace steep {

// Keep the ordered representation used in profiles alongside the selection
// used to build EXIF rows. Unrelated tool writes never traverse the GTK tree.
class ExifSelection
{
public:
    void set(const std::unordered_set<std::string>& keys)
    {
        keys_.assign(keys.begin(), keys.end());
        std::sort(keys_.begin(), keys_.end());
    }

    void write(std::vector<std::string>& dest) const
    {
        if (dest != keys_) {
            dest = keys_;
        }
    }

private:
    std::vector<std::string> keys_;
};

} // namespace steep
