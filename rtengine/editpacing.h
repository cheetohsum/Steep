#pragma once
#include <algorithm>

namespace rtengine {
namespace editpacing {

// One expensive outlier (e.g. a cold model or transform plan) should not
// set the cadence of the next several frames. A genuinely slower pipeline
// can still double the estimate on successive passes.
inline unsigned int update(unsigned int previous, unsigned int elapsed)
{
    const unsigned int bounded = std::min(elapsed, 150u);
    if (!previous) return std::min(bounded, 40u);
    const auto sample = std::min(bounded, std::max(32u, 2 * previous));
    return (previous + 3 * sample) / 4;
}

// Leave time for the next input event and the panel-to-engine handoff
// while the current frame finishes. The engine coalesces pending edits.
inline unsigned int delay(unsigned int measured)
{
    return measured - std::min(8u, measured / 4);
}

} // namespace editpacing
} // namespace rtengine
