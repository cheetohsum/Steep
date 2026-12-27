#pragma once

#include "refreshmap.h"

namespace rtengine {

// EFFECTS is a promise that every pending Lab change starts at Film Lab.
// It contains LUMINANCECURVE, so a plain bitwise union loses the fact that
// a second edit also changed the input to the cached creative stages.
constexpr int mergePreviewRefresh(int pending, int next)
{
    const bool upstream = ((pending & LUMINANCECURVE) && !(pending & M_EFFECTS))
        || ((next & LUMINANCECURVE) && !(next & M_EFFECTS));
    return (pending | next) & (upstream ? ~M_EFFECTS : ~0);
}

}
