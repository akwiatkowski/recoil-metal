#pragma once

#include "core/model/Pose.hpp"
#include "core/unit/UnitDef.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rm {

inline constexpr std::uint32_t kBuilderYawBone = 1U << 0U;
inline constexpr std::uint32_t kBuilderPitchBone = 1U << 1U;
/// A recoiling bone and everything bolted to it. A third bit, because a barrel
/// both aims (yaw/pitch bits from its turret rig) and slides (this bit).
inline constexpr std::uint32_t kBuilderRecoilBone = 1U << 2U;
/// The telescope bone of the same rack — retail gives it its OWN
/// `CSlideManipulator` with its own goal (`TelescopeRecoilDistance`, falling
/// back to `RackRecoilDistance`), so it needs its own bit and its own travel
/// rather than sharing the rack's. UES0302's muzzle IS this bone: without the
/// channel its gun kicks and its muzzle stays home.
inline constexpr std::uint32_t kBuilderTelescopeBone = 1U << 7U;

/// The turret rig's bits, deliberately DISJOINT from the builder's three: a unit
/// can carry both an arm and a ring (the ACU does), and one bone buffer has to
/// say which pivots and which per-instance angles each subtree takes. The shader
/// reads bits 3..5 against `inst.turretYaw`/`turretPitch` and the turret uniform
/// block; bits 0..2 keep meaning the builder's.
inline constexpr std::uint32_t kTurretYawBone = 1U << 3U;
inline constexpr std::uint32_t kTurretPitchBone = 1U << 4U;
/// The second arm of a `TurretDualManipulators` weapon: its own trunnion pivot,
/// its own pitch scalar (`turretPitch2`).
inline constexpr std::uint32_t kTurretPitch2Bone = 1U << 5U;
/// ...and its own YAW about that same trunnion (`turretYaw2`) — retail's
/// per-manipulator aim controller, needed because the two arms' rest
/// directions splay and no shared angle converges both.
inline constexpr std::uint32_t kTurretYaw2Bone = 1U << 6U;

/// A `BuilderArmManipulator` resolved from blueprint bone references onto one model.
struct BuilderAimRig {
    std::vector<std::uint32_t> boneFlags;
    std::array<float, 3> yawPivot{};
    std::array<float, 3> yawAxis{{0.0f, 1.0f, 0.0f}};
    std::array<float, 3> pitchPivot{};
    std::array<float, 3> pitchAxis{{1.0f, 0.0f, 0.0f}};
    std::array<float, 3> aimPoint{{0.0f, 0.0f, 1.0f}};
    /// Whether the muzzle bone resolved. Coarse meshes merge small bones away,
    /// so an LOD rig aims without one (by barrel direction) while its flashes
    /// fall back to the fine muzzle offset the definition keeps.
    bool hasMuzzle = false;
    /// The barrel's rest direction for the pitch solve. The yaw solve reads
    /// (aimPoint - yawPivot); pitch needs its own reference because the two
    /// pivots do not coincide — reusing the yaw reference skews elevation by
    /// the pivot offset (13 degrees on the Titan). Arms store (aimPoint -
    /// pitchPivot), which reproduces their historical math bit for bit.
    std::array<float, 3> aimDir{{0.0f, 0.0f, 1.0f}};
    float yawMin = 0.0f;
    float yawMax = 0.0f;
    float yawSlew = 0.0f;
    float pitchMin = 0.0f;
    float pitchMax = 0.0f;
    float pitchSlew = 0.0f;

    /// The dual manipulator's trunnion, mesh units. `pitch2Axis` is normalised at
    /// resolve so the SAME pitch scalar elevates both arms — a mirrored mesh
    /// otherwise pitches the left barrel down while the right one comes up.
    std::array<float, 3> pitch2Pivot{};
    std::array<float, 3> pitch2Axis{{1.0f, 0.0f, 0.0f}};
    bool hasPitch2 = false;
    bool sharedPitch = false; ///< Two parallel tubes bolted to one elevation bone.
    std::array<float, 3> aimDir2{{0.0f, 0.0f, 1.0f}};

    // These joints need their own pivots, not the primary shader's two.
    std::vector<std::size_t> linkedPitches;
    struct IndependentArm {
        std::size_t yaw, pitch;
    };
    std::optional<IndependentArm> independentArm;
    // Physical exits when the aim marker is not on the firing branch.
    std::vector<std::size_t> rackMuzzles;

    [[nodiscard]] bool exists() const noexcept { return !boneFlags.empty(); }
};

struct BuilderAimAngles {
    float yaw = 0.0f;
    float pitch = 0.0f;
    /// The dual manipulator's own angles — used only by bones carrying
    /// `kTurretPitch2Bone`/`kTurretYaw2Bone`, so builders and single guns
    /// never read them.
    float yaw2 = 0.0f;
    float pitch2 = 0.0f;
};

/// Resolves names/indices, pivots, axes, limits and subtree membership once per model.
[[nodiscard]] BuilderAimRig resolveBuilderAim(
    const Model& model, const unitdef::BuilderArmSpec& spec,
    std::span<const std::string> effectBones = {});

/// What a weapon's turret needs, in RADIANS: the presentation layer converts once when
/// it resolves, because the weapon already states speeds in radians while the firing
/// arc arrives in degrees. Same two-axis shape as a builder arm — a yaw ring carrying
/// a pitching barrel — so the resolved rig answers the same builderAimAt/step/apply
/// calls and the unit shader needs no second aim path.
struct TurretAimSpec {
    unitdef::BoneRef yawBone;
    unitdef::BoneRef pitchBone;
    unitdef::BoneRef muzzleBone;
    /// `TurretBoneDualPitch`/`TurretBoneDualMuzzle`, present only when the weapon
    /// states `TurretDualManipulators`. The second arm shares the yaw ring but
    /// gets a yaw and pitch of its own about its trunnion — the retail 'Left'
    /// aim controller.
    unitdef::BoneRef pitch2Bone;
    unitdef::BoneRef muzzle2Bone;
    std::span<const unitdef::WeaponRack> racks{};
    bool rackSlavedToTurret = false;
    float yawMin = -3.14159265f;
    float yawMax = 3.14159265f;
    float yawSlew = 6.2831853f;
    float pitchMin = -1.5707964f;
    float pitchMax = 1.5707964f;
    float pitchSlew = 6.2831853f;

    [[nodiscard]] bool exists() const noexcept {
        return yawBone.present() && pitchBone.present() && muzzleBone.present();
    }
};

/// The turret twin of resolveBuilderAim: flags mark the ring and barrel subtrees, the
/// aim point is the muzzle. Each degree of freedom resolves independently — a coarse
/// mesh that merged the trunnion away still gets its ring's yaw, with the missing
/// side's arc clamped to rest. Only a mesh with NEITHER bone yields an empty rig.
[[nodiscard]] BuilderAimRig resolveTurretAim(const Model& model, const TurretAimSpec& spec);

/// Solve the two physical hinges for an already released shot. Directions
/// are in mesh space, angles in radians. A target position is not a tangent.
[[nodiscard]] BuilderAimAngles aimAlong(const std::array<float, 3>& bore,
                                        const std::array<float, 3>& direction,
                                        const std::array<float, 3>& yawAxis,
                                        const std::array<float, 3>& pitchAxis);

/// The recoil subtree for one bone name: the bone and everything descending from
/// it, flagged for the slide. Empty when the name resolves to nothing — a gun
/// with no authored rack simply does not kick. Case-insensitive like the turret.
[[nodiscard]] std::vector<std::uint32_t> resolveRecoilFlags(const Model& model,
                                                            std::string_view boneName);

/// The telescope twin of resolveRecoilFlags: same subtree walk, the telescope
/// bit instead of the rack's. A rack's telescope is usually INSIDE the rack's
/// subtree, so a bone can carry both bits and slide by the sum — exactly what
/// retail's two stacked `CSlideManipulator`s produce.
[[nodiscard]] std::vector<std::uint32_t> resolveTelescopeFlags(
    const Model& model, std::string_view boneName);

/// One decay step toward rest: linear, clamped at zero, in fractions of full travel.
[[nodiscard]] float stepRecoil(float amount, float returnPerStep) noexcept;

/// The recoil slide resolved for one weapon: signed travels in elmos and the
/// return rate as a fraction of full travel per tick, per channel.
///
/// THE RETAIL LAW (mohodata `lua/sim/defaultweapons.lua:270-298`): on fire,
/// `PlayRackRecoil` creates a `CSlideManipulator` per rack/telescope bone,
/// `SetGoal(0,0,RackRecoilDistance)` with `SetSpeed(-1)` — an INSTANT kick to
/// the full distance along the bone's local Z. `PlayRackRecoilReturn` waits
/// one tick, then `SetGoal(0,0,0)` at `RackRecoilReturnSpeed` — a linear run
/// home. The kick lands on the `WeaponFired` tick; the decay-then-kick order
/// in advanceMatch is what the `WaitTicks(1)` hold becomes here.
///
/// THE DEFAULT RETURN SPEED (`defaultweapons.lua:62`) is the field most
/// blueprints leave out — only 6 of ~206 recoil weapons author one:
///
///     speed = abs(dist / ((1/RateOfFire) - MuzzleChargeDelay)) * 1.25
///
/// "so that it finishes returning just as the next shot is ready" (the file's
/// own comment), with `dist` the LARGER of the rack and telescope travels.
/// Lua edge cases this reproduces: `RateOfFire = 0` divides by zero and yields
/// speed 0 (the slide stays kicked forever); a charge delay at or past the
/// firing interval yields inf (an instant return).
struct RecoilSpec {
    /// Signed rack travel in elmos — the sign is authored and real: negative
    /// slides backwards along the barrel (the Titan's -0.2), positive forwards
    /// (UEL0203's +0.1). Zero when the weapon authors no `RackRecoilDistance`.
    float rackDistanceElmos = 0.0f;
    /// Signed telescope travel in elmos — `TelescopeRecoilDistance` when
    /// authored, the rack distance otherwise (the Lua `or` fallback). Zero
    /// when the rack names no `TelescopeBone`.
    float telescopeDistanceElmos = 0.0f;
    /// Fraction of each channel's own travel returned per tick. Both sliders
    /// run home at the SAME speed in retail, so the channel with the longer
    /// travel takes proportionally longer — the fractions differ.
    float rackReturnPerTick = 0.0f;
    float telescopeReturnPerTick = 0.0f;
};

/// Resolves a weapon's recoil spec: signed distances converted by
/// `meshToElmos`, the return speed (authored or the default formula above)
/// converted to per-tick travel fractions at `ticksPerSecond`.
[[nodiscard]] RecoilSpec resolveRecoilSpec(const unitdef::Weapon& weapon,
                                           float meshToElmos, float ticksPerSecond,
                                           const unitdef::WeaponRack* rack = nullptr) noexcept;

/// A shared ring's owner sets its yaw; a second barrel still solves its own pitch.
[[nodiscard]] BuilderAimAngles builderAimAt(const BuilderAimRig& rig,
                                            const std::array<float, 3>& target,
                                            std::optional<float> sharedYaw = {}) noexcept;

/// Slews toward an aim pose at the blueprint's rates. A non-positive dt snaps, as deterministic
/// headless captures do elsewhere in presentation.
[[nodiscard]] BuilderAimAngles stepBuilderAim(BuilderAimAngles from, BuilderAimAngles to,
                                              const BuilderAimRig& rig,
                                              float dtSeconds) noexcept;

/// Applies the same pitch-then-yaw hierarchy operation used by the unit shader.
[[nodiscard]] std::array<float, 3> applyBuilderAim(const std::array<float, 3>& point,
                                                  std::uint32_t boneFlags,
                                                  const BuilderAimRig& rig,
                                                  BuilderAimAngles angles) noexcept;

/// Converts a world point into the model coordinates the rig is authored in, reversing the
/// instance's translate/scale/yaw/pitch/roll transform.
[[nodiscard]] std::array<float, 3> builderTargetInModel(
    const std::array<float, 3>& world, const InstancePlacement& instance) noexcept;

} // namespace rm
