#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "params/locallab.h"

namespace rtengine {
class StagedImageProcessor;

// Single-spot snapshot. No widget, processor or borrowed mask survives the GUI call.
struct MaskFrame {
    procparams::LocallabParams local;
    std::string image;
    int fw = 0, fh = 0, skip = 1;
    std::uint64_t geometry = 0, generation = 0;
    static std::shared_ptr<MaskFrame> capture(StagedImageProcessor*, int index, int limit);
    bool same(const MaskFrame& b) const {
        if (fw != b.fw || fh != b.fh || image != b.image || geometry != b.geometry
                || generation != b.generation || skip != b.skip
                || local.spots.size() != 1 || b.local.spots.size() != 1) return false;
        // Only inputs to MaskFrame::render and evaluateOverlay affect coverage.
        // In particular exposure, colour edits and the row name do not.
        const auto& a = local.spots.front();
        const auto& s = b.local.spots.front();
        if (a.shape != s.shape || a.spotMethod != s.spotMethod || a.loc != s.loc
                || a.centerX != s.centerX || a.centerY != s.centerY
                || a.transit != s.transit || a.transitweak != s.transitweak
                || a.transitgrad != s.transitgrad || a.feather != s.feather
                || a.gradangle != s.gradangle || a.gradType != s.gradType
                || a.gradInvert != s.gradInvert || a.gradProfile != s.gradProfile
                || a.polyMaskFeather != s.polyMaskFeather || a.polyMaskPoints != s.polyMaskPoints
                || a.useAIMask != s.useAIMask) return false;
        return !a.useAIMask || (a.aiMaskClass == s.aiMaskClass && a.circrad == s.circrad
            && a.aiMaskThreshold == s.aiMaskThreshold && a.aiMaskFeather == s.aiMaskFeather
            && a.aiMaskBlur == s.aiMaskBlur && a.aiMaskInvert == s.aiMaskInvert
            && a.aiMaskOpacity == s.aiMaskOpacity && a.aiMaskRefineRadius == s.aiMaskRefineRadius
            && a.aiMaskRefineEps == s.aiMaskRefineEps && a.aiMaskShapeOp == s.aiMaskShapeOp
            && a.aiMaskDepthRange == s.aiMaskDepthRange && a.aiMaskPaint == s.aiMaskPaint);
    }
    int width() const { return (fw + skip - 1) / skip; }
    int height() const { return (fh + skip - 1) / skip; }
    bool render(std::vector<unsigned char>& alpha) const;
};
}
