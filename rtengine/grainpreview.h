#pragma once

#include <functional>

namespace rtengine {
class LabImage;
namespace procparams {
struct GrainParams;
struct FilmPresetsParams;
}

// False means the crop was superseded. Its partially processed Lab buffer
// must be rebuilt before publication. Other callers always run to completion.
bool applyGrainEffect(LabImage& lab, const procparams::GrainParams& params,
                      int fullW, int fullH, int originX, int originY, double scale,
                      const procparams::FilmPresetsParams* film, bool multiThread,
                      bool keepTerms, const std::function<bool()>& superseded);
}
