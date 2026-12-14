// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <memory>

namespace steep {

// GUI-owned copy of only the framing submitted to the comparison pane.
// Vignetting and chromatic aberration belong to the look, not the framing.
template<class Params>
class BeforeGeometry
{
    decltype(Params::crop) crop{};
    decltype(Params::coarse) coarse{};
    decltype(Params::commonTrans) commonTrans{};
    decltype(Params::rotate) rotate{};
    decltype(Params::distortion) distortion{};
    decltype(Params::lensProf) lensProf{};
    decltype(Params::perspective) perspective{};
    bool initialized = false;

public:
    bool update(const Params& source)
    {
        bool lensChanged = !initialized;
        if (!initialized || lensProf != source.lensProf) {
            // Ignore the two look-only switches in the comparison, then
            // retain the raw source flags for the next tick's fast path.
            lensProf.useVign = source.lensProf.useVign;
            lensProf.useCA = source.lensProf.useCA;
            lensChanged = !initialized || lensProf != source.lensProf;
            if (lensChanged) lensProf = source.lensProf;
        }
        if (!lensChanged && crop == source.crop && coarse == source.coarse
                && commonTrans == source.commonTrans && rotate == source.rotate
                && distortion == source.distortion && perspective == source.perspective) {
            return false;
        }
        crop = source.crop;
        coarse = source.coarse;
        commonTrans = source.commonTrans;
        rotate = source.rotate;
        distortion = source.distortion;
        perspective = source.perspective;
        initialized = true;
        return true;
    }

    void apply(Params& dest) const
    {
        dest.crop = crop;
        dest.coarse = coarse;
        dest.commonTrans = commonTrans;
        dest.rotate = rotate;
        dest.distortion = distortion;
        dest.lensProf = lensProf;
        dest.lensProf.useVign = false;
        dest.lensProf.useCA = false;
        dest.perspective = perspective;
    }
};

// One owned snapshot per history row. The ordinary editor supplies no batch
// mask, so only batch edits need to allocate and copy one.
template<class Params, class Mask>
class HistorySnapshot
{
    std::unique_ptr<Mask> mask;

public:
    Params params;

    HistorySnapshot(const Params& source, const Mask* edited)
        : mask(edited ? new Mask(*edited) : nullptr), params(source) {}

    void update(const Params& source, const Mask* edited)
    {
        params = source;
        if (!edited) mask.reset();
        else if (mask) *mask = *edited;
        else mask = std::make_unique<Mask>(*edited);
    }

    const Mask& maskOr(const Mask& fallback) const
    {
        return mask ? *mask : fallback;
    }
};

} // namespace steep
