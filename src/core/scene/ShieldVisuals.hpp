#pragma once

#include <array>

namespace rm {

/// Keep two recent wavefronts so a second shot need not erase the first.
/// XYZ is the outward direction, W the age as a fraction of the visible pulse.
using ShieldWave = std::array<float, 4>;
inline constexpr ShieldWave kQuietWave{0, 0, 0, 1};
inline constexpr float kRippleSeconds = 0.6f; // Six default ticks: shorter than a typical reload.
// Art timing: a quick implosion, then a slower rebuild over the last paid
// second. Short recharge intervals split their available time between them.
inline constexpr float kCollapseSeconds = 0.4f;
inline constexpr float kReformSeconds = 1.0f;

/// One world-space sphere in elmos, packed like ShieldIn in Outline.hpp.
/// Metal intersects the shell analytically; no per-frame triangle mesh.
struct ShieldInstance {
    std::array<float, 3> centre;
    float radius;
    float strength; ///< Remaining charge, normalized against the live maximum.
    std::array<ShieldWave, 2> waves{kQuietWave, kQuietWave};
    float deployment = 1; ///< Negative during collapse, 0..1 on recharge.
};

static_assert(sizeof(ShieldInstance) == 14 * sizeof(float));

} // namespace rm
