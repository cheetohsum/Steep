// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>

namespace rtengine {

class ImageSource;
namespace procparams {
class ProcParams;
struct RAWParams;
struct LensProfParams;
struct CoarseTransformParams;
}

// Pipeline callers consume channel minima only with automatic black levels
// enabled. Explicit ImageSource::preprocess requests still report them in
// manual mode, including through precomputeFullQuality and its handoff.
struct RawPipeline
{
    static std::array<float, 3> preprocess(ImageSource& source, const procparams::RAWParams& raw,
                                           const procparams::LensProfParams& lens,
                                           const procparams::CoarseTransformParams& coarse,
                                           bool prepareDenoise);
    // Resolve once on the first full-size denoise read, before tile work.
    static double denoiseExposure(ImageSource& source);
    static bool precompute(ImageSource& source, const procparams::ProcParams& params,
                           const std::atomic<bool>* abandon = nullptr);
};

} // namespace rtengine
