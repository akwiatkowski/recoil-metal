#pragma once

#include "core/model/Model.hpp"
#include "core/model/Sca.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace rm {

// What the vertex shader applies to a vertex, per bone.
//
// A rigid transform — a rotation and a translation, no scale — because that is
// all either content family expresses: .s3o carries translations only, and
// .sca's keys are a position and a quaternion. Storing it this way rather than
// as a 4x4 keeps the buffer at 32 bytes per bone and removes any chance of
// transposing a matrix between C++ and MSL, which is a bug that renders as
// *almost* right.
struct BoneTransform {
    std::array<float, 4> rotation{{1.0f, 0.0f, 0.0f, 0.0f}};  ///< quaternion (w, x, y, z)
    std::array<float, 3> translation{{0.0f, 0.0f, 0.0f}};
    /// Presentation-only builder-arm subtree membership. Zero for ordinary models; filled per
    /// uploaded batch from its resolved BuilderAimRig and consumed by the unit shader.
    std::uint32_t builderFlags = 0;
};

static_assert(sizeof(BoneTransform) == 32,
              "BoneTransform must stay tightly packed — the shader reads it as a "
              "packed_float4 and a packed_float3");

/// Appends a local rotation about a model-space pivot to the parent joint.
[[nodiscard]] BoneTransform rotateJoint(const BoneTransform& parent,
                                        const std::array<float, 3>& pivot,
                                        const std::array<float, 3>& unitAxis,
                                        float angle) noexcept;

// The transform each bone contributes when nothing is animating.
//
// This is where the two families' vertex conventions are reconciled, and it is
// the only place that difference has to exist:
//
//   Recoil  vertices are bone-local, so the bone contributes its accumulated
//           offset — exactly what milestone 5 added to each vertex directly.
//   SupCom  vertices are already in model space, so the bone contributes
//           nothing. Identity, not "no transform": the same buffer is bound
//           either way and the shader has no branch.
[[nodiscard]] std::vector<BoneTransform> restPose(const Model& model);

/// For each of the model's bones, the animation bone driving it — or -1.
///
/// Matched by NAME, not by index. The two files agree in order in practice, but
/// neither states that they must, and a silently mismatched pair animates a
/// model into knots rather than failing.
[[nodiscard]] std::vector<int> mapBonesToAnimation(const Model& model,
                                                   const sca::Animation& animation);

// The pose at a time in seconds, as a transform per model bone.
//
// Time wraps at the animation's duration, so a caller can hand it a clock. Keys
// are interpolated: linearly for position, and for rotation by normalised lerp
// with a hemisphere fix rather than a true slerp — at 30 keys a second adjacent
// rotations are close enough that the two are indistinguishable, and nlerp
// cannot divide by a near-zero sine.
//
// A bone the animation does not drive falls back to the model's own local
// transform, so it reproduces its rest position while still following any
// ancestor that IS driven — a partially matched animation moves what it can
// instead of collapsing the model.
[[nodiscard]] std::vector<BoneTransform> poseAt(const Model& model,
                                                const sca::Animation& animation,
                                                std::span<const int> boneMap, float seconds);

/// Uniformly spaced samples for the GPU. A loop closes onto its first pose;
/// a one-shot includes the authored end pose rather than wrapping at duration.
[[nodiscard]] std::vector<BoneTransform> bakePoses(const Model& model,
                                                    const sca::Animation& animation,
                                                    bool oneShot);

/// Mesh-space travel of the turret mount. The walk owns its position, while
/// aim and recoil own everything above it, including both barrels.
using WalkOffsets = std::vector<std::array<float, 3>>;
[[nodiscard]] WalkOffsets walkOffsets(const Model& model, const sca::Animation& animation,
                                      std::span<const std::uint32_t> turretFlags);
[[nodiscard]] std::array<float, 3> walkOffsetAt(const WalkOffsets& offsets,
                                                float phase) noexcept;

/// How one drawn instance is placed in the world — the fields the vertex shader reads from
/// `UnitInstanceIn` to orient a model (`shaders/Units.hpp`), and nothing it does not.
struct InstancePlacement {
    std::array<float, 3> position{{0.0f, 0.0f, 0.0f}};
    float rotationX = 0.0f;  ///< pitch, radians about +X
    float rotationY = 0.0f;  ///< yaw, radians about +Y
    float rotationZ = 0.0f;  ///< roll, radians about +Z
    float scale = 1.0f;      ///< mesh units to elmos
};

/// Where a posed bone's origin sits in the world for one instance.
///
/// The CPU twin of the shader's `unitOrient(local, inst) * scale + position`, applied to
/// the bone's translation from `restPose` or `poseAt`: roll about Z, then pitch about X,
/// then yaw about Y, then scale, then the instance's position. It exists so anything that
/// must meet a drawn bone — a build beam's end, a muzzle, an aiming arm — asks the same
/// arithmetic the picture was made with, rather than a second convention that agrees on
/// flat ground and drifts on a slope.
[[nodiscard]] std::array<float, 3> boneWorldPosition(const BoneTransform& bone,
                                                     const InstancePlacement& instance) noexcept;

/// A one-shot animation's clock, in cycles: how far past its start the frame is.
/// The shader clamps past the end (holds deployed) and floors before the start,
/// so a unit built later simply starts later — no per-instance start time beyond
/// the tick it deployed, which the caller already knows. Zero duration or a now
/// before deployed means the beginning, never a division by zero or a rewind.
[[nodiscard]] inline float unpackPhase(std::uint64_t deployedTick, std::uint64_t nowTick,
                                       float tickSeconds, float durationSeconds) noexcept {
    if (durationSeconds <= 0.0f || nowTick <= deployedTick) {
        return 0.0f;
    }
    return static_cast<float>(nowTick - deployedTick) * tickSeconds / durationSeconds;
}

} // namespace rm
