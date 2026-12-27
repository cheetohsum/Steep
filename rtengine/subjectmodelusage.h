// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include "procparams.h"

namespace rtengine {

// Segmenting before the deferred subject model is ready can populate the
// mask cache with a class-based fallback. A plain partner never segments.
// An edited partner's own tools are checked after loading its sidecar.
inline bool needsSubjectModel(const procparams::ProcParams& params)
{
    using DoubleExposure = procparams::DoubleExposureParams;
    const auto& de = params.doubleExposure;
    const auto& local = params.locallab;
    return params.lensBlur.enabled
        || (local.enabled && std::any_of(local.spots.begin(), local.spots.end(),
                [](const auto& spot) { return spot.useAIMask; }))
        || (de.enabled && std::any_of(de.layers.begin(), de.layers.end(),
                [](const DoubleExposure::Layer& layer) {
                    return layer.enabled
                        && (layer.maskClass != DoubleExposure::MaskClass::OFF || layer.depthEnabled);
                }));
}

} // namespace rtengine
