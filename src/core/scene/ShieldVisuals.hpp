#pragma once

#include <array>

namespace rm {

/// One world-space sphere in elmos, packed like ShieldIn in Outline.hpp.
/// Metal intersects the shell analytically; no per-frame triangle mesh.
struct ShieldInstance {
    std::array<float, 3> centre;
    float radius;
    float strength; ///< Remaining charge, normalized against the live maximum.
};

static_assert(sizeof(ShieldInstance) == 5 * sizeof(float));

} // namespace rm
