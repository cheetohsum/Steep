/*
 *  This file is part of RawTherapee.
 *
 *  RawTherapee is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 */
#include "profilerefresh.h"

#include "procparams.h"
#include "refreshmap.h"

namespace rtengine
{

namespace
{

// Highlight recovery and the automatic levels read the source.
bool toneOnly(const procparams::ToneCurveParams& from, const procparams::ToneCurveParams& to)
{
    return !to.autoexp && (!to.histmatching || to.fromHistMatching)
        && from.hrenabled == to.hrenabled && from.method == to.method
        && from.hlbl == to.hlbl && from.hlth == to.hlth && from.clampOOG == to.clampOOG;
}

}

int refreshBetween(const procparams::ProcParams& from, const procparams::ProcParams& to)
{
    if (from == to) {
        return 0;
    }

    procparams::ProcParams probe(from);

    if (toneOnly(from.toneCurve, to.toneCurve)) {
        probe.toneCurve = to.toneCurve;
    }

    // Tools whose own events refresh from the tone stage on, or later.
    probe.rgbCurves = to.rgbCurves;
    probe.labCurve = to.labCurve;
    probe.vibrance = to.vibrance;
    probe.hsvequalizer = to.hsvequalizer;
    probe.chmixer = to.chmixer;
    probe.blackwhite = to.blackwhite;
    probe.colorToning = to.colorToning;
    probe.colorGrading = to.colorGrading;
    probe.sh = to.sh;
    probe.texture = to.texture;
    probe.clarity = to.clarity;
    probe.grain = to.grain;
    probe.lightEffects = to.lightEffects;
    probe.lensBlur = to.lensBlur;
    probe.filmPresets = to.filmPresets;
    probe.filmSimulation = to.filmSimulation;
    probe.softlight = to.softlight;

    if (probe == to) {
        return TONE;
    }

    probe.gradient = to.gradient;
    probe.pcvignette = to.pcvignette;

    if (probe == to) {
        return GEOMETRY;
    }

    if (from.raw == to.raw && from.lensProf == to.lensProf && from.retinex == to.retinex
            && from.pdsharpening == to.pdsharpening && from.filmNegative == to.filmNegative
            && from.coarse == to.coarse) {
        return from.wb == to.wb ? ALLNORAW : WB;
    }

    return ALL;
}

}
