/*
 *  This file is part of RawTherapee.
 *
 *  RawTherapee is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 */
#pragma once

namespace rtengine
{

namespace procparams { class ProcParams; }

/// The least the preview has to redo to go from one set of parameters to
/// another. Anything not known to be cheap asks for the whole pipeline, so a
/// parameter added later is slow at worst, never stale. 0 when equal.
int refreshBetween(const procparams::ProcParams& from, const procparams::ProcParams& to);

}
