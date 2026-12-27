/*
 *  This file is part of RawTherapee.
 *
 *  Copyright (c) 2004-2010 Gabor Horvath <hgabor@rawtherapee.com>
 *
 *  RawTherapee is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  RawTherapee is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with RawTherapee.  If not, see <https://www.gnu.org/licenses/>.
 */
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <vector>

class ThumbBrowserEntryBase;
class BatchQueueEntry;

// Owned by a single export queue. Only updateViewport touches entries, on
// the GTK thread with the browser's entry list locked for reading.
class BatchQueueEntryUpdater final
{
public:
    explicit BatchQueueEntryUpdater(std::function<void()> ready);
    ~BatchQueueEntryUpdater();

    void cancel(const BatchQueueEntry& entry);
    void updateViewport(const std::vector<ThumbBrowserEntryBase*>& visible,
                        const std::vector<ThumbBrowserEntryBase*>& drawable,
                        std::size_t first, std::size_t last, int deviceScale);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
