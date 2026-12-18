#pragma once

#include "core/sim/TickRate.hpp"

#include "core/lua/LuaValue.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace rm::unitdef {

// What a unit shoots with.
//
// A blueprint's `Weapon` table is a Lua ARRAY, so a unit may have several — 247 of the
// 568 shipped units do, 494 weapons between them. Only the fields this engine can act
// on are read, on the same rule the rest of UnitDef follows.
//
// Spec read alongside the blueprints, cited rather than guessed at:
// `mohodata/lua/sim/defaultweapons.lua` for the firing cycle and
// `lua/sim/Unit.lua` for what damage does when it lands.

/// How a projectile travels, from `BallisticArc`.
///
/// Across the 393 weapons that state it: `RULEUBA_None` 294, `RULEUBA_LowArc` 83,
/// `RULEUBA_HighArc` 16. The distinction is not cosmetic — a flat shot needs line of
/// sight and an arced one does not, which is the whole of what artillery is for.
enum class BallisticArc : std::uint8_t {
    None,  ///< flat, straight at the target
    Low,   ///< a shallow lob
    High,  ///< artillery: up and over
};

[[nodiscard]] std::optional<BallisticArc> ballisticArcFromName(std::string_view name) noexcept;

/// What a weapon is FOR, from `WeaponCategory`.
///
/// Only enough of the twelve to decide whether this engine fires it. The important
/// one is `Death`: 99 of the 494 "weapons" are a unit's death explosion, which has no
/// target and no rate of fire and must never be aimed at anything. Reading it as a gun
/// would give a hundred units an unmissable, unreloadable cannon.
enum class WeaponRole : std::uint8_t {
    DirectFire,  ///< the ordinary case, and everything this milestone shoots
    AntiAir,     ///< read, not fired: nothing flies here yet
    Artillery,   ///< read, not fired: needs the high arc to mean something
    Death,       ///< the unit's own destruction. NOT a weapon that fires
    Other,       ///< bombs, torpedoes, kamikaze — read and ignored
};

[[nodiscard]] WeaponRole weaponRoleFromCategory(std::string_view category) noexcept;

/// Which of the sim's two movement layers a weapon may damage.
///
/// FA states richer Land/Water/Seabed/Air caps. This engine currently has one airborne layer
/// and one surface layer, so the three surface names deliberately collapse into one bit.
enum class TargetLayerMask : std::uint8_t {
    None = 0,
    Surface = 1,
    Air = 2,
    Both = 3,
};

/// The aiming cone a weapon gets when its blueprint states none.
///
/// Ten degrees: loose enough that an unstated tolerance never becomes a weapon that cannot
/// fire, tight enough that it is still an aim. The corpus's own values run 0 to 360 with a
/// mode of 2, so this is deliberately on the permissive side of typical — a missing field
/// should not be stricter than a stated one.
inline constexpr float kDefaultFiringToleranceDegrees = 10.0f;

/// Ten degrees in binary radians — `lround(10 * 65536 / 360)` — the value the default
/// converts to, kept as a constant so the field below needs no load-time work when the
/// blueprint states nothing.
inline constexpr std::int32_t kDefaultFiringToleranceBrads = 1820;
inline constexpr std::int32_t kHalfTurnBrads = 32768;

/// Degrees → binary radians, at LOAD time. A full turn is 65,536 brad, so a degree is
/// 65,536/360 = 182.04; rounded rather than truncated. This is the one place the conversion
/// runs: content converts once through the loader, and the sim compares integers — the same
/// rule every other authored angle follows.
[[nodiscard]] inline std::int32_t firingToleranceBradsFromDegrees(float degrees) noexcept {
    return static_cast<std::int32_t>(
        std::lround(std::max(0.0f, degrees) * (65536.0 / 360.0)));
}

/// The centre wraps around a full turn; range is a non-negative half-angle and values at least
/// one half-turn mean no firing-arc test at all.
[[nodiscard]] inline Brad arcCentreBradsFromDegrees(float degrees) noexcept {
    return static_cast<Brad>(static_cast<std::int32_t>(
        std::lround(degrees * (65536.0 / 360.0))));
}

[[nodiscard]] inline std::int32_t arcRangeBradsFromDegrees(float degrees) noexcept {
    return static_cast<std::int32_t>(
        std::lround(std::max(0.0f, degrees) * (65536.0 / 360.0)));
}

/// Builder and weapon tables both accept an SCM bone name or a zero-based index.
struct BoneRef {
    std::string name;
    int index = -1;

    [[nodiscard]] bool present() const noexcept { return !name.empty() || index >= 0; }
    [[nodiscard]] static BoneRef from(const lua::Value* value);
};

struct WeaponRack {
    BoneRef bone;
    std::vector<BoneRef> muzzles;
    BoneRef telescope{};
    std::optional<float> telescopeDistanceMesh{};
};

struct Weapon {
    std::string label;  ///< the blueprint's own `Label`, for messages

    /// `Audio.Fire = Sound { Bank = 'UELWeapon', Cue = 'UEL0201_Cannon_Sgl', LodCutoff = 'Weapon_LodCutoff' }`:
    /// the XACT sound bank, cue, and distance-cutoff class this weapon fires with.
    /// Presentation only; the sim never reads it. The cutoff names an XACT variable
    /// class in `SupCom.xgs` (e.g. UEL0201's `'Weapon_LodCutoff'`), resolved
    /// listener-side by the mixer.
    struct FireSound {
        std::string bank;
        std::string cue;
        std::string lodCutoff;
    };
    std::optional<FireSound> fireSound;

    WeaponRole role = WeaponRole::Other;
    BallisticArc arc = BallisticArc::None;

    /// `TargetType = 'RULEWTT_Projectile'` marks point defence. Its targets are shots rather
    /// than units, so it must wait for the projectile-interception path rather than joining
    /// ordinary unit acquisition.
    bool targetsProjectiles = false;

    /// `LeadTarget` — the muzzle aims where a moving target is GOING, not where it is: the
    /// target's measured per-tick step, advanced over the shot's flight time (retail runs two
    /// Newton iterations of exactly this, `C-171`). Leading is the default for every weapon —
    /// shooting at where a mover WAS is a guaranteed miss. The corpus states the field 44
    /// times: 34 `true`, and 10 authored `false` opt-outs that are honoured (torpedoes and
    /// beam generators — slow homing or hitscan-adjacent shots the flag exists to exempt).
    bool leadTarget = true;

    /// `CountedProjectile` means this weapon consumes a missile built and stored by its unit's
    /// silo. The stored count is separate mutable state; this is only the authored capability.
    bool countedProjectile = false;

    /// `NukeWeapon` selects the strategic silo slot. Counted weapons without it, including an
    /// SMD interceptor, occupy the tactical slot (`C-082`).
    bool nukeWeapon = false;

    /// The authored capacity for a counted projectile weapon. Zero preserves ordinary weapons.
    int maxProjectileStorage = 0;

    /// The counted projectile's own authored data, not the launcher's. Filled by the VFS-side
    /// blueprint resolver; `TIMMissileIntercerptor01_proj.bp:Economy` is the UEB4302 case,
    /// `Defense.MaxHealth` its damage pool (`C-087`: tacticals 1-3, nukes 25).
    struct ProjectileTraits {
        sim::Mag buildCostMass{};
        sim::Mag buildCostEnergy{};
        sim::Mag buildTime{};
        sim::Mag maxHealth{};
        /// The projectile's own authored categories, sorted and deduplicated exactly like
        /// a unit's (`C-088`: tacticals carry TACTICAL/MISSILE, nukes STRATEGIC/MISSILE).
        /// Point-defence target restrictions evaluate against these.
        std::vector<std::string> categories{};
        bool trackTarget = false;
        float turnRateDegreesPerSecond = 0.0f;
        float accelerationElmosPerSecond2 = 0.0f;
        float maxSpeedElmosPerSecond = 0.0f;
        /// `Physics.StayUnderwater` (projectile bp `+0x2AE`, `C-204`): while the
        /// shot is in the water its position Y is clamped to just under the
        /// waterline — position only, never velocity — which is what makes an
        /// ordinary projectile a torpedo. 56 shipped `_proj.bp` files set it.
        bool stayUnderwater = false;
        /// `Physics.DestroyOnWater` (projectile bp `+0x2AF`, `C-204`): the shot
        /// is destroyed outright on the tick it is in the water — no impact,
        /// no damage. 305 shipped `_proj.bp` files set it: most surface
        /// ordnance dies at the waterline rather than flying on submerged.
        bool destroyOnWater = false;
        /// `Physics.MaxZigZag` (C-171): the zig-zag amplitude in ogrids —
        /// how far the shot weaves off its course line. Negative falls back
        /// to the blueprint value, so 0 means "no authored weave".
        float maxZigZagElmos = 0.0f;
        /// `Physics.ZigZagFrequency` (C-171): seconds between re-rolls of the
        /// weave direction — three uniforms from the sim RNG each period.
        float zigZagPeriodSeconds = 0.0f;
        /// `Physics.HitAssignedTarget` (C-169, `Projectile.lua:101-105`): the
        /// shot collides only with its own tracking target. Four shipped
        /// interceptor blueprints author it (e.g.
        /// `TIMMissileIntercerptor01_proj.bp`).
        bool hitAssignedTarget = false;
        /// Top-level `DoNotCollideList` (C-169, `Projectile.lua:107-123`): categories
        /// this shot's interception sweep refuses. The depth charge
        /// (`AANDepthCharge01_proj.bp`) authors `{'TORPEDO'}`. Sorted like `categories`.
        std::vector<std::string> doNotCollide{};
        /// `Physics.DesiredShooterCap` (C-095): how many shooters may engage
        /// this projectile at once — the anti-overkill gate on point-defence
        /// acquisition. Nuke missiles carry 1-2; zero means uncapped.
        int desiredShooterCap = 0;
        /// `Physics.UseGravity` (C-172): the shot takes the ballistic
        /// acceleration even with no arc — and, like the arc term, only while
        /// it is not tracking (`TrackTarget` suppresses it).
        bool useGravity = false;
        /// `Physics.Lifetime` as authored shot life in TICKS (converted at parse
        /// via `TickRate::ticks` from the blueprint seconds): how long the shot
        /// flies before the `C-173` timeout impact. Nukes author 600 seconds under
        /// the schema spelling (`TIFMissileNuke01`); tacticals and the Aeon
        /// interceptor use the legacy `LifeTime` sibling (30 and 4). Zero means
        /// unstated — the 30-second engine default holds. Ticks, not seconds,
        /// because `core/sim` bans floats and the sim must never convert
        /// content mid-tick.
        int lifeTimeTicks = 0;
    } projectileTraits;

    /// The VFS locator whose blueprint supplies `projectileTraits`.
    std::string projectileId;

    /// A decoy flare (`C-088`): Aeon TMDs wear one instead of (UAB4201: alongside) an
    /// interceptor. `Weapon.Flare = {Category, Radius}` — hostile shots carrying the
    /// category that enter the radius are retargeted onto the flare's owner, never
    /// damaged. Absent for every non-Aeon defence in the corpus.
    struct Flare {
        /// The diverted category; the Lua defaults a missing one to `'MISSILE'`.
        std::string category = "MISSILE";
        /// Elmos, converted from the authored ogrids like every other range.
        sim::Fx radiusElmos{};
    };
    std::optional<Flare> flare;
    /// A smart-charge depth charge (`defaultantiprojectile.lua:DepthCharge`):
    /// `Weapon.DepthCharge = {Radius}` on eight shipped naval weapons
    /// (UES0201 `Radius = 9`, corpus range 5-13 ogrids). The in-flight shot
    /// carries a TORPEDO-only divert: a hostile torpedo inside the radius is
    /// retargeted onto the charge itself (`other:SetNewTarget(self.Owner)`),
    /// never damaged — the underwater mirror of the Aeon flare above.
    /// Elmos, converted from the authored ogrids like every other range.
    sim::Fx depthChargeRadiusElmos{};

    /// Unrestricted when content states no caps, preserving synthetic and Recoil weapons.
    TargetLayerMask targetLayers = TargetLayerMask::Both;

    /// Keep Water/Sub source rows distinct for the bounded SurfacingSub mover.
    struct LayerCaps {
        TargetLayerMask targets = TargetLayerMask::None;
        bool submerged = false;
    };
    std::optional<std::array<LayerCaps, 2>> submarineSourceCaps;
    bool targetsSubmerged = true;

    /// `AboveWaterFireOnly`/`BelowWaterFireOnly`: the firer-side water gates
    /// (`C-321`). Retail's `UnitWeapon::CanFire` compares the firer's Y against
    /// the firer's OWN `Physics.Elevation` datum (default −10000 ogrids — see
    /// `UnitDef::waterGateElevationElmos`), never the waterline: `isAbove =
    /// firerY > elevation`; Above rejects `!isAbove`, Below rejects `isAbove`.
    /// A unit with no authored `Elevation` is therefore always "above" and a
    /// `BelowWaterFireOnly` weapon can never fire for it — which is why the
    /// corpus ships 16 `AboveWaterFireOnly` and zero `BelowWaterFireOnly`.
    bool aboveWaterFireOnly = false;
    bool belowWaterFireOnly = false;

    /// `AboveWaterTargetsOnly`/`BelowWaterTargetsOnly`: the target-side water
    /// gates (`C-322`). Evaluated ONLY for Seabed-layer candidates — a ground
    /// unit under water, never a submerged sub (the Sub layer) — testing the
    /// target's Y against the target's own `Physics.Elevation` datum. With the
    /// −10000 default every seabed unit reads "above", so `AboveWaterTargetsOnly`
    /// passes and `BelowWaterTargetsOnly` (unshipped anyway) can never pass.
    bool aboveWaterTargetsOnly = false;
    bool belowWaterTargetsOnly = false;

    [[nodiscard]] bool canTarget(bool airborne, bool submerged = false,
                                 std::optional<bool> sourceSubmerged = std::nullopt) const noexcept {
        const LayerCaps caps = sourceSubmerged && submarineSourceCaps
            ? (*submarineSourceCaps)[*sourceSubmerged ? 1 : 0]
            : LayerCaps{targetLayers, targetsSubmerged};
        if (submerged) return caps.submerged;
        const auto wanted = airborne ? TargetLayerMask::Air : TargetLayerMask::Surface;
        return (static_cast<std::uint8_t>(caps.targets) & static_cast<std::uint8_t>(wanted)) != 0;
    }

    /// Damage a single shot does at the point of impact.
    /// FIXED POINT (`Mag`), converted at parse time — which is the legitimate float boundary
    /// (PLAN2.md §5.1: content converts exactly once, at load, and the sim never sees the
    /// float again). `Mag` rather than `Fx` because `Damage` reaches 15,000 in the corpus and
    /// the ring damages of a commander's death blast are larger still.
    sim::Mag damage{};

    /// WHAT KIND of damage, from `DamageType` — the key into `armordefinition.lua`'s matrix
    /// (PLAN2.md §7 P10.1, `ADR-033`).
    ///
    /// Distinct values in the corpus (`02 §9.6`): `Normal` 454, `DeathExplosion` 41, `Nuke` 12,
    /// `Overcharge` 10, `Deathnuke` 4, `EMP` 2, `TacticalMissile` 1, `FireBeetleExplosion` 1,
    /// `CzarBeam` 1. Only six of the twenty valid types appear in the multiplier table at all,
    /// and `Normal` is 1.0 against every class — which is why flattening leaves 478 of the 494
    /// weapons with the bare `damage` above and no overrides.
    ///
    /// **A NAME, resolved in `sim::UnitCatalog`**, for the reason `UnitDef::armorType` gives:
    /// `weaponsFrom` takes a Lua array and nothing else, and it should keep being callable that
    /// way. Empty is read as `Normal`, which is what a blueprint stating nothing means.
    ///
    /// BAR content has no equivalent field — a Recoil weapon def states absolute damage per
    /// armour class directly — so a BAR import leaves this empty and builds the profile from
    /// its own table instead of through the matrix.
    std::string damageType;

    /// `Buffs = {{ BuffType = 'STUN', ... }}` on the weapon block
    /// (`URL0301_unit.bp:600-610`: the `RightDisintegrator`'s 6-second stun):
    /// the weapon authors a stun payload at all. Retail's `OnCreate` then runs
    /// `DisableBuff('STUN')` on its own weapon
    /// (`URL0301_script.lua:26-30`), and `EMPCharge`/`EMPChargeRemove` flip it
    /// back on/off via `ReEnableBuff`/`DisableBuff` (`weapon.lua:442-467`'s
    /// `Disabledbf` filter on the damage table). Parsed from the block; the
    /// per-unit gate lives in `core/sim/Enhancement.hpp`.
    bool stunBuffed = false;
    /// The payload's own `Duration` seconds (`Buff.lua:306-308` stuns for
    /// `buffDef.Duration or 1`). Engine-clocked like `RateOfFire` (the unit
    /// script calls `SetStunned` directly, no Lua `WaitSeconds`), so the raw
    /// authored figure, no `faWaitSeconds` bias. Zero when unbuffed.
    sim::Seconds stunDuration{};

    /// Radius over which that damage is spread, in ELMOS, converted from the ogrids
    /// the file states. Zero means a point hit: 222 of the 494 weapons state no radius
    /// at all, and one states a negative one, which is read as zero rather than as an
    /// implosion.
    sim::Fx damageRadius{};

    /// `DamageFriendly = true` on a death weapon makes its blast damage allies as well as
    /// enemies. `Unit.lua:956-966` passes this value to `DeathWeaponDamageThread`; ordinary
    /// projectile impacts retain their hostile-only policy.
    /// `FireOnDeath`: the blueprint marks the death weapon that actually fires.
    /// Corpus split across the 40 `DeathWeapon` blocks is exact — the 9 firing
    /// ones (ACUs, `UEL0001_unit.bp`) state `FireOnDeath = true`, the 31 silent
    /// ones (factories, `UAB1101_unit.bp`) state only `DummyWeapon = true`.
    bool fireOnDeath = false;
    /// `DummyWeapon`: the blueprint "instructs the engine not to create a C++
    /// weapon object" — purely script-driven (death weapons). Corpus: every
    /// factory's `DeathWeapon` states `DummyWeapon = true` (`UAB1101_unit.bp`:
    /// `Damage = 250`, `DamageRadius = 2`); the commanders' firing
    /// `DeathWeapon`s state `FireOnDeath = true` with no dummy flag
    /// (`UEL0001_unit.bp`). A dummy never detonates on the death path.
    bool dummyWeapon = false;

     bool damageFriendly = false;
    /// How far the weapon reaches, in elmos. `MinRadius` is a dead zone inside which
    /// it cannot fire — 87 weapons have one, and without it a unit walks up to an
    /// artillery piece and stands in the one place it cannot be shot from.
    sim::Fx maxRange{};
    sim::Fx minRange{};

    /// Shots per second, as authored. Converted to ticks by `reloadTicks`.
    ///
    /// NOT put through `faWaitSeconds`, and that is deliberate rather than an omission:
    /// `11 §3.6` puts `RateOfFire` on the **engine** clock (`engine/Sim/UnitWeapon.lua:150`),
    /// not through a Lua coroutine, so it carries no `WaitSeconds` bias. Correcting it would
    /// make every weapon in the game 100 ms slow.
    float rateOfFire = 0.0f;

    // A BURST, which is how a third of the armed corpus actually delivers its damage.
    //
    // `MuzzleSalvoSize` shots leave `MuzzleSalvoDelay` apart, and only then does the weapon
    // reload. Read one shot per reload instead and a burst weapon does a fraction of its real
    // damage: `11 §5` puts the error at up to 50%.
    //
    // Measured over the 568 shipped blueprints: 402 weapons state both fields, 98 state a
    // delay above zero, and 106 state a salvo size above one. The delay's values are
    // 0.05, 0.1, 0.2, 0.25, 0.3, 0.33, 0.4, 0.5, 0.6, 0.8, 1.0, 1.5, 1.8 and 2.3 seconds.

    /// How many shots one trigger-pull delivers. One for an ordinary weapon.
    ///
    /// Clamped at one rather than trusted: a stated zero would mean a weapon that fires
    /// nothing, which is a table describing something else.
    int burstSize = 1;

    /// The gap between shots WITHIN a burst — **corrected** by `faWaitSeconds`, because this
    /// one is Lua-timed (`DefaultProjectileWeapon.lua:1134`).
    ///
    /// Zero means no gap and no burst, which is what the game means too: it guards the wait
    /// with `if salvoDelay > 0` at `:1130`, so a stated zero fires every muzzle inside one tick
    /// rather than waiting a quantum. That guard is why the correction is applied at the parse
    /// site and not inside `faWaitSeconds`.
    sim::Seconds burstDelay{};
    /// The rack-salvo FX waits (`FaDuration.hpp`: Lua-timed, `faWaitSeconds`-
    /// corrected at parse like the muzzle salvo delay). `RackSalvoChargeTime`
    /// and `RackSalvoReloadTime` bracket the reload clip the batch plays
    /// (`XSL0111`: 0 and 6.6666); `RackReloadTimeout` bounds the wait
    /// (`XSL0111`: 10). Zero means unstated — the game's own zero-charge
    /// racks (377 of them state `RackSalvoChargeTime = 0`) keep no wait.
    sim::Seconds rackSalvoCharge{};
    sim::Seconds rackSalvoReload{};
    sim::Seconds rackReloadTimeout{};

    /// Whether this weapon delivers its shots as a burst rather than one at a time.
    ///
    /// BOTH fields are required. 106 weapons state a size above one while stating no delay —
    /// those fire their muzzles simultaneously (`11 §3.3`: `salvoDelay == 0` sets
    /// `numMuzzlesFiring = muzzleBoneCount`), which is a different mechanic from a burst spread
    /// over time and is not what this models.
    [[nodiscard]] bool bursts() const noexcept {
        return burstSize > 1 && burstDelay.value > 0.0f;
    }

    /// How fast a projectile leaves, in elmos per second. Zero for a weapon whose
    /// projectile is instant.
    float muzzleVelocityElmosPerSecond = 0.0f;
    /// `RUnitBlueprintWeapon.ProjectileLifetime+0x98` (`WeaponBlueprint.lua:260`):
    /// the weapon's own shot life in seconds. Nonzero wins over the
    /// projectile blueprint's `Lifetime`; zero means "use the shot's own
    /// blueprint" — the `XSB4201` SMD's simultaneous `= 3` and multiplier
    /// arm is untested retail behavior, so the stated-seconds arm lands first.
    float projectileLifetimeSeconds = 0.0f;

    /// The bone the shot leaves from — `TurretBoneMuzzle`, or the rack's first muzzle
    /// bone when no turret names one. A NAME, because the blueprint knows the name and
    /// only the MODEL knows where that bone is; the app resolves it at load.
    std::string muzzleBone;

    /// The resolved muzzle height in elmos, filled by the app from the model's skeleton
    /// (bone global offset × mesh scale). Zero means unresolved, and the sim falls back
    /// to its old constant — every unit firing from four elmos up, which is what this
    /// field exists to retire.
    sim::Fx muzzleHeight{};
    /// Presentation-only rest bone position in elmos; the simulation still uses muzzleHeight.
    std::optional<std::array<float,3>> visualMuzzleOffset;

    /// Script-driven manipulator specs (`mohodata/lua/sim/defaultweapons.lua` rack
    /// sequences). Parsed for the deferred effect host — nothing poses bones yet, since
    /// batch poses bake at upload. Bone NAMES, resolved app-side like `muzzleBone`;
    /// distances in MESH units like the slider goals that consume them (bone-local
    /// coordinates, × mesh scale at resolve — a Striker barrel sliding -2 mesh units
    /// is about an elmo, while -2 elmos would throw it across its own hull).
    std::string turretYawBone;    ///< `TurretBoneYaw`
    std::string turretPitchBone;  ///< `TurretBonePitch`
    float turretYawSpeedRadPerSecond = 0.0f;    ///< authored degrees per second
    float turretPitchSpeedRadPerSecond = 0.0f;  ///< authored degrees per second

    /// The traverse limits the aim manipulator enforces — `TurretYaw` ±
    /// `TurretYawRange`, `TurretPitch` ± `TurretPitchRange`, in degrees. These are
    /// the TURRET's own fields, distinct from `HeadingArcCenter`/`Range` (the hull
    /// arc a turreted weapon does not need). Zero range means unstated, which the
    /// mount resolver reads as "fall back to the firing arc" for yaw and ±90 for
    /// pitch rather than as a turret that cannot turn.
    float turretYawDegrees = 0.0f;
    float turretYawRangeDegrees = 0.0f;
    float turretPitchDegrees = 0.0f;
    float turretPitchRangeDegrees = 0.0f;

    /// `TurretDualManipulators`: a second barrel that elevates WITH the first —
    /// the Titan's paired arms (`ArmL`/`ArmR`). `TurretBoneDualPitch` is its
    /// trunnion, `TurretBoneDualMuzzle` its muzzle; both are posed by the same
    /// slew scalar as the primary arm.
    bool turretDualManipulators = false;
    std::string turretDualPitchBone;
    std::string turretDualMuzzleBone;

    /// Presentation-only rest bone position of the dual muzzle in elmos, resolved
    /// app-side beside `visualMuzzleOffset`. The sim reads the posed position from
    /// the turret mount it is published into.
    std::optional<std::array<float,3>> visualMuzzle2Offset;
    std::vector<WeaponRack> racks; ///< All authored launch exits, in salvo order.
    bool rackSlavedToTurret = false;
    bool rackFireTogether = false;

    /// A delayed salvo consumes one exit per beat; an instantaneous volley
    /// advances within the trigger pull (defaultweapons.lua, muzzle salvo loop).
    [[nodiscard]] std::uint8_t salvoExit(int remaining, int shot) const noexcept {
        const int ordinal = remaining > 0 ? burstSize - remaining : shot;
        return static_cast<std::uint8_t>(ordinal);
    }
    std::string recoilBone;       ///< first rack's `RackBone`
    float recoilDistanceMesh = 0.0f;  ///< as-authored `RackRecoilDistance` (negative = backward); 0 = no recoil
    float recoilReturnSpeedMeshPerSecond = 0.0f;  ///< 0 = unauthored (only 6 weapons state one)
    std::string telescopeBone;    ///< first rack's `TelescopeBone` (3 weapons)
    /// `TelescopeRecoilDistance`, nullopt when unstated — the distinction
    /// matters because Lua's `v.TelescopeRecoilDistance or bp.RackRecoilDistance`
    /// (defaultweapons.lua:283) treats an authored ZERO as truthy: it would
    /// slide the telescope 0, not the rack distance. No shipped blueprint
    /// authors 0, but the type keeps the semantics honest.
    std::optional<float> telescopeDistanceMesh;
    /// Raw authored `MuzzleChargeDelay` seconds — NOT `faWaitSeconds`-corrected.
    /// It is a `WaitSeconds` argument in the fire sequence (defaultweapons.lua:570)
    /// but the recoil-return formula consumes the authored figure verbatim
    /// (`(1/RateOfFire) - MuzzleChargeDelay`, defaultweapons.lua:62), so the
    /// spec keeps the raw number; a sim charge phase would want the corrected one.
    float muzzleChargeDelaySeconds = 0.0f;
    /// First rack's `HideMuzzle` (retail `Blueprint.md`: "the muzzle bones will
    /// be hidden when fired and turned back on before muzzle recharge and
    /// during idle. Useful for weapons that show the projectile in the art
    /// then fire it off. (Mobile missile launchers)"). False when unstated.
    bool hideMuzzle = false;
    std::string animationReload;  ///< `AnimationReload` .sca path (2 weapons)
    std::string animationCharge;  ///< `AnimationCharge` .sca path (none shipped; the field exists)
    std::string weaponUnpackAnimation;  ///< 17 weapons
    float weaponUnpackAnimationRate = 1.0f;  ///< Lua's `or 1` default
    int weaponUnpackAnimatorPrecedence = 0;

    /// A BEAM: damage arrives the instant the weapon fires, nothing flies. From
    /// `BeamLifetime` (a pulse that exists for a fraction of a second) or `ContinuousBeam`
    /// — either way the corpus's beam weapons never spawn a projectile, and modelling them
    /// as fast bullets both misses (the sim would integrate a flight) and reads wrong (a
    /// laser is a LINE). One pulse per trigger-pull at the weapon's own rate of fire.
    bool beam = false;
    sim::Fx beamVisualLifetime{}; ///< authored seconds; presentation only

    // A TWO-RING BLAST, for the weapons that state one instead of a plain damage figure.
    //
    // Five of the 494 do, and they are the ones that matter most: the four commanders' death
    // explosions, which state `NukeInnerRingDamage = 45000` over 30 ogrids and 5000 over 40
    // rather than `Damage` at all. Read only `Damage` and an ACU detonates for nothing — and
    // an ACU detonating for 45000 over 240 elmos, enough to take any other commander with
    // it, is the single most characteristic event in the game.
    //
    // Held as two rings rather than flattened into one radius and one number because they
    // are genuinely two: a near-total kill zone and a wide fringe, and averaging them would
    // both spare what should die and spread damage where the game puts none.
    sim::Mag innerRingDamage{};
    sim::Fx innerRingRadius{};
    sim::Mag outerRingDamage{};
    sim::Fx outerRingRadius{};

    /// Whether this weapon does its damage in rings rather than as a single blast.
    [[nodiscard]] bool hasRings() const noexcept {
        return innerRingDamage > sim::Mag{} || outerRingDamage > sim::Mag{};
    }

    /// `SlavedToBody` (C-092): the weapon aims with the hull even though it is
    /// not turreted — retail scores its candidates by aim-direction like a
    /// turret's, least slew first. `SlavedToBodyArcRange` is the same arc the
    /// `HeadingArcRange` pair already carries, so it folds into those fields.
    bool slavedToBody = false;

    /// `TargetCheckInterval` in authored seconds (C-424): how long a weapon
    /// that found NOTHING waits before scanning again. Retail's reschedule is
    /// `max(1, round(interval x ticksPerSecond))` ticks after a failed acquire
    /// (`0x006B3AF0`, `frndint`) and one tick after a successful one — the
    /// catalog holds the converted figure (`WeaponRates::targetCheckTicks`).
    float targetCheckIntervalSeconds = 0.0f;

    /// The firing arc, in DEGREES, and its centre — retail's `HeadingArcCenter`/`Range`.
    ///
    /// `arcRangeDegrees >= 180` means unrestricted, and the engine skips the test entirely in
    /// that case rather than comparing against a half-turn (`C-167`); 180 is also the schema's
    /// documented default, so a weapon stating nothing is unrestricted. The value is a HALF
    /// angle either side of the centre.
    float arcCentreDegrees = 0.0f;
    float arcRangeDegrees = 180.0f;

    /// Loader-derived binary radians used by the fixed-point simulation. Keeping the authored
    /// degrees above makes blueprint inspection intelligible without letting float math leak
    /// into targeting every tick.
    Brad arcCentreBrads{};
    std::int32_t arcRangeBrads = kHalfTurnBrads;

    /// The largest height difference the weapon can reach across, in elmos.
    ///
    /// Retail folds this into the same "cannot reach" class as being out of range, so a
    /// weapon that cannot elevate treats a target above it as unreachable rather than as
    /// merely distant (`C-167`). Zero means unlimited: no shipped weapon states 0, and a
    /// literal zero would make every weapon unable to shoot anything not exactly level.
    sim::Fx maxHeightDifference{};

    /// What this weapon prefers to shoot, most-wanted first — retail's `TargetPriorities`.
    ///
    /// **An EMPTY list means acquire NOTHING**, not "anything" (`C-156`). That is verified
    /// against all 494 shipped weapons: the 157 without the key are every one of them on a
    /// path that does not use priority acquisition — death weapons, anti-projectile, manual
    /// fire, explicit-order missiles. So the restrictive reading is safe only because those
    /// paths exist, and a weapon that reaches here with no priorities genuinely stays silent.
    ///
    /// The INDEX is the rank and it sorts lexicographically ahead of the score (`C-157`): a
    /// row-0 match beats a row-1 match however far away it is. That is the one term of
    /// retail's ordering that is a true sort key rather than a score adjustment.
    /// Spelled out rather than using `CategoryExpression`, because that alias lives in
    /// `BuildTree.hpp`, which needs `UnitDef`, which includes this file. The type is
    /// identical — `vector<vector<string>>`, outer index the priority rank, inner a term
    /// whose tags are ANDed — and `matchesExpression` accepts it directly.
    std::vector<std::vector<std::string>> targetPriorities;

    /// Category expressions that constrain automatic acquisition: `OnlyAllow` admits a
    /// candidate only when it matches, while `OnlyDisallow` rejects a matching candidate.
    ///
    /// These remain optional so an absent field differs from a present empty expression:
    /// `matchesExpression` deliberately matches neither. They are spelled out instead of using
    /// `CategoryTerm`, for the same include-cycle reason as `targetPriorities`; each is the
    /// identical `vector<string>` shape, with all tags ANDed.
    std::optional<std::vector<std::string>> targetRestrictOnlyAllow;
    std::optional<std::vector<std::string>> targetRestrictOnlyDisallow;

    /// `AutoInitiateAttackCommand` (`C-493`, `blueprint_layout.tsv:219`,
    /// `weapon+0x48` + `0x4c`): when set, an idle unit issues an attack order
    /// against an acquired target (the Lua `_AimOnTarget` path in
    /// `UnitWeapon.lua:42`). For automatic acquisition it gates the
    /// reach-class score penalty at `0x005de95c`-`0x005de988`: with the flag
    /// set the penalty is skipped and candidates compare on raw scores.
    bool autoInitiateAttackCommand = false;

    /// Whether the weapon has a turret. A turreted weapon may fire without the hull
    /// turning; 284 of the 399 that say so are turreted.
    bool turreted = false;

    /// How far off the aim may be and still fire, in BINARY RADIANS (a full turn is
    /// 65,536). 457 weapons state one, and 279 of those say 2 degrees — a tight cone.
    ///
    /// This is what stops an unturreted weapon shooting sideways: with no turret the hull's
    /// own facing IS the aim, so the unit has to be pointing at what it shoots. A weapon that
    /// states none gets a generous default rather than zero, since zero would be a weapon
    /// that can never fire at all. Converted once at load by
    /// `firingToleranceBradsFromDegrees`, because the tick has no business running float math
    /// per shot to re-derive a number that never changes.
    std::int32_t firingToleranceBrads = kDefaultFiringToleranceBrads;

    /// `ManualFire = true`: the game fires this only on an explicit order — the
    /// commander's 12000-damage OverCharge is the reason the flag exists. The order
    /// exists now: `CommandKind::Overcharge`, one shot per click, gated on the energy
    /// below. 12 of the 494 state it.
    bool manualFire = false;

    /// `EnergyRequired`: what one manual shot costs, drained from the army's store the
    /// tick it fires — 5000 for every faction's OverCharge. Zero for the ordinary guns,
    /// whose blueprint states the field only on charged weapons.
    sim::Mag energyRequired{};

    /// `EnabledByEnhancement = '...'`: the weapon belongs to an upgrade the unit does
    /// not have until built. Enhancements do not exist in this engine, so neither does
    /// the weapon — the commander's TacMissile states a 2048-elmo range, and reading it
    /// as a gun had the commander sniping whole tank columns from a fifth of the map
    /// away before anything reached it.
    bool enabledByEnhancement = false;

    /// Whether this weapon automatically fires at units, ignoring the
    /// enhancement gate. The gate is per-UNIT — an installed enhancement
    /// enables it — so unit-context callers must pair this with
    /// `weaponEnabledForUnit` (`core/sim/Enhancement.hpp`); def-level callers
    /// (panels, capability probes) keep `fires()`.
    [[nodiscard]] bool firesIgnoringEnhancement() const noexcept {
        return role != WeaponRole::Death && !manualFire
            && maxRange > sim::Fx{} && rateOfFire > 0.0f && damage > sim::Mag{};
    }

    /// Whether this weapon automatically fires at units.
    ///
    /// The `Death` exclusion is the load-bearing one; manual and enhancement-gated
    /// weapons wait for orders and upgrades that never come here. A weapon with no
    /// range or no rate of fire is also excluded: both are things a gun must have, and
    /// a "weapon" lacking them is a table describing something else.
    [[nodiscard]] bool fires() const noexcept {
        return firesIgnoringEnhancement() && !enabledByEnhancement
            && !targetsProjectiles;
    }

    /// Whether this weapon automatically fires at projectiles rather than units.
    [[nodiscard]] bool firesAtProjectiles() const noexcept {
        return firesIgnoringEnhancement() && !enabledByEnhancement
            && targetsProjectiles;
    }

    /// `manuallyFired`/`siloLaunched` without the enhancement gate — same
    /// per-unit caveat as `firesIgnoringEnhancement`.
    [[nodiscard]] bool manuallyFiredIgnoringEnhancement() const noexcept {
        return role != WeaponRole::Death && manualFire
            && maxRange > sim::Fx{} && damage > sim::Mag{};
    }

    /// Whether this weapon does any damage at all, by either scheme. What a death explosion
    /// is asked, since a death explosion has no range and no rate of fire to have.
    [[nodiscard]] bool harmful() const noexcept {
        return damage > sim::Mag{} || hasRings();
    }

    /// Whether this is a weapon an explicit order fires — OverCharge, in practice.
    ///
    /// `fires()`'s deliberate complement: manual, NOT enhancement-gated (the commander's
    /// TacMissile is both flags at once and belongs to an upgrade that does not exist
    /// here), and otherwise a real gun by the same tests.
    [[nodiscard]] bool manuallyFired() const noexcept {
        return manuallyFiredIgnoringEnhancement() && !enabledByEnhancement;
    }

    [[nodiscard]] bool siloLaunchedIgnoringEnhancement() const noexcept {
        return role != WeaponRole::Death && manualFire
            && maxRange > sim::Fx{} && harmful() && countedProjectile
            && !targetsProjectiles;
    }

    /// Whether this weapon is a silo's round: a counted projectile an explicit order
    /// launches — `CommandKind::MissileLaunch`. The tactical and strategic silos are the
    /// corpus's shape (`RULEUCC_Tactical`/`RULEUCC_Nuke`); an interceptor is counted too
    /// but fires AT missiles on its own acquisition, so `targetsProjectiles` keeps it out
    /// of the launch order's reach. `harmful()` rather than `damage > 0`: a nuke's
    /// authored `Damage` is 0 — its warhead is `NukeInner/OuterRingDamage` — and a
    /// damage-only test would refuse every strategic silo in the corpus.
    [[nodiscard]] bool siloLaunched() const noexcept {
        return siloLaunchedIgnoringEnhancement() && !enabledByEnhancement;
    }


    /// Ticks between shots at a given rate, never less than one.
    ///
    /// The rate is a PARAMETER. `rateOfFire` is authored in shots per second, which is a fact
    /// about the weapon; how many ticks that is depends on the clock, which is a fact about
    /// the sim (PLAN2.md §5.1). This function was already the correct shape — the plan cites
    /// it as the pattern to generalise — it just used to read the rate from a constant.
    ///
    /// The game quantises this the same way and for the same reason: a sim with a tick
    /// cannot fire between two of them, so a rate faster than the tick rate becomes one
    /// shot per tick rather than a fractional shot. At 10 Hz the fastest weapon in the
    /// corpus (10 shots/second) is exactly one shot per tick, which is presumably why
    /// that is the fastest weapon in the corpus.
    [[nodiscard]] int reloadTicks(sim::TickRate rate = sim::TickRate{}) const noexcept;

    /// `TrackingRadius` is the dimensionless multiplier a point-defence weapon applies to its
    /// projectile acquisition reach. It is fixed-point at the content boundary; only projectile
    /// selection may use it, while every unit-targeting path keeps `maxRange`.
    sim::Fx trackingRadius = sim::Fx::fromInt(1);

    /// `NeedToComputeBombDrop` (`C-224`, weapon element `+0x140`): this weapon
    /// releases against the *release point* — target position led by the
    /// firer's `Air.PredictAheadForBombDrop` seconds — rather than inside the
    /// ordinary range/arc envelope. 12 blueprints state it, all bombers.
    bool needToComputeBombDrop = false;

    /// `BombDropThreshold` in elmos (weapon element `+0x144`): how close to the
    /// release point the aircraft must be before the bomb leaves. Ogrids in the
    /// file like every radius; authored values run 1.5–4.
    sim::Fx bombDropThreshold{};
};

/// Reads a blueprint's `Weapon` array — a Lua array, so its entries are positional.
/// Empty for the 321 units that carry none.
[[nodiscard]] std::vector<Weapon> weaponsFrom(const lua::Value& weaponArray,
                                               bool airborneSource = false);

} // namespace rm::unitdef
