#pragma once

#include "core/map/HeightField.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace rm {

// A ground decal: coloured geometry laid over the terrain, following its shape.
//
// Two kinds so far — the ring under a selected unit, and the marker where an
// order was given — and they share everything but their outline. Both conform to
// the ground rather than being flat quads tilted by a surface normal, both ride
// the same buffer, and both are drawn in one call, which is why the colour is per
// vertex rather than per draw. Textured scorch fans are grouped by material.
//
// One vertex, laid out for direct upload with no repacking.
//
// The colour rides per vertex rather than per draw so that one buffer covers a
// whole mixed selection — several teams, or a unit highlighted differently from
// the rest — in a single draw call. Twelve bytes a vertex is a poor trade in the
// abstract and a good one here, because a selection is tens of units and the
// alternative is a draw call each.
struct DecalVertex {
    std::array<float, 3> position;  ///< world elmos, already lifted clear of the ground
    std::array<float, 4> colour;    ///< straight (non-premultiplied) rgba
    std::array<float, 2> uv{};
    std::uint32_t material = UINT32_MAX;  ///< ground overlays without an albedo use colour
};

static_assert(sizeof(DecalVertex) == 40, "DecalVertex must match DecalVertexIn");

/// The two base streams in defaultexplosions.lua and the per-script overrides.
/// Indices 0..21 are ImpactMark::textureIndex; larger base hits select the
/// decal counterpart of a splat. Duplicate names share one uploaded material.
inline constexpr std::string_view kScorchAlbedos[]{
    "/env/common/splats/scorch_001_albedo.dds", "/env/common/splats/scorch_002_albedo.dds",
    "/env/common/splats/scorch_003_albedo.dds", "/env/common/splats/scorch_004_albedo.dds",
    "/env/common/splats/scorch_005_albedo.dds", "/env/common/splats/scorch_006_albedo.dds",
    "/env/common/splats/scorch_007_albedo.dds", "/env/common/splats/scorch_008_albedo.dds",
    "/env/common/splats/scorch_009_albedo.dds", "/env/common/splats/scorch_010_albedo.dds",
    "/env/common/decals/crater_radial01_albedo.dds", "/env/common/decals/scorch_011_albedo.dds",
    "/env/common/decals/scorch_001_albedo.dds", "/env/common/decals/nuke_scorch_001_albedo.dds",
    "/env/common/decals/scorch_004_albedo.dds", "/env/common/decals/scorch_012_albedo.dds",
    "/env/common/decals/crater01_albedo.dds", "/env/common/splats/scorch_004_albedo.dds",
    "/env/common/decals/crater01_albedo.dds", "/env/common/decals/nuke_scorch_002_albedo.dds",
    "/env/common/splats/scorch_008_albedo.dds", "/env/common/decals/scorch_012_albedo.dds",
    "/env/common/decals/scorch_001_albedo.dds", "/env/common/decals/scorch_002_albedo.dds",
    "/env/common/decals/scorch_003_albedo.dds", "/env/common/decals/scorch_004_albedo.dds",
    "/env/common/decals/scorch_005_albedo.dds", "/env/common/decals/scorch_006_albedo.dds",
    "/env/common/decals/scorch_007_albedo.dds", "/env/common/decals/scorch_008_albedo.dds",
    "/env/common/decals/scorch_009_albedo.dds", "/env/common/decals/scorch_010_albedo.dds",
    "/env/common/splats/czar_mark01_albedo.dds",
};
inline constexpr int kScorchDecalOffset = 22;
inline constexpr int kBeamScorchAlbedo = 32;

/// Segments around a selection ring.
///
/// 32 is a ring whose facets are under a pixel at the closest an RTS camera
/// gets, and 192 vertices — small enough that a hundred of them is a megabyte.
inline constexpr int kRingSegments = 32;

/// How thick the drawn band is, in elmos.
///
/// A constant width rather than a fraction of the radius: the ring is a piece of
/// interface, and interface should not get fatter because the unit is bigger.
inline constexpr float kRingThicknessElmos = 2.5f;

/// How far the ring floats above the ground it samples, in elmos.
///
/// It exists to lose a depth fight, not to be seen: the ring samples the same
/// heightfield the terrain is built from, so without a lift the two surfaces are
/// coplanar and z-fighting speckles the band. Small enough that it does not read
/// as hovering, and it is drawn without writing depth so nothing hides behind it.
inline constexpr float kRingLiftElmos = 1.5f;

/// Axis-aligned square outline, sampled around its perimeter to follow terrain.
void appendSelectionSquare(std::vector<DecalVertex>& out, const HeightField& field,
                           std::array<float, 3> centre, float halfExtentElmos,
                           std::array<float, 4> colour);

/// The square's corner-cut sibling: the official shape for a resource deposit. The chamfer
/// is a fraction in (0, 1): the cut line sits where |dx| + |dz| reaches (2 - chamfer) times
/// the half extent, so 0.4 cuts noticeably and 1.0 would cut the square back to a diamond.
/// Thickness is a parameter here rather than the selection default because a deposit is a
/// map mark, not interface: it draws thinner than a selection outline.
void appendSelectionChamferedSquare(std::vector<DecalVertex>& out, const HeightField& field,
                                    std::array<float, 3> centre, float halfExtentElmos,
                                    std::array<float, 4> colour, float thicknessElmos,
                                    float chamferFraction);

// Appends one ring, as a triangle list, following the ground under it.
//
// Conforming rather than a flat disc tilted by the terrain normal, which is the
// cheaper and more common approach. A ring is 8 to 40 elmos across and a
// heightfield square is 8, so a flat ring spans several squares of real relief
// and buries a third of itself in any slope that is not planar — exactly the
// broken ground where knowing what is selected matters most.
//
// `centre` is the unit's world position; only x and z are read, since the ring's
// height comes from the ground at each point around it rather than from the
// unit. That is what keeps a ring on a hillside level with the hill instead of
// with the unit standing on it.
void appendSelectionRing(std::vector<DecalVertex>& out, const HeightField& field,
                         std::array<float, 3> centre, float radiusElmos,
                         std::array<float, 4> colour,
                         float thicknessElmos = kRingThicknessElmos,
                         int segments = kRingSegments);

/// How wide the marker at a move order is drawn, in elmos.
///
/// 14 is a little under two heightmap squares — big enough to find on a map at a
/// working zoom, small enough that it does not claim ground the order did not.
inline constexpr float kOrderMarkerRadiusElmos = 14.0f;

/// How long a marker stays, in seconds.
///
/// It answers "did that click land, and where" and then stops being useful. A
/// marker that outlived the walk would leave the map littered with places units
/// have already been, and a permanent one would need a way to be dismissed.
inline constexpr float kOrderMarkerSecondsToLive = 1.6f;

// Appends a marker where an order was given: a ring, and a cross through it.
//
// The cross is the point. A ring alone is what a SELECTION looks like, and the two
// appear within a second of each other on the same ground — a right-click follows
// a left-click — so two rings of different colours would be one distinction too
// subtle in the one place the player is looking. Different shape, not just
// different hue, and it survives being colour-blind or being small.
//
// `age` is how long the marker has existed, in seconds. It shrinks and fades over
// kOrderMarkerSecondsToLive, and past that contributes nothing at all — a caller
// can keep asking without checking, which is what lets the app hold one marker per
// order and let them expire on their own.
void appendOrderMarker(std::vector<DecalVertex>& out, const HeightField& field,
                       std::array<float, 3> centre, std::array<float, 4> colour, float age,
                       float radiusElmos = kOrderMarkerRadiusElmos);

// Appends the refusal mark: a red cross ALONE, at the unit that reported no route.
//
// AT THE UNIT, not at the destination — the destination got its order marker, and the
// question a refusal raises is WHICH of the selected units is not coming. No ring, because
// a ring is what an acknowledged thing looks like in this vocabulary; it fades without
// shrinking, because contraction says "landed here" and nothing landed. Ages on the order
// marker's clock, and past the lifetime contributes nothing, so the caller may keep asking.
void appendNoRouteMarker(std::vector<DecalVertex>& out, const HeightField& field,
                         std::array<float, 3> centre, float age);

// Appends one ground-following bar between two world points — the segment a drawn order
// queue is made of. Sampled along its length at roughly heightmap-square pitch, so a line
// across a valley lies in the valley rather than chording over it; only x and z of the
// endpoints are read, the ground supplying the heights the way it does for every decal.
void appendGroundSegment(std::vector<DecalVertex>& out, const HeightField& field,
                         std::array<float, 2> fromXZ, std::array<float, 2> toXZ,
                         std::array<float, 4> colour, float widthElmos);

/// A waypoint node: a small filled diamond on the ground. A DIAMOND rather than a square so
/// a node cannot be mistaken for a building's footprint at a glance — nothing rectangular in
/// this vocabulary is ephemeral, and nothing ephemeral is rectangular.
void appendGroundNode(std::vector<DecalVertex>& out, const HeightField& field,
                      std::array<float, 2> atXZ, std::array<float, 4> colour,
                      float halfElmos);

/// How wide a wreck's scorch mark is drawn, relative to the unit's own radius.
///
/// A little over twice, so a wreck reads as bigger than the thing that made it — an
/// explosion throws debris further than the hull it came from — while still being
/// unmistakably at one place rather than a general smudge.
inline constexpr float kWreckMarkRadiusFactor = 2.2f;

// Appends the scorch a destroyed unit leaves: a filled disc, darkest at the centre.
//
// A DISC rather than a ring, which is the whole distinction from the two decals above. A
// ring means "this unit is yours" or "go here"; both are things the player did. A wreck is
// a fact about the ground, so it is filled — and it is drawn dark and translucent rather
// than in an army colour, because a battlefield with team-coloured wrecks reads as a
// battlefield still occupied by both teams.
//
// Darkest at the centre and fading to nothing at the rim: a hard-edged disc reads as a
// painted circle, and scorching does not have an edge.
//
// Permanent, unlike the order marker. A wreck IS the record of what happened here, and a
// battlefield that tidied itself up would lose exactly the information a player wants
// afterwards. There is no `age`, and a caller keeps them until the scene is torn down.
// `rotationRadians` spins the fan's first spoke: retail rotates every scorch by a
// random 0..2pi angle (`defaultexplosions.lua` C-290). The caller owns the angle —
// the projection derives it from the mark, so no sim RNG is spent (C-297).
// Zero keeps the legacy axis-aligned fan.
void appendWreckMark(std::vector<DecalVertex>& out, const HeightField& field,
                     std::array<float, 3> centre, float radiusElmos,
                     int segments = kRingSegments, float rotationRadians = 0.0f);

/// Vertices one wreck mark contributes: one triangle per segment, since a filled disc is a
/// fan rather than a band.
[[nodiscard]] constexpr std::size_t wreckVertexCount(int segments = kRingSegments) noexcept {
    return static_cast<std::size_t>(segments) * 3;
}

/// Vertices one ring contributes: two triangles per segment.
[[nodiscard]] constexpr std::size_t ringVertexCount(int segments = kRingSegments) noexcept {
    return static_cast<std::size_t>(segments) * 6u;
}

} // namespace rm
