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
#include "grainpreview.h"

using namespace rtengine;
using namespace rtengine::procparams;

void ImProcFunctions::grainEffect(LabImage *lab, const GrainParams &params, int fw, int fh,
                                  int originX, int originY, double oscale,
                                  const FilmPresetsParams *film)
{
    applyGrainEffect(*lab, params, fw, fh, originX, originY, oscale, film, multiThread, true, {});
}
