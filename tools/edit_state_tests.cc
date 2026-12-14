// SPDX-License-Identifier: GPL-3.0-or-later
#include "rtgui/editstate.h"

#include <iostream>
#include <vector>

namespace {
struct Lens {
    int profile = 0;
    bool useVign = true, useCA = true;
    bool operator!=(const Lens& rhs) const {
        return profile != rhs.profile || useVign != rhs.useVign || useCA != rhs.useCA;
    }
};
struct Params {
    int crop = 1, coarse = 2, commonTrans = 3, rotate = 4, distortion = 5, perspective = 6;
    Lens lensProf;
    double exposure = 0;
    std::vector<int> strokes;
};
}

int main()
{
    Params live, queued;
    live.strokes = {1, 2, 3};
    queued.strokes = {7, 8};
    queued.exposure = 2;
    steep::BeforeGeometry<Params> geometry;
    if (!geometry.update(live)) return 1;
    geometry.apply(queued);
    for (int tick = 0; tick < 1000; ++tick) {
        live.exposure += .001;
        live.lensProf.useVign = tick % 2;
        live.lensProf.useCA = tick % 3;
        if (geometry.update(live)) return 2;
    }

    // Drag and undo before a worker has rendered the first change.
    for (int Params::* field : {&Params::crop, &Params::coarse, &Params::commonTrans,
                                &Params::rotate, &Params::distortion, &Params::perspective}) {
        for (int delta : {1, -1}) {
            live.*field += delta;
            if (!geometry.update(live)) return 3;
            geometry.apply(queued);
            if (queued.*field != live.*field || geometry.update(live)) return 4;
        }
    }
    ++live.lensProf.profile;
    if (!geometry.update(live)) return 5;
    geometry.apply(queued);
    if (queued.lensProf.profile != 1 || queued.lensProf.useVign || queued.lensProf.useCA) return 6;
    if (queued.exposure != 2 || queued.strokes != std::vector<int>{7, 8}) return 7;

    using Mask = std::vector<int>;
    const Mask fallback{5};
    Mask edited{8};
    steep::HistorySnapshot<Params, Mask> row(live, nullptr);
    if (&row.maskOr(fallback) != &fallback) return 8;
    live.exposure = 1.0001;
    row.update(live, &edited);
    edited.front() = 9;
    live.strokes.clear();
    if (row.params.strokes.size() != 3 || row.maskOr(fallback).front() != 8) return 9;
    live.exposure = 1.0002;
    row.update(live, &edited);
    if (row.params.exposure != live.exposure || row.maskOr(fallback) != edited) return 10;
    row.update(live, nullptr);
    if (&row.maskOr(fallback) != &fallback) return 11;
    std::cout << "1,000 non-geometry ticks, framing, undo, queued look and batch history passed\n";
}
