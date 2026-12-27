#include "rtengine/refreshmap.h"
#include "rtengine/previewrefresh.h"

#include <cstdlib>
#include <iostream>

int main()
{
    using namespace rtengine;
    static_assert(mergePreviewRefresh(0, EFFECTS) == EFFECTS, "effects are reusable");
    static_assert(mergePreviewRefresh(EFFECTS, M_HIGHQUAL) == (EFFECTS | M_HIGHQUAL), "settle");
    static_assert(mergePreviewRefresh(EFFECTS, LUMINANCECURVE) == LUMINANCECURVE, "Lab after film");
    static_assert(mergePreviewRefresh(SHARPENING, EFFECTS) == LUMINANCECURVE, "Lab before film");
    static_assert(mergePreviewRefresh(TONE, EFFECTS) == TONE, "tone before film");
    static_assert(mergePreviewRefresh(EFFECTS, TONE) == TONE, "tone after film");
    const auto* mapper = RefreshMapper::getInstance();
    const ProcEvent events[] = {
        EvExpComp, EvToneCurve1, EvToneCurve2, EvRGBMasterCurve,
        EvRGBrCurve, EvRGBgCurve, EvRGBbCurve, EvRGBEnabled,
        EvRGBrCurveLumamode
    };
    const char* value = std::getenv("STEEP_LEGACY_TONE");
    const bool legacy = value && value[0] != '\0' && value[0] != '0';
    for (const auto& event : events) {
        const int flags = mapper->getAction(event);
        if (flags != (legacy ? AUTOEXP : TONE)) {
            std::cerr << "Unexpected refresh for event " << int(event) << '\n';
            return 1;
        }
    }
    const ProcEvent vibrance[] = {
        EvVibranceEnabled, EvVibrancePastels, EvVibranceSaturated, EvVibranceProtectSkins,
        EvVibranceAvoidColorShift, EvVibrancePastSatTog, EvVibrancePastSatThreshold, EvVibranceSkinTonesCurve
    };
    for (const auto& event : vibrance) {
        if (mapper->getAction(event) != LUMINANCECURVE) {
            std::cerr << "Unexpected Vibrance refresh for event " << int(event) << '\n';
            return 1;
        }
    }
    // Geometry and white balance must still invalidate upstream work.
    if (!(mapper->getAction(EvROTDegree) & M_TRANSFORM)
        || !(mapper->getAction(EvWBTemp) & M_INIT)) {
        std::cerr << "Upstream refresh was lost\n";
        return 1;
    }
    std::cout << "Interactive refresh tests passed (legacy=" << legacy << ")\n";
}
