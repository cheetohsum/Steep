// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "rtengine/imagefloat.h"
#include "rtengine/improcfun.h"
#include "rtengine/procparams.h"

#include <cstring>
#include <stdexcept>

inline void checkFilmNegativeInversion()
{
    rtengine::procparams::ProcParams params;
    auto& film = params.filmNegative;
    film.enabled = true;
    film.refInput = {12350.f, 27433.f, 64222.f};
    film.refOutput = {4000.f, 5377.f, 7210.f};
    rtengine::ImProcFunctions serial(&params, false);
    rtengine::ImProcFunctions parallel(&params, true);

    for (const int width : {319, 1027}) {
        const int height = width / 2;
        rtengine::Imagefloat input(width, height), expected(width, height), actual(width, height);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                input.r(y, x) = (x * 71 + y * 133) % 65611 + 0.25f;
                input.g(y, x) = (x * 73 + y * 139) % 65571;
                input.b(y, x) = (x * 59 + y * 157) % 65203;
            }
        }

        serial.filmNegativeProcess(&input, &expected, film);
        const auto compare = [&]() {
            for (int y = 0; y < height; ++y) {
                if (std::memcmp(expected.r(y), actual.r(y), width * sizeof(float)) ||
                    std::memcmp(expected.g(y), actual.g(y), width * sizeof(float)) ||
                    std::memcmp(expected.b(y), actual.b(y), width * sizeof(float))) {
                    throw std::runtime_error("Film Negative changed between single and multi-worker inversion");
                }
            }
        };
        parallel.filmNegativeProcess(&input, &actual, film);
        compare();
        input.copyData(&actual);
        parallel.filmNegativeProcess(&actual, &actual, film);
        compare();
    }
}
