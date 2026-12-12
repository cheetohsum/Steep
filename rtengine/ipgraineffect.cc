/* -*- C++ -*-
 *
 *  This file is part of RawTherapee.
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

#include "improcfun.h"
#include "imagefloat.h"
#include "labimage.h"
#include "procparams.h"
#include "graincharacter.h"

using namespace rtengine;
using namespace rtengine::procparams;

void ImProcFunctions::grainEffect(LabImage *lab, const GrainParams &params, int fw, int fh,
                                  int originX, int originY, double oscale,
                                  const FilmPresetsParams *film)
{
    if (!params.enabled || params.strength == 0) {
        return;
    }

    // Film Lab, when it is on, says what emulsion this grain belongs to.
    GrainCharacter character = film ? filmGrainCharacter(*film) : GrainCharacter();
    character.style = grainStyleFromName(params.style.c_str());

    // In place: a and b change only when chroma grain is asked for (the
    // copy this replaced wrote them back only then).
    filmGrainPlanes(lab->L, lab->a, lab->b, lab->W, lab->H, params.color > 0, params.iso, params.strength,
                    params.scale, params.color, originX, originY, oscale, fw, fh, character);
}
