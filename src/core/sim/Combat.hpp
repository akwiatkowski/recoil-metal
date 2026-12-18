#pragma once

#include "core/map/HeightField.hpp"
#include "core/sim/Economy.hpp"
#include "core/sim/Events.hpp"
#include "core/sim/FeatureStore.hpp"
#include "core/sim/Army.hpp"
#include "core/sim/Health.hpp"
#include "core/sim/Intel.hpp"
#include "core/sim/TickRate.hpp"
#include "core/sim/UnitCatalog.hpp"
#include "core/sim/UnitStore.hpp"
#include "core/sim/Movement.hpp"
#include "core/sim/RandomStream.hpp"
#include "core/unit/UnitDef.hpp"

#include <array>
#include <optional>
#include <cstddef>
#include <span>
#include <vector>

namespace rm::sim {

/// The fixed-point portion of a map where automatic target acquisition is allowed.
///
/// The rectangle is match configuration, not mutable simulation state: a caller supplies it
/// once for a scenario, while a null pointer keeps unrestricted scenes unchanged.
struct PlayableRect {
    Fx minX{};
    Fx maxX{};
    Fx minZ{};
    Fx maxZ{};

    [[nodiscard]] bool contains(std::array<Fx, 3> position) const noexcept {
        return position[0] >= minX && position[0] <= maxX && position[2] >= minZ
               && position[2] <= maxZ;
    }
};

// The first thing in this engine that can take something away.
//
// Everything here is grid- and vector arithmetic on the fixed tick, so it lives in
// core/ with the rest of the sim and is tested rather than watched. What it gets wrong
// is invisible in the good case: a blast whose reach is slightly wrong still kills
// things, just not the right ones, and a reload measured in the wrong unit reads as a
// balance complaint rather than as a bug.
//
// Read as the specification, cited rather than guessed at:
// `mohodata/lua/sim/defaultweapons.lua` for the firing cycle, `lua/sim/Unit.lua` for
// what damage does when it arrives.

// A unit is named by its handle now, not by where it is drawn. `UnitId` comes from
// IdPool.hpp; `UnitRef{batch, instance}` used to live here and named a draw call and a slot
// in its instance buffer, which is what PLAN2.md §1.1 called out as the root problem.

/// One shot in flight.
struct Projectile {
    std::array<Fx, 3> position{};

    /// Elmos PER TICK, not per second (§5.1). The advance pass adds it straight to the
    /// position with no scaling, which is what "per tick" buys.
    std::array<Fx, 3> velocity{};

    /// The whole damage table, not one number (PLAN2.md §7 P10.1, `ADR-033`).
    ///
    /// CARRIED ON THE SHOT rather than looked up at impact, which is also what Recoil does — its
    /// projectiles hold a `DamageArray` by value. The alternative was a `(UnitTypeIndex, slot)`
    /// pair pointing back at the catalog, and it is smaller; it was rejected because a shot
    /// outlives its shooter routinely (a duel where both sides die on the same tick is ordinary),
    /// and a shot whose damage depends on a still-resolvable owner is a shot that changes value
    /// when the owner dies.
    ///
    /// It costs 72 bytes against the previous 8. Still fixed-size and trivially copyable, which
    /// is the property that matters: the state hash walks this.
    unitdef::DamageProfile damage{};
    Fx damageRadiusElmos{};
    unitdef::TargetLayerMask targetLayers = unitdef::TargetLayerMask::Both;

    /// WHICH UNIT fired it, for the `UnitDamaged`/`UnitDestroyed` events a hit produces
    /// (§7 P6.1). May be stale by the time the shot lands — a duel where both sides die on the
    /// same tick is ordinary — so it is a name for the shooter rather than a way back to one.
    UnitId firedBy{};
    UnitId guidanceTarget{};
    std::int32_t turnPerTick = 0;
    /// Ticks until the shot stops tracking (`C-088`): retail's
    /// `RedirectingState.Main` calls `other:TrackTarget(false)` once the
    /// `WaitSeconds(1 / RedirectRateOfFire)` wait ends, so a returned missile
    /// steers home for exactly one rate cycle and then coasts straight.
    /// Zero means no expiry pending — the ordinary case — so launch-time
    /// shots and ordinary tracking missiles keep their behavior.
    int trackTicksRemaining = 0;
    Fx accelerationPerTickSquared{};
    Fx maxSpeedPerTick{};

    /// Who fired it, so a shot cannot kill its own side — checked at impact rather than
    /// at launch, because a unit may change hands between the two.
    int firedByArmy = kNoArmy;

    /// A point-defence shot. It contacts hostile projectiles rather than unit collision bodies.
    bool interceptor = false;

    /// `C-204`'s water pair, copied from the projectile blueprint at launch.
    /// `stayUnderwater` clamps position Y to just under the waterline while the
    /// shot is in the water — position only, never velocity — which is what
    /// makes an ordinary projectile a torpedo (retail has no torpedo class).
    /// `destroyOnWater` kills the shot outright on a tick it is in the water:
    /// no impact, no damage — most surface ordnance dies at the waterline.
    bool stayUnderwater = false;
    bool destroyOnWater = false;
    /// Whether the shot was in the water at the START of this tick — retail's
    /// `proj+0x334`, recomputed each `MotionTick` from the pre-integration
    /// position (`0x6a26d9`). Both water keys read it, so a shot crossing the
    /// surface this tick answers next tick, not this one.
    bool inWater = false;
    /// A smart-charge depth charge (`defaultantiprojectile.lua:DepthCharge`,
    /// `C-204`): the in-flight shot's TORPEDO divert radius, copied from the
    /// firing weapon's authored `DepthCharge.Radius` at launch. Zero means the
    /// weapon states none — the ordinary case — so most shots keep the byte
    /// stream they were blessed with (see StateHash/SaveState handling).
    Fx depthChargeRadiusElmos{};

    /// `C-171`'s weave, copied from the projectile blueprint at launch:
    /// `zigZagAmplitudeElmos` is `MaxZigZag` — how far the shot weaves off its
    /// course line — and `zigZagPeriodTicks` is `ZigZagFrequency` in ticks.
    /// `zigZagNextRoll` counts down to the next direction re-roll; the three
    /// offsets are the current roll's uniform draws in [-1, 1].
    Fx zigZagAmplitudeElmos{};
    int zigZagPeriodTicks = 0;
    int zigZagNextRoll = 0;
    Fx zigZagOffsetX{};
    Fx zigZagOffsetY{};
    Fx zigZagOffsetZ{};
    /// The weave displacement already folded into `position` — subtracted
    /// before each tick's new displacement so the oscillation returns the
    /// shot to its course at every roll boundary rather than random-walking.
    std::array<Fx, 3> zigZagApplied{};

    /// `C-088`'s friendly-fire channel: the Cybran redirect flips the shot's
    /// `CollideFriendly`/`DamageFriendly`/`DamageSelf` when it sends a missile
    /// home, so a returned missile can hit — and kill — its own launcher and
    /// side. Flares never set it: they divert without damaging.
    bool friendlyFire = false;

    /// The weapon blueprint's authored `DamageFriendly` (`weapon.lua`
    /// `GetDamageTable`, defaulting to true when the blueprint states nothing).
    /// SPLASH-only: the area blast admits the shooter's side, while the
    /// point-hit sweep keeps its hostile-only gate. The redirect's
    /// `friendlyFire` flip covers `CollideFriendly` AND `DamageSelf` too —
    /// this bit never steers a direct hit onto an ally nor kills the shooter.
    bool splashFriendly = false;

    /// Where the shot was aimed at launch — the taper's `dist` for a shot
    /// with no live `guidanceTarget` (C-171: `min(1, dist/maxZigZag)`).
    std::array<Fx, 3> aimPoint{};

    /// Whether it arcs. A flat shot travels in a straight line; an arced one is pulled
    /// down by gravity, which is what makes it clear a hill.
    unitdef::BallisticArc arc = unitdef::BallisticArc::None;

    /// Ticks before it gives up and expires.
    ///
    /// A projectile that misses must not live forever: nothing here despawns on leaving
    /// the map, and an accumulating list of shots that will never land is a leak with a
    /// frame-rate symptom.
    int ticksRemaining = 0;

    /// Contact detected last tick and delivered at the start of this one (`C-173`).
    /// `Invalid` means the projectile is still flying. A targetless timeout uses Air or
    /// Underwater; Terrain and the Unit variants retain where ordinary collision ended.
    ImpactType pendingImpact = ImpactType::Invalid;

    /// The authored damage pool from the projectile blueprint's `Defense.MaxHealth`
    /// (`C-087`: tacticals 1-3, nukes 25). Zero means the blueprint states none and the
    /// shot dies to any damage — the interceptor's own case. Set from the shooter's
    /// resolved traits at launch, so a shot whose shooter died keeps its pool.
    Mag maxHealth{};

    /// Remaining health. Interception damages rather than force-destroys: the struck
    /// shot dies only when this reaches zero.
    Mag health{};

    /// The shot's own authored categories, from its projectile blueprint (`C-088`:
    /// tactical missiles carry TACTICAL/MISSILE, nukes STRATEGIC/MISSILE). Point-defence
    /// target restrictions evaluate against these, which is what stops a TMD from
    /// wasting an interceptor on a tank shell — ordinary shots resolve no blueprint and
    /// carry none. Sorted, like every other category list in this engine.
    std::vector<std::string> categories{};

    /// `C-169` (`Projectile.lua:107-123`, `OnCollisionCheck`): the interceptor's own
    /// projectile-blueprint `DoNotCollideList` — categories it never intercepts.
    /// The depth charge (`AANDepthCharge01_proj.bp`) authors `{'TORPEDO'}`, so a
    /// charge never intercepts a torpedo. Copied at launch like `categories`;
    /// empty means no refusal. Sorted, like every other category list here.
    std::vector<std::string> doNotCollide{};

    /// The body recorded by a pending unit impact. Generational so a retired slot reused before
    /// delivery cannot redirect the damage to its new occupant.
    UnitId impactTarget{};

    /// Cosmetic source identity; never affects simulation or state hashes.
    std::string visualId;
    /// Where the shot left the muzzle, so a ribbon trail can start there rather than one
    /// tick downrange. Presentation only.
    std::array<Fx, 3> visualOrigin{};
    /// Trail attachment when several weapons share the same projectile definition.
    int visualWeaponIndex = -1;
    std::uint8_t visualMuzzleIndex = 0; ///< Exit at launch, before the next barrel takes over.
    /// Presentation identity, assigned by ProjectileTrails the first time it sees the shot
    /// and never by the sim. Zero until then. The projectile list compacts on impact, so an
    /// index cannot name a shot across ticks; this can.
    std::uint32_t visualSerial = 0;

    /// `C-095`: the target projectile's authored `DesiredShooterCap` — how many
    /// shooters may engage it at once. Copied at launch like `maxHealth`; zero
    /// means uncapped. Point-defence acquisition skips a capped target already
    /// engaged by that many in-flight interceptors.
    int desiredShooterCap = 0;

    /// `C-169` (`Projectile.lua:101-105`, `OnCollisionCheck`): a shot whose
    /// projectile blueprint sets `Physics.HitAssignedTarget` collides only
    /// with its own tracking target — any other projectile on the segment is
    /// not struck. Four shipped interceptor blueprints author it (e.g.
    /// `TIMMissileIntercerptor01_proj.bp`).
    bool hitAssignedTarget = false;

    /// `C-172`: `Physics.UseGravity` — the shot takes the ballistic
    /// acceleration even with no arc, and only while it is not tracking.
    bool useGravity = false;

    /// `C-262`: a ringed warhead's two bands, resolved at launch like `damage`.
    /// Non-harmful profiles mean a plain blast. The Lua controllers' swept
    /// `DamageRing` bands net out to nested discs — each band applies the
    /// ring's full damage once — so the impact resolves as two disc calls.
    unitdef::DamageProfile innerRing{};
    unitdef::DamageProfile outerRing{};
    Fx innerRingRadiusElmos{};
    Fx outerRingRadiusElmos{};

    /// `C-095`: the shot's launch serial — `(tick << 32) | push index`, unique
    /// among live shots — and, for an interceptor, the index+serial of the
    /// projectile it was fired at. The pair is what `DesiredShooterCap`
    /// engagement counting survives list compaction with: a shifted index
    /// fails the serial check instead of pointing at the wrong shot.
    std::uint64_t serial = 0;
    std::size_t interceptTargetIndex = 0;
    std::uint64_t interceptTargetSerial = 0;
};

/// Gravity applied to an arced shot, in elmos per second squared.
///
/// Supreme Commander's own, and stated rather than derived: the engine uses 4.9 ogrids
/// per second squared for its ballistics, which is Earth's 9.8 halved — a game constant
/// dressed as a physical one. Converted to elmos here like everything else.
/// Authored per second squared. `constexpr float` is allowed in the sim precisely because a
/// constant cannot vary between platforms — see `tools/check_no_sim_floats.sh`, which bans
/// float variables, parameters and returns but not authored constants. Converted through the
/// tick rate at the point of use.
inline constexpr float kProjectileGravityElmosPerSecond2 = 4.9f * 8.0f;

/// How far above a unit's own position its muzzle sits, in elmos.
///
/// A unit's position is at its FEET — that is what the terrain-hugging code puts there —
/// and a gun is not. Without this a flat shot fired across flat ground starts at exactly
/// ground height and detonates on the tick it is fired, at the muzzle, which reads as a
/// weapon that does no damage rather than as a missing offset.
///
/// Four elmos is half a heightmap square, about right for the corpus: a medium tank's
/// collision box is 0.55 ogrids tall, or 4.4 elmos. A per-unit muzzle bone would be
/// better and is what the blueprints' `RackBones` are for; that waits for turret aiming.
inline constexpr Fx kMuzzleHeight = Fx::fromInt(4);

/// How long a shot may live before it expires unspent — AS A DURATION.
///
/// Long enough that the slowest projectile in the corpus (a muzzle velocity of a few ogrids
/// per second) crosses its own maximum range, and short enough that a missed shot is
/// forgotten within a plausible engagement.
///
/// This was `kProjectileLifetimeTicks = 300`, with "thirty seconds at 10 Hz" in a comment —
/// the constant PLAN2 §5.1 names first. At 20 Hz it would silently have become a
/// fifteen-second lifetime: nothing fails, no test goes red, the balance just changes.
/// Converted through a `TickRate` at launch, thirty seconds is thirty seconds.
inline constexpr Seconds kProjectileLifetime = Seconds{30.0f};

/// The distance from `from` to `to`, ignoring height.
///
/// Ground distance, because a weapon's range is a footprint on the map rather than a
/// sphere: a unit on a cliff is not out of range of the one below it, and using the
/// 3-D distance would make high ground a stealth field.
[[nodiscard]] Fx groundDistanceElmos(std::array<Fx, 3> from, std::array<Fx, 3> to) noexcept;

/// A transform's position as a triple, for the geometry functions that take one.
///
/// A free function rather than a member of `Transform`, because a position is what several
/// things have — a shot, a construction site, a waypoint — and only one of them has a facing.
[[nodiscard]] std::array<Fx, 3> positionOf(const Transform& transform) noexcept;

// `CombatGroup` used to live here: one batch's spans plus the one def its whole batch
// shared. That sharing is the only reason the passes below were ever per-batch — move the def
// behind a per-unit type (`UnitCatalog`) and the group has nothing left to be. The passes take
// the store and loop once over slots (PLAN2.md §7 P1.4).
/// The nearest unit `shooter` may shoot, or nothing.
///
/// NEAREST rather than weakest or most dangerous: a target priority list is a game
/// design decision and this milestone does not make one. Ties break on the lower batch
/// then the lower instance, so the same scene always picks the same target and a
/// screenshot proves something twice.
///
/// Excludes the shooter itself, its allies, anything already dead, and anything a
/// defeated army owns (see `hostile`). Range is checked against the WEAPON, so a unit
/// with a long gun and a short one may find a target for the first and not the second.
/// `heading` is the shooter's hull heading, used only for the weapon's automatic firing-arc
/// reach class. A geometry-only caller with no unit transform omits it and therefore does not
/// claim a made-up facing or apply an arc test.
/// When `playableRect` is supplied, candidates outside it are rejected before target
/// restrictions and ranking; explicit Attack orders use a separate path and do not consult it.
///
/// AND ANYTHING THE SHOOTER'S SIDE CANNOT SEE (ADR-037). Until intel existed this pass
/// picked from the whole store filtered by hostility and range, so every unit in the match
/// shot at things across the map it had no way of knowing were there. `intel` may be null,
/// which restores exactly that behaviour and is what a scene with no fog of war gets.
///
/// SIGHT, RADAR, OR SONAR. A radar or sonar contact acquires its real live UnitId but, until visually
/// identified, competes at the worst priority row; `fireWeapons` turns its projectile point of aim
/// into the deterministic blip — the same estimate the shot will use, so aim and fire cannot
/// disagree about where the contact is. `tick`/`rate` drive the blip's drift; the default is
/// the tick-0 blip, deterministic but not yet wandering.
[[nodiscard]] std::array<Fx, 3> automaticTrackPosition(
    UnitId target, int fromArmy, const UnitStore& store, const UnitCatalog& catalog,
    std::span<const Army> armies, const Intel* intel = nullptr, TickIndex tick = 0,
    TickRate rate = TickRate{}) noexcept;
/// A radar-only contact competes at its deterministic blip position (`radarBlipPosition`),
/// not at truth: acquisition inherits the same uncertainty the muzzle already aims with.
///
/// Retail's `IsTargetExempt` (C-157, reject step 11 of `FindBestEnemy`): a candidate that an
/// own-side engineer is reclaiming or capturing can neither become nor remain the incumbent
/// — "do not shoot what my own side is taking apart." Derived per tick from the active
/// `ReclaimUnit`/`Capture` queue heads (`collectUnitWorkClaims`/`collectCaptureClaims`),
/// never saved. Every automatic-acquisition pass — aim, fire, guard, attack-move —
/// reads the same per-tick claims.
struct WorkClaim {
    UnitIndex target = 0;
    int workerArmy = kNoArmy;
};

/// A radar-only contact competes at its deterministic blip position (`radarBlipPosition`),
/// not at truth: acquisition inherits the same uncertainty the muzzle already aims with.
/// Identity and ordering are untouched — the winner is still a UnitId, rows still beat
/// distance, and ties still keep the first minimum. `tick`/`rate` drive the blip's drift;
/// callers without a clock get the tick-0 blip, which is deterministic but does not wander.
[[nodiscard]] std::optional<UnitId> nearestTarget(std::array<Fx, 3> from, int fromArmy,
                                                  UnitIndex shooter,
                                                  const unitdef::Weapon& weapon,
                                                   const UnitStore& store,
                                                   std::span<const Army> armies,
                                                    const Intel* intel = nullptr,
                                                    const UnitCatalog* catalog = nullptr,
                                                    std::optional<Brad> heading = std::nullopt,
                                                    std::optional<UnitId> incumbent = std::nullopt,
                                                    const PlayableRect* playableRect = nullptr,
                                                    std::span<const WorkClaim> claims = {},
                                                    std::optional<bool> sourceSubmerged = std::nullopt,
                                                    TickIndex tick = 0,
                                                    TickRate rate = TickRate{},
                                                    TargetFocus focus = TargetFocus::Default,
                                                    /// `C-092`: the bearing the weapon is
                                                    /// currently aimed along — hull heading
                                                    /// plus turret slew for a mounted gun.
                                                    /// Turreted/`SlavedToBody` weapons score
                                                    /// candidates by least slew, not distance.
                                                    std::optional<Brad> aimBearing = std::nullopt);

/// The bearing from `from` to `to`, in radians, measured the way a unit's yaw is.
///
/// `atan2(dx, dz)`, NOT `atan2(dz, dx)`: yaw here is measured from +Z toward +X because that
/// is what the vertex shader does with it (AGENT.md). Swapping the arguments compiles, runs,
/// and points every turret ninety degrees off.
[[nodiscard]] Brad bearingTo(std::array<Fx, 3> from, std::array<Fx, 3> to) noexcept;

/// The smaller angle between two headings, in radians. Always 0..pi.
/// The shortest way round, as a MAGNITUDE in binary radians. Unsigned because every caller
/// wants "how far off", not "which way": the sign is what `shortestTurn` in Movement.cpp is
/// for.
[[nodiscard]] std::uint32_t headingError(Brad from, Brad to) noexcept;

/// Whether a weapon on a unit facing `yaw` may fire at something on `bearing`.
///
/// A TURRETED weapon always may: it aims independently of the hull, and 284 of the 399
/// weapons that say either way are turreted. This engine does not animate turrets, so
/// pretending otherwise would leave two thirds of the corpus unable to shoot.
///
/// An UNTURRETED one may only when the hull is pointing at the target, within the weapon's
/// own `FiringTolerance`. That is the fix for a tank shooting sideways out of its hull.
[[nodiscard]] bool canFireAt(const unitdef::Weapon& weapon, Brad yaw, Brad bearing) noexcept;

/// Turns idle units toward what they would shoot, at their own turn rate.
///
/// Only units that are NOT moving, and only those whose weapons need the hull pointed —
/// a turreted unit has no reason to turn and a moving one is already being turned by its
/// order. Without this an unturreted unit that happens to stop facing the wrong way can
/// never fire at all, so the facing gate above would read as a weapon that does not work.
///
/// Writes to the instances' yaw, which is why the groups are mutable here and const in
/// `fireWeapons`.
/// `intel` gates what may be aimed at, exactly as it gates what may be shot — a hull
/// swinging round to face something its side cannot see would give the position away.
/// `projectiles` lets unturreted point defence bring its hull to the hostile shot it will
/// intercept; callers without a projectile world simply have none to aim at.
std::size_t aimAtTargets(UnitStore& store, const UnitCatalog& catalog,
                           std::span<const Army> armies, const Intel* intel = nullptr,
                           const std::vector<Projectile>* projectiles = nullptr,
                           const PlayableRect* playableRect = nullptr, TickIndex tick = 0,
                           TickRate rate = TickRate{}, std::span<const WorkClaim> claims = {},
                           std::span<const SiloAmmo> siloAmmo = {});

/// Advances reloads, picks targets, and appends the shots fired this tick.
///
/// Returns how many shots were fired, which is what a caller reports and a test asserts
/// without reaching into the projectile list.
///
/// Firing IS gated on facing now, but only for the weapons that need it — see `canFireAt`.
/// A mounted turret slews its own `MoveState::turretYaw`/`turretPitch` toward the target at
/// the authored rates and holds fire until the ring is on it; a turreted weapon with no
/// resolved mount keeps the old answer — the hull needn't face — and an unturreted one has
/// to be pointed at its target, which is what stops a tank firing out of its side armour.
/// The rate is passed rather than read from a constant, because the shot it creates carries
/// a lifetime in ticks and that number is only meaningful against a rate (§5.1).
std::size_t fireWeapons(UnitStore& store, const UnitCatalog& catalog,
                         std::span<const Army> armies,
                           std::vector<Projectile>& projectiles, TickRate rate,
                           EventQueue* events = nullptr, const Intel* intel = nullptr,
                           const PlayableRect* playableRect = nullptr, TickIndex tick = 0,
                           std::span<SiloAmmo> siloAmmo = {}, FeatureStore* features = nullptr,
                           std::span<const WorkClaim> claims = {},
                           std::span<const AdjacencyEffects> adjacency = {});

/// Fires every held OVERCHARGE whose moment has come: target alive, in the manual
/// weapon's range, reload ready, and the army's stored energy covering the shot's
/// `EnergyRequired` — drained the tick it fires, which is the mechanic (the blueprint's
/// 5000 against a store the player watches). One shot retires the order by FORGETTING
/// ITS TARGET on the head command, which `advanceOrders` then completes like any
/// arrival — one click, one shot, whether or not the target survives it.
///
/// A short energy bar HOLDS rather than fails: the unit stands at range until the store
/// fills, which is what the game's own queued overcharge does. Returns shots fired.
/// No facing gate: every ManualFire weapon in the corpus is turreted, and turrets aim
/// independently here (`fireWeapons`' rule, applied to the same hardware).
std::size_t fireOvercharge(UnitStore& store, const UnitCatalog& catalog,
                           std::span<const Army> armies,
                           std::vector<Projectile>& projectiles,
                           std::span<Economy> economies, TickRate rate,
                           EventQueue* events = nullptr,
                           std::span<const AdjacencyEffects> adjacency = {},
                           TickIndex tick = 0);

/// Fires every held MISSILE LAUNCH whose moment has come: a live hostile target or a
/// clicked ground zero, inside the silo weapon's `[minRange, maxRange]` envelope, reload
/// ready, and a round in the tube — the same `C-085` `HasSiloAmmo` gate the automatic
/// path applies, with `consumeSiloAmmo` after the shot leaves.
///
/// An EMPTY silo HOLDS rather than fails: the order stands while the stockpile build
/// catches up, which is what a queued retail launch does. One shot retires the order by
/// aiming it at the LAUNCHER ITSELF — a target no click can produce — which
/// position-target launch needs: a ground zero has no target to forget, so the overcharge
/// trick cannot work there. Returns shots fired.
/// No facing gate: the corpus's launchers are unturreted racks that fire straight up.
std::size_t fireMissiles(UnitStore& store, const UnitCatalog& catalog,
                         std::span<const Army> armies,
                         std::vector<Projectile>& projectiles,
                         std::span<SiloAmmo> siloAmmo, const Terrain& terrain, TickRate rate,
                         EventQueue* events = nullptr, TickIndex tick = 0);

/// Advances partial regeneration and damage-collapse recovery for ordinary bubbles.
///
/// `economies` feeds `C-145`'s brownout stretch: `shield.lua`'s `ChargingUp`
/// accrues `GetResourceConsumed()/10` per tick, so a recharging shield's
/// progress is the fraction of its upkeep the army actually paid. An empty
/// span — every test and every scene without an economy — charges at full
/// power, which is what the countdown-only version did.
void tickShields(UnitStore& store, const UnitCatalog& catalog,
                 EventQueue* events = nullptr,
                 std::span<const Economy> economies = {});

/// `C-059`'s kind-2 worker: a ring (annulus) of damage — every damageable
/// entity whose collision box overlaps the outer radius but lies wholly
/// outside the inner one takes the full amount, no falloff. The Lua
/// `DamageRing` native entry point's shape; `damageArea` is the inner-radius-0
/// case.
[[nodiscard]] Mag damageRing(std::array<Fx, 3> centre, Fx innerRadiusElmos,
                             Fx outerRadiusElmos, const unitdef::DamageProfile& damage,
                             int byArmy, UnitStore& store, std::span<const Army> armies,
                             const UnitCatalog* catalog, UnitId by, EventQueue* events,
                             unitdef::TargetLayerMask targetLayers,
                             FeatureStore* features = nullptr);

/// Moves every projectile one tick, applies what lands, and removes what is spent.
///
/// A shot lands on the first hostile collision box crossed by this tick's 3D segment, extended
/// 10% past both ends. Motion below 0.01 elmo instead tests a radius-one sphere at the old
/// position, unless the tick also reaches terrain. `catalog` supplies authored target height
/// and armour; null falls back to a diameter-high box and ordinary armour.
void advanceProjectiles(std::vector<Projectile>& projectiles, UnitStore& store,
                        std::span<const Army> armies, const Terrain& terrain, TickRate rate,
                        EventQueue* events = nullptr, const UnitCatalog* catalog = nullptr,
                        std::span<MissileRedirect> redirects = {}, FeatureStore* features = nullptr,
                        RandomStream* random = nullptr);

/// Gravity's pull on an arced shot, in elmos per tick per tick.
///
/// A rate squared, so it divides by the tick rate TWICE — the kind of conversion that is
/// silently wrong when written by hand, which is why it is one named function used by both the
/// launch solution and the per-tick advance rather than two expressions that must agree.
[[nodiscard]] Fx projectileGravityPerTickSquared(TickRate rate) noexcept;

/// Builds the shot a weapon fires from `from` at `to`.
///
/// An ARCED shot's vertical velocity is solved in closed form rather than iterated: the
/// flight time follows from the horizontal distance and the muzzle velocity, so the `vy`
/// that lands it on the target is one line of algebra. A muzzle velocity of zero — 111 of
/// the 494 weapons — is given a speed that crosses its own range in a tick, so an
/// instantaneous weapon needs no separate code path and nothing divides by zero.
/// `muzzlePerTick` comes from the catalog rather than from the weapon: `MuzzleVelocity` is
/// authored per second, and only a clock turns that into a distance a shot covers in a tick.
/// `damage` is the weapon's resolved table. Passed in rather than read from `weapon.damage`
/// for the same reason `muzzlePerTick` is: the authored figure becomes a usable one only once
/// the match's armour classes are known, and that resolution belongs to `UnitCatalog`.
/// `muzzleWorld` is the resolved turret muzzle when the mount provided one: the
/// shot leaves that exact point rather than `from` lifted by a generic height.
/// Absent — the unturreted or unresolved case — the legacy `muzzleHeight` lift
/// applies, which is the contract the fire sites without a mount still use.
[[nodiscard]] Projectile launch(std::array<Fx, 3> from, std::array<Fx, 3> to,
                                 const unitdef::Weapon& weapon, int byArmy, TickRate rate,
                                 Fx muzzlePerTick, const unitdef::DamageProfile& damage,
                                 UnitId firedBy = {}, bool interceptor = false,
                                 UnitId target = {},
                                 std::optional<std::array<Fx, 3>> muzzleWorld = std::nullopt);

/// Spreads `damage` over everything within `radiusElmos` of `centre`, and returns how
/// much was dealt in total.
///
/// UNIFORM within the radius: everything inside takes the full amount, and nothing outside
/// takes any. **This comment used to describe a linear falloff to nothing at the rim, and
/// attribute it to `lua/sim/Unit.lua`.** Both halves were wrong — retail applies the full
/// amount to every entity the blast reaches, and the behaviour here was corrected in
/// `ADR-066` against claim `C-061`. The prose outlived the fix by one session, which is
/// exactly how a stale comment re-teaches a model the code has abandoned.
///
/// A radius of zero damages only what is at the centre, at full strength — the 222 weapons
/// that state no radius are point hits rather than weapons that cannot hurt anything.
///
/// `by` and `events` are OPTIONAL and trail the signature deliberately: they are how a hit
/// becomes a `UnitDamaged` event naming its instigator (§7 P6.1), and defaulting them keeps
/// the existing call sites unchanged.
Mag damageArea(std::array<Fx, 3> centre, Fx radiusElmos, Mag damage, int byArmy,
               UnitStore& store, std::span<const Army> armies, UnitId by = {},
               EventQueue* events = nullptr, const UnitCatalog* catalog = nullptr,
               FeatureStore* features = nullptr);

/// The same, with a weapon's full damage table rather than one number (PLAN2.md §7 P10.1,
/// `ADR-033`, D12).
///
/// **AN OVERLOAD RATHER THAN A REPLACEMENT**, and the scalar version above is not deprecated.
/// A blast's geometry has nothing to say about armour, so tests about reach and coverage are
/// better off passing a number — and `flatDamage` makes the two provably the same call, which
/// is what keeps `make verify` a strict check across this change.
///
/// `catalog` is how a TARGET's armour class is discovered, and it may be null: a scene with no
/// catalog has no types, so every target is `kDefaultArmor` and a flat profile answers `base`
/// for it. That is the pre-P10.1 engine reproduced exactly rather than approximated.
///
/// The lookup happens per target inside the loop, because it genuinely varies within one blast
/// — a shell between a tank and a bunker hits two armour classes, which is the point.
Mag damageArea(std::array<Fx, 3> centre, Fx radiusElmos, const unitdef::DamageProfile& damage,
               int byArmy, UnitStore& store, std::span<const Army> armies,
               const UnitCatalog* catalog = nullptr, UnitId by = {},
               EventQueue* events = nullptr,
               unitdef::TargetLayerMask targetLayers = unitdef::TargetLayerMask::Both,
               FeatureStore* features = nullptr);

/// The unit's own destruction, if its definition describes one.
///
/// 99 of the 494 shipped weapons are `WeaponCategory = 'Death'`: a blast with no target, no
/// range and no rate of fire, which `Weapon::fires()` correctly refuses to aim at anything.
/// This is where it finally goes off — and an ACU's is enormous, which is the single most
/// characteristic thing about Supreme Commander.
///
/// Returns null when the definition has none. Most units do have one.
[[nodiscard]] const unitdef::Weapon* deathWeapon(const unitdef::UnitDef& def) noexcept;

/// Sets off `def`'s death explosion at `at`, and returns the damage dealt.
///
/// Attributed to the DYING unit's own army. `DamageFriendly` makes the blast affect that
/// army's allies too, except for the dying unit itself; when absent it retains hostile-only
/// damage. This policy is specific to the death path, not ordinary projectile impacts.
/// `catalog` supplies both halves: the target's armour class, and the death weapon's own damage
/// table, which it resolves on demand rather than from `weaponRates`. That split is deliberate —
/// firing is per-shot and hot, so it reads a profile computed once at load; a death blast happens
/// a few times a match, so recomputing costs nothing and saves threading a weapon index through
/// the death report.
/// `projectiles` lets the blast chip hostile in-flight shots overlapping it —
/// the `C-086` `0xF00` half of retail's `DamageArea`, which the death thread
/// reaches through `DeathWeaponDamageThread` (`Unit.lua:2000-2003`). Null
/// keeps the pre-slice direct-call shape (no sweep); the tick passes the
/// match list like the impact path does. Never the firing side's own shots.
/// The pools it chips are untouched by the return: `dealt` counts unit and
/// shield damage only, as on the impact path.
Mag explodeOnDeath(const unitdef::UnitDef& def, std::array<Fx, 3> at, int byArmy,
                    UnitStore& store, std::span<const Army> armies, UnitId by = {},
                    EventQueue* events = nullptr, const UnitCatalog* catalog = nullptr,
                    FeatureStore* features = nullptr,
                    std::vector<Projectile>* projectiles = nullptr);

/// Which units died this tick, so a caller can leave wreckage and check for a defeat.
[[nodiscard]] std::vector<UnitId> deadUnits(const UnitStore& store);

} // namespace rm::sim
