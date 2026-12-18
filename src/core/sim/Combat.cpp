#include "core/sim/Combat.hpp"
#include "core/sim/Adjacency.hpp"
#include "core/sim/Enhancement.hpp"
#include "core/sim/Reclaim.hpp"
#include "core/TaskPool.hpp"
#include "core/unit/BuildTree.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <numbers>

namespace rm::sim {
namespace {

/// How far under the waterline `StayUnderwater` pins a shot, in elmos.
///
/// Retail's constant is `waterY − 0.01` OGRIDS (`0x00E4D9B4`, read by the
/// clamp at `0x006a2f6a`); 0.01 ogrids is 0.08 elmos at the corpus's 8:1
/// conversion. Written as a ratio so no float ever enters the sim.
inline constexpr Fx kStayUnderwaterClampElmos = Fx::fromRatio(2, 25);


/// The army that owns the unit in a slot, or kNoArmy when the slot is past the end.
[[nodiscard]] int armyAt(const UnitStore& store, UnitIndex slot) noexcept {
    const std::span<const MoveState> motion = store.motion();
    if (slot >= motion.size()) {
        return kNoArmy;
    }
    return motion[slot].armyIndex;
}

/// The reload a weapon gets after firing, through its owner's `RateOfFire` adjacency
/// multiplier. Retail's buff is a PENALTY despite the "Bonus" name (`C-051`(b)):
/// `Buff.lua` computes `wep:ChangeRateOfFire(1/(val*delay))`, which lands the new rate
/// at `val x bpRateOfFire` — `Add < 0` means `val < 1` and the weapon fires SLOWER, so
/// the reload stretches by `1/val`. Only SIZE4 artillery receivers ever see `val` off
/// one (`C-051`(c)); everything else takes the blueprint ticks unchanged.
[[nodiscard]] TickCount adjacencyReload(std::span<const AdjacencyEffects> adjacency,
                                        UnitIndex slot, TickCount reloadTicks) noexcept {
    if (slot >= adjacency.size() || adjacency[slot].rateOfFire <= Fx{}) {
        return reloadTicks;
    }
    const Fx stretched = Fx::fromInt(static_cast<std::int32_t>(reloadTicks))
                         / adjacency[slot].rateOfFire;
    return static_cast<TickCount>(std::max<std::int32_t>(1, stretched.floorToInt()));
}

/// The Army record for an index, or null. An index with no army is not an error: the
/// scene may hold unowned units, and they take no part in a fight.
[[nodiscard]] const Army* armyFor(int index, std::span<const Army> armies) noexcept {
    for (const Army& army : armies) {
        if (army.index == index) {
            return &army;
        }
    }
    return nullptr;
}

/// Whether `attackerArmy` may shoot the unit in `slot`.
///
/// Liveness is HEALTH, not the store's handle: health reaching zero is what makes a unit
/// dead to the sim, and `retireDead` is what later takes its handle away. Testing the handle
/// here would make a unit untargetable one tick before it was reported dead.
[[nodiscard]] bool shootable(int attackerArmy, const UnitStore& store, UnitIndex slot,
                            std::span<const Army> armies) noexcept {
    const std::span<const Health> health = store.health();
    if (slot >= health.size() || !health[slot].alive()) {
        return false;
    }
    const Army* mine = armyFor(attackerArmy, armies);
    const Army* theirs = armyFor(armyAt(store, slot), armies);
    if (mine == nullptr || theirs == nullptr) {
        return false;  // an unowned unit is nobody's target
    }
    return hostile(*mine, *theirs);
}

/// Whether a projectile belongs to an army hostile to `attackerArmy`.
[[nodiscard]] bool projectileHostile(int attackerArmy, const Projectile& candidate,
                                     std::span<const Army> armies) noexcept {
    const Army* mine = armyFor(attackerArmy, armies);
    const Army* theirs = armyFor(candidate.firedByArmy, armies);
    return mine != nullptr && theirs != nullptr && hostile(*mine, *theirs);
}

/// Whether a projectile candidate survives the weapon's category restrictions — the
/// `C-088` TMD/SMD split. Same AND-within semantics as the unit-side check, evaluated
/// against the shot's own authored categories: an allow list admits only a shot carrying
/// every tag, so a defence with one never fires at an ordinary shell, which carries none.
[[nodiscard]] bool passesProjectileRestrictions(const unitdef::Weapon& weapon,
                                                const Projectile& candidate) noexcept {
    const auto carriesAll = [&candidate](const std::vector<std::string>& tags) {
        return std::all_of(tags.begin(), tags.end(), [&candidate](const std::string& tag) {
            return std::binary_search(candidate.categories.begin(), candidate.categories.end(),
                                      tag);
        });
    };
    if (weapon.targetRestrictOnlyAllow && !carriesAll(*weapon.targetRestrictOnlyAllow)) {
        return false;
    }
    return !weapon.targetRestrictOnlyDisallow
           || !carriesAll(*weapon.targetRestrictOnlyDisallow);
}

/// The Cybran redirector (`C-088`, ART-S007 `lua/sim/defaultantiprojectile.lua`):
/// a non-strategic enemy MISSILE inside the radius is turned back on its launcher
/// (`other:SetNewTarget(self.Enemy)`), one redirect per rate cycle. A launcher that is
/// already gone takes the Lua's fallback instead: the shot suffers 30 damage from the
/// redirector. Friendly, strategic, and category-less shots fly on untouched, and so does
/// everything while the unit cools down.
void redirectMissile(Projectile& shot, const UnitStore& store,
                     std::span<const Army> armies,
                     std::span<MissileRedirect> redirects, TickRate rate) noexcept {
    if (shot.ticksRemaining <= 0 || shot.pendingImpact != ImpactType::Invalid) {
        return;
    }
    const bool missile = std::binary_search(shot.categories.begin(), shot.categories.end(),
                                            std::string{"MISSILE"});
    const bool strategic = std::binary_search(shot.categories.begin(), shot.categories.end(),
                                              std::string{"STRATEGIC"});
    if (!missile || strategic) {
        return;
    }
    const Army* shotArmy = armyFor(shot.firedByArmy, armies);
    if (shotArmy == nullptr) {
        return;
    }
    const std::span<const Transform> transforms = store.transforms();
    for (MissileRedirect& redirect : redirects) {
        if (!store.alive(redirect.owner) || redirect.remaining > 0
            || (shot.serial != 0 && shot.serial == redirect.lastRedirectedSerial)) {
            continue;
        }
        const Army* ownerArmy =
            armyFor(store.motion()[redirect.owner.index].armyIndex, armies);
        if (ownerArmy == nullptr || !hostile(*ownerArmy, *shotArmy)) {
            continue;
        }
        const std::array<Fx, 3> at = positionOf(transforms[redirect.owner.index]);
        const Fx dx = at[0] - shot.position[0];
        const Fx dy = at[1] - shot.position[1];
        const Fx dz = at[2] - shot.position[2];
        if (fxHypot(fxHypot(dx, dz), dy) > redirect.radiusElmos) {
            continue;
        }
        if (store.alive(shot.firedBy)) {
            const std::array<Fx, 3> home =
                positionOf(transforms[shot.firedBy.index]);
            const Fx hx = home[0] - shot.position[0];
            const Fx hy = home[1] - shot.position[1];
            const Fx hz = home[2] - shot.position[2];
            const Fx leg = fxHypot(fxHypot(hx, hz), hy);
            if (leg > Fx{}) {
                const Fx speed = fxHypot(fxHypot(shot.velocity[0], shot.velocity[2]),
                                         shot.velocity[1]);
                shot.velocity = {hx / leg * speed, hy / leg * speed, hz / leg * speed};
                shot.guidanceTarget = shot.firedBy;
                // `WaitingState.OnCollisionCheck` (`defaultantiprojectile.lua`):
                // `other:SetTurnRate(720)` alongside `TrackTarget(true)` — the
                // returned shot steers back onto its source at 720 deg/s. URL0303
                // (C-088) is the corpus's only `Defense.AntiMissile` carrier.
                // Degrees like the authored `TurnRate` the launch path converts.
                shot.turnPerTick = rate.bradPerTick(720.0f * 0.017453292519943295f);
                // `RedirectingState.Main` calls `other:TrackTarget(false)` once
                // the wait ends, so the returned shot steers for exactly one
                // rate cycle and then coasts. The countdown is per-shot — a
                // second redirect restarts it — and `advanceFlight` clears the
                // mark with the budget when it expires.
                shot.trackTicksRemaining = redirect.cooldownTicks;
            }
            // The Lua's RedirectingState flips `CollideFriendly`/`DamageFriendly`/
            // `DamageSelf` on the returned shot — "so that when the missile
            // reaches its source it can deal damage". One flag carries all
            // three: the sweep admits the source side, and the impact path
            // damages it including the launcher itself.
            shot.friendlyFire = true;
        } else {
            shot.health -= Mag::fromInt(30);
            if (shot.maxHealth <= Mag{} || shot.health <= Mag{}) {
                shot.pendingImpact = ImpactType::Invalid;
                shot.impactTarget = {};
                shot.ticksRemaining = 0;
            }
        }
        redirect.lastRedirectedSerial = shot.serial;
        redirect.remaining = redirect.cooldownTicks;
        return;
    }
}
/// Aeon's decoy flare (`C-088` (c), ART-S007 `lua/sim/defaultantiprojectile.lua`): a Flare
/// entity attached to its owner retargets category-matching hostile shots onto the owner
/// (`other:SetNewTarget(self.Owner)`), never damaging them. The redirect re-aims the shot's
/// velocity at the owner while keeping its speed — the structural equivalent of a tracking
/// missile acquiring a new target. No cooldown exists in the Lua; every in-flight match
/// diverts, before any impact resolves this tick. First matching flare in slot order wins.
void divertToFlareOwner(Projectile& shot, const UnitStore& store, const UnitCatalog* catalog,
                        std::span<const Army> armies) noexcept {
    if (catalog == nullptr || shot.ticksRemaining <= 0
        || shot.pendingImpact != ImpactType::Invalid) {
        return;
    }
    const std::span<const Transform> transforms = store.transforms();
    const std::span<const Health> health = store.health();
    for (UnitIndex slot = 0; slot < transforms.size(); ++slot) {
        if (!health[slot].alive()) {
            continue;
        }
        const unitdef::UnitDef* def = catalog->def(store.typeAt(slot));
        if (def == nullptr) {
            continue;
        }
        const Army* ownerArmy = armyFor(store.motion()[slot].armyIndex, armies);
        const Army* shotArmy = armyFor(shot.firedByArmy, armies);
        if (ownerArmy == nullptr || shotArmy == nullptr || !hostile(*ownerArmy, *shotArmy)) {
            continue;
        }
        for (const unitdef::Weapon& weapon : def->weapons) {
            if (!weapon.flare.has_value()) {
                continue;
            }
            const unitdef::Weapon::Flare& flare = *weapon.flare;
            if (!std::binary_search(shot.categories.begin(), shot.categories.end(),
                                    flare.category)) {
                continue;
            }
            const std::array<Fx, 3> at = positionOf(transforms[slot]);
            const Fx dx = at[0] - shot.position[0];
            const Fx dy = at[1] - shot.position[1];
            const Fx dz = at[2] - shot.position[2];
            const Fx leg = fxHypot(fxHypot(dx, dz), dy);
            if (leg <= Fx{} || leg > flare.radiusElmos) {
                continue;
            }
            const Fx speed = fxHypot(fxHypot(shot.velocity[0], shot.velocity[2]),
                                     shot.velocity[1]);
            shot.velocity = {dx / leg * speed, dy / leg * speed, dz / leg * speed};
            shot.guidanceTarget = store.idAt(slot);
            return;
        }
    }
}
/// A smart-charge depth charge (`defaultantiprojectile.lua:DepthCharge`,
/// `C-204`): an in-flight shot carrying a `DepthCharge` radius retargets a
/// hostile TORPEDO inside the radius onto itself
/// (`other:SetNewTarget(self.Owner)`), never damaging it — the underwater
/// mirror of the Aeon flare above. The Lua hard-codes `categories.TORPEDO`;
/// the radius rides the OWNER shot (see `launch`), and the divert runs in
/// the same pre-impact slot as the flare so a turned torpedo cannot resolve
/// a unit hit on its pre-diversion course this tick. First matching charge
/// in list order wins.
void divertToDepthChargeOwner(Projectile& shot, std::vector<Projectile>& projectiles,
                              std::span<const Army> armies) noexcept {
    if (shot.ticksRemaining <= 0 || shot.pendingImpact != ImpactType::Invalid) {
        return;
    }
    if (!std::binary_search(shot.categories.begin(), shot.categories.end(),
                            std::string{"TORPEDO"})) {
        return;
    }
    const Army* shotArmy = armyFor(shot.firedByArmy, armies);
    if (shotArmy == nullptr) {
        return;
    }
    for (Projectile& charge : projectiles) {
        if (&charge == &shot || charge.ticksRemaining <= 0
            || charge.pendingImpact != ImpactType::Invalid
            || charge.depthChargeRadiusElmos <= Fx{}) {
            continue;
        }
        const Army* chargeArmy = armyFor(charge.firedByArmy, armies);
        if (chargeArmy == nullptr || !hostile(*chargeArmy, *shotArmy)) {
            continue;
        }
        const Fx dx = charge.position[0] - shot.position[0];
        const Fx dy = charge.position[1] - shot.position[1];
        const Fx dz = charge.position[2] - shot.position[2];
        const Fx leg = fxHypot(fxHypot(dx, dz), dy);
        if (leg <= Fx{} || leg > charge.depthChargeRadiusElmos) {
            continue;
        }
        const Fx speed = fxHypot(fxHypot(shot.velocity[0], shot.velocity[2]),
                                 shot.velocity[1]);
        shot.velocity = {dx / leg * speed, dy / leg * speed, dz / leg * speed};
        // Retail `SetNewTarget` replaces the track (`defaultantiprojectile.lua`
        // `DepthCharge.OnCollisionCheck`, C-204): the new mark is the charge's
        // owner projectile, which the sim cannot steer at, so the torpedo
        // keeps the old unit mark nowhere — C-171 coasts with no live
        // guidance instead of steering back to the pre-divert target.
        shot.guidanceTarget = UnitId{};
        return;
    }
}

/// The nearest hostile in-flight projectile inside this weapon's authored 2-D reach.
/// Ties retain vector order, which is deterministic projectile insertion order.
///
/// `engaged` is `C-095`'s anti-overkill gate: entry i counts the in-flight
/// interceptors already committed to projectile i (see `fireWeapons`), and a
/// candidate at its authored `DesiredShooterCap` is skipped — a nuke missile
/// states 1-2, so a second SMD does not spend a counted round on a shot that
/// is already answered. An empty span means "no gate", which is what every
/// caller without a live projectile world wants.
[[nodiscard]] const Projectile* nearestProjectileTarget(std::array<Fx, 3> from, int fromArmy,
                                                          const unitdef::Weapon& weapon,
                                                          const std::vector<Projectile>& projectiles,
                                                          std::span<const Army> armies,
                                                          std::span<const int> engaged = {}) noexcept {
    const Projectile* nearest = nullptr;
    Fx bestDistance{};
    // `TrackingRadius` belongs exclusively to point-defence acquisition. A multiplier at or
    // below one cannot shorten ordinary `MaxRadius`; no unit-targeting path consults it.
    const Fx reach = std::max(weapon.maxRange, weapon.maxRange * weapon.trackingRadius);
    // `C-095` (fa-exe-analysis-plan.md): retail's anti-projectile acquire issues its
    // own grid query into a 20-slot inline buffer — only the first twenty shots in
    // walk order are visible, and the nearest is picked among those. Vector order
    // is this engine's walk order, so the scan stops at twenty.
    constexpr std::size_t kAcquireBufferSlots = 20;
    for (std::size_t index = 0; index < projectiles.size() && index < kAcquireBufferSlots;
         ++index) {
        const Projectile& candidate = projectiles[index];
        if (candidate.ticksRemaining <= 0 || candidate.pendingImpact != ImpactType::Invalid
            || !projectileHostile(fromArmy, candidate, armies)
            || !passesProjectileRestrictions(weapon, candidate)) {
            continue;
        }
        if (candidate.desiredShooterCap > 0 && index < engaged.size()
            && engaged[index] >= candidate.desiredShooterCap) {
            continue;  // already answered by that many shooters (C-095)
        }
        const Fx distance = groundDistanceElmos(from, candidate.position);
        if (distance > reach || (nearest != nullptr && distance >= bestDistance)) {
            continue;
        }
        nearest = &candidate;
        bestDistance = distance;
    }
    return nearest;
}


/// The cruise speed an interceptor plans around: a homing shot spends most of its
/// flight at its authored maximum, so the lead uses that; anything else plans on
/// its muzzle velocity. Zero or negative plans on the target itself (see below).
[[nodiscard]] Fx interceptorCruiseSpeed(const unitdef::Weapon& weapon, Fx muzzlePerTick,
                                        TickRate rate) noexcept {
    if (weapon.projectileTraits.trackTarget
        && weapon.projectileTraits.maxSpeedElmosPerSecond > 0.0f) {
        return rate.perTick(weapon.projectileTraits.maxSpeedElmosPerSecond);
    }
    return muzzlePerTick;
}

/// Where to aim an interceptor so it meets a moving target: the target's position
/// advanced by its own velocity over the flight time, twice iterated. A homing
/// shot re-aims every tick anyway; the lead only buys it a first heading that does
/// not start a turn it cannot finish. Fixed point throughout, like the launch
/// below. A zero speed or a zero distance holds the current position rather than
/// dividing, and a stationary target aims exactly where it is.
[[nodiscard]] std::array<Fx, 3> interceptLead(std::array<Fx, 3> from,
                                              const Projectile& target,
                                              Fx interceptorSpeedPerTick) noexcept {
    std::array<Fx, 3> aim = target.position;
    for (int step = 0; step < 2; ++step) {
        const Fx dx = aim[0] - from[0];
        const Fx dy = aim[1] - from[1];
        const Fx dz = aim[2] - from[2];
        const Fx distance = fxHypot(fxHypot(dx, dz), dy);
        if (distance <= Fx{} || interceptorSpeedPerTick <= Fx{}) {
            return aim;
        }
        const Fx flightTicks = distance / interceptorSpeedPerTick;
        aim = {target.position[0] + target.velocity[0] * flightTicks,
               target.position[1] + target.velocity[1] * flightTicks,
               target.position[2] + target.velocity[2] * flightTicks};
    }
    return aim;
}

/// `interceptLead` for a unit target, and the same two-iteration shape: the
/// position advanced by the target's measured per-tick step over the flight
/// time. The step is what the unit covered LAST tick — turn-penalty, arrival
/// clamp and border clamp already inside it — so a pivoting target reads slow
/// and a stopped one reads still. Horizontal only: a ground unit's height is
/// the terrain's, not its own, and a flyer's climb is not led either.
[[nodiscard]] std::array<Fx, 3> leadUnitPosition(std::array<Fx, 3> from,
                                                 std::array<Fx, 3> to,
                                                 Fx stepX, Fx stepZ,
                                                 Fx muzzlePerTick) noexcept {
    std::array<Fx, 3> aim = to;
    for (int step = 0; step < 2; ++step) {
        const Fx dx = aim[0] - from[0];
        const Fx dy = aim[1] - from[1];
        const Fx dz = aim[2] - from[2];
        const Fx distance = fxHypot(fxHypot(dx, dz), dy);
        if (distance <= Fx{} || muzzlePerTick <= Fx{}) {
            return aim;
        }
        const Fx flightTicks = distance / muzzlePerTick;
        aim = {to[0] + stepX * flightTicks, to[1], to[2] + stepZ * flightTicks};
    }
    return aim;
}

/// Deliberately no per-missile shooter cap: every launcher independently engages
/// its nearest threat, spending counted ammo per shot through the silo gate.
/// No retail source was found for assignment caps, and FAF launchers observably
/// overkill a lone nuke rather than holding fire — inventing a cap here would
/// diverge from that rather than converge to it.

/// The biggest collision radius in the store.
///
/// Needed because two of the queries below have a PER-TARGET tolerance — a big unit is easier
/// to hit than a small one — and a spatial query needs one radius that bounds them all. Scanned
/// rather than cached: it is one pass over a contiguous array, against a projectile pass that
/// already touches every shot.
[[nodiscard]] Fx largestRadius(const UnitStore& store) noexcept {
    Fx largest{};
    for (const MoveState& state : store.motion()) {
        largest = std::max(largest, state.radiusElmos);
    }
    return largest;
}

// `scaledDamage` used to live here — it rescaled a whole `DamageProfile` so the blast could be
// weakened once for everybody before the target loop ran. Nothing needs that now: shield
// absorption became per target (`C-110`) and applies as one `Fx` factor at the point of use,
// and the distance falloff it also served went away with `C-061`. Removed rather than left
// for a future caller, because a helper whose only meaning was "weaken the shot for the whole
// blast" is exactly the model this file no longer has.

[[nodiscard]] Fx fraction(Mag numerator, Mag denominator) noexcept {
    if (denominator <= Mag{}) {
        return Fx{};
    }
    return Fx::fromRaw(saturate((FxWide{numerator.raw()} << kFxFractionalBits)
                                / denominator.raw()));
}

// Collision time needs more precision than a world coordinate. A one-raw-unit position gap
// over a long sweep disappears in Q18.14, widening both the 10% endpoint and the tie set.
using SweepFraction = std::int64_t;
inline constexpr int kSweepFractionalBits = 31;
inline constexpr SweepFraction kSweepOne = SweepFraction{1} << kSweepFractionalBits;
// ponytail: Q31 distinguishes one raw step across shipped maps; use rational timing only if
// full-range Fx sweeps become a supported input.
inline constexpr SweepFraction kSweepExtension = kSweepOne / 10;

[[nodiscard]] Fx interpolateSweep(Fx from, Fx to, SweepFraction fraction) noexcept {
    const Fx delta = to - from;
    const FxWide displacement =
        roundShift(FxWide{delta.raw()} * fraction, kSweepFractionalBits);
    return Fx::fromRaw(saturate(FxWide{from.raw()} + displacement));
}

struct SweptHit {
    UnitIndex slot = 0;
    SweepFraction fraction = 0;
    bool proximityFallback = false;
    bool shield = false;
};

[[nodiscard]] Mag damageTarget(UnitIndex target, const unitdef::DamageProfile& damage,
                               int byArmy, UnitStore& store, std::span<const Army> armies,
                               const UnitCatalog* catalog, UnitId by, EventQueue* events,
                               unitdef::TargetLayerMask targetLayers,
                               bool friendlyFire = false, bool shieldPenetrating = false);

/// Whether the original three-dimensional tick motion is strictly below retail's 0.01-elmo
/// sweep threshold (`C-168`). Compare the exact rational in raw units because Q18.14 cannot
/// represent 0.01: 10,000 * lengthRaw^2 < 16,384^2.
[[nodiscard]] bool usesProximityFallback(std::array<Fx, 3> from,
                                         std::array<Fx, 3> to) noexcept {
    constexpr std::uint64_t thresholdDenominator = 100u;  // 0.01 elmo is exactly 1/100.
    constexpr std::uint64_t oneElmoRaw = std::uint64_t{1} << kFxFractionalBits;

    std::uint64_t lengthSquaredRaw = 0;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const FxWide deltaRaw = FxWide{to[axis].raw()} - from[axis].raw();
        const auto magnitudeRaw = static_cast<std::uint64_t>(
            deltaRaw < 0 ? -deltaRaw : deltaRaw);
        // One component at or above the exact threshold rejects the whole vector. Bounding it
        // first keeps all following squares far from integer overflow.
        if (magnitudeRaw * thresholdDenominator >= oneElmoRaw) {
            return false;
        }
        lengthSquaredRaw += magnitudeRaw * magnitudeRaw;
    }
    return thresholdDenominator * thresholdDenominator * lengthSquaredRaw
           < oneElmoRaw * oneElmoRaw;
}

/// Overlap of a three-dimensional sphere and an axis-aligned collision box. Collision's
/// radius-one fallback is strict; an area-damage sphere includes its rim (`C-061`, `C-168`).
[[nodiscard]] bool sphereBoxOverlap(std::array<Fx, 3> centre,
                                    std::array<Fx, 3> minimum,
                                    std::array<Fx, 3> maximum, Fx radius,
                                    bool inclusive) noexcept {
    if (radius <= Fx{}) {
        return false;
    }
    const auto radiusRaw = static_cast<std::uint64_t>(radius.raw());
    const std::uint64_t radiusSquaredRaw = radiusRaw * radiusRaw;
    std::uint64_t distanceSquaredRaw = 0;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        Fx gap{};
        if (centre[axis] < minimum[axis]) {
            gap = minimum[axis] - centre[axis];
        } else if (centre[axis] > maximum[axis]) {
            gap = centre[axis] - maximum[axis];
        }
        if (gap > radius) {
            return false;
        }
        const auto gapRaw = static_cast<std::uint64_t>(gap.raw());
        const std::uint64_t gapSquaredRaw = gapRaw * gapRaw;
        // Keep the sum bounded by radiusSquaredRaw, avoiding overflow even at Fx's limit.
        if (gapSquaredRaw > radiusSquaredRaw - distanceSquaredRaw) {
            return false;
        }
        distanceSquaredRaw += gapSquaredRaw;
    }
    return inclusive || distanceSquaredRaw < radiusSquaredRaw;
}

/// Earliest intersection of a line with an axis-aligned collision box, inside the supplied
/// fraction interval. Ordinary segments use 0..1; projectile collision extends that interval.
[[nodiscard]] std::optional<SweepFraction> segmentBoxEntry(
    std::array<Fx, 3> from, std::array<Fx, 3> to, std::array<Fx, 3> minimum,
    std::array<Fx, 3> maximum, SweepFraction minimumFraction,
    SweepFraction maximumFraction) noexcept {
    SweepFraction enter = minimumFraction;
    SweepFraction exit = maximumFraction;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const FxWide fromRaw = from[axis].raw();
        const FxWide deltaRaw = FxWide{to[axis].raw()} - fromRaw;
        if (deltaRaw == 0) {
            if (from[axis] < minimum[axis] || from[axis] > maximum[axis]) {
                return std::nullopt;
            }
            continue;
        }
        SweepFraction first =
            ((FxWide{minimum[axis].raw()} - fromRaw) * kSweepOne) / deltaRaw;
        SweepFraction last =
            ((FxWide{maximum[axis].raw()} - fromRaw) * kSweepOne) / deltaRaw;
        if (first > last) {
            std::swap(first, last);
        }
        enter = std::max(enter, first);
        exit = std::min(exit, last);
        if (enter > exit) {
            return std::nullopt;
        }
    }
    return enter;
}

/// The first hostile projectile touched by an interceptor's ordinary tick sweep.
struct ProjectileTickStart {
    std::array<Fx, 3> position{};
    bool inFlight = false;
};

[[nodiscard]] Projectile* interceptedProjectile(const Projectile& interceptor,
                                                 std::array<Fx, 3> from,
                                                 std::array<Fx, 3> to,
                                                 std::vector<Projectile>& projectiles,
                                                 std::span<const ProjectileTickStart> starts,
                                                 std::span<const Army> armies) noexcept {
    Projectile* earliest = nullptr;
    std::optional<SweepFraction> earliestEntry;
    for (std::size_t index = 0; index < projectiles.size(); ++index) {
        Projectile& candidate = projectiles[index];
        if (&candidate == &interceptor || !starts[index].inFlight
            || (candidate.ticksRemaining <= 0 && candidate.pendingImpact == ImpactType::Invalid)
            || !projectileHostile(interceptor.firedByArmy, candidate, armies)) {
            continue;
        }
        // `C-169`'s `HitAssignedTarget` half of the Lua gate: the interceptor
        // collides only with its own tracking target — the index+serial pair
        // `fireWeapons` recorded at launch — so a nearer missile on the
        // segment is not struck.
        if (interceptor.hitAssignedTarget
            && (index != interceptor.interceptTargetIndex
                || candidate.serial != interceptor.interceptTargetSerial)) {
            continue;
        }
        // `C-169`'s `DoNotCollideList` half of the Lua gate (`Projectile.lua:107-114`):
        // the interceptor's own blueprint list refuses the candidate's categories —
        // the depth charge (`AANDepthCharge01_proj.bp` `{'TORPEDO'}`) never
        // intercepts a torpedo. Either side unsorted still matches: the lists are
        // small and this path runs once per candidate per interceptor tick.
        bool refused = false;
        for (const std::string& tag : interceptor.doNotCollide) {
            if (std::find(candidate.categories.begin(), candidate.categories.end(), tag)
                != candidate.categories.end()) {
                refused = true;
                break;
            }
        }
        if (refused) {
            continue;
        }
        // Projectiles have no authored collision radius in this slice. Their positions are
        // therefore the contact primitive, tested against the interceptor's swept segment.
        const std::optional<SweepFraction> entry =
            segmentBoxEntry(from, to, starts[index].position, starts[index].position,
                            SweepFraction{}, kSweepOne);
        if (entry && (!earliestEntry || *entry < *earliestEntry)) {
            earliest = &candidate;
            earliestEntry = entry;
        }
    }
    return earliest;
}
/// How many in-flight interceptors are committed to each projectile — the
/// `engaged` table `nearestProjectileTarget` reads (`C-095`). An interceptor
/// counts against the projectile it was FIRED at, recorded at launch as the
/// target's index and serial; the serial check is what keeps a compacted
/// list's shifted indices honest — a stale pair simply matches nothing.
[[nodiscard]] std::vector<int> engagedShooters(
    const std::vector<Projectile>& projectiles) noexcept {
    std::vector<int> engaged(projectiles.size(), 0);
    for (const Projectile& shot : projectiles) {
        if (!shot.interceptor || shot.ticksRemaining <= 0
            || shot.interceptTargetIndex >= projectiles.size()
            || projectiles[shot.interceptTargetIndex].serial
                   != shot.interceptTargetSerial) {
            continue;
        }
        ++engaged[shot.interceptTargetIndex];
    }
    return engaged;
}

/// The serial a freshly pushed shot gets: launch tick in the high word, push
/// index in the low — unique among live shots because the index is unique
/// within a tick and a restored shot keeps the tick it was minted on
/// (`C-095`). Zero is the unminted value a hand-built test shot carries.
[[nodiscard]] std::uint64_t projectileSerial(TickIndex tick,
                                             std::size_t pushIndex) noexcept {
    return (static_cast<std::uint64_t>(tick) << 32)
           | static_cast<std::uint64_t>(pushIndex);
}

/// Earliest point an extended flight segment enters a spherical ordinary shield.  The search is
/// fixed-point throughout: choosing the first Q31 fraction keeps shield and body ordering part
/// of deterministic simulation state rather than depending on a platform floating-point root.
[[nodiscard]] std::optional<SweepFraction> segmentSphereEntry(
    std::array<Fx, 3> from, std::array<Fx, 3> to, std::array<Fx, 3> centre, Fx radius,
    SweepFraction minimumFraction, SweepFraction maximumFraction) noexcept {
    if (radius <= Fx{}) {
        return std::nullopt;
    }

    // `FxWide` is deliberately enough for coordinate deltas but not for their products at the
    // edge of the Fx domain.  The sweep's closest-point calculation therefore widens before
    // multiplying, as `sphereBoxOverlap` does for its squared comparison.
    using Product = __int128_t;
    Product dot{};
    Product lengthSquared{};
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const Product offset = Product{from[axis].raw()} - centre[axis].raw();
        const Product delta = Product{to[axis].raw()} - from[axis].raw();
        dot += offset * delta;
        lengthSquared += delta * delta;
    }
    if (lengthSquared == 0) {
        return std::nullopt;
    }

    const auto contains = [&](SweepFraction fraction) {
        Product distanceSquared{};
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const Product coordinate = interpolateSweep(from[axis], to[axis], fraction).raw();
            const Product delta = coordinate - centre[axis].raw();
            distanceSquared += delta * delta;
        }
        const Product radiusRaw = radius.raw();
        return distanceSquared <= radiusRaw * radiusRaw;
    };

    if (contains(minimumFraction)) {
        return minimumFraction;
    }

    const Product closestRaw = (-dot * kSweepOne) / lengthSquared;
    const Product boundedClosest = std::clamp(
        closestRaw, Product{minimumFraction}, Product{maximumFraction});
    const SweepFraction closest = static_cast<SweepFraction>(boundedClosest);
    if (!contains(closest)) {
        return std::nullopt;
    }

    SweepFraction outside = minimumFraction;
    SweepFraction inside = closest;
    while (inside - outside > 1) {
        const SweepFraction middle = outside + (inside - outside) / 2;
        if (contains(middle)) {
            inside = middle;
        } else {
            outside = middle;
        }
    }
    return inside;
}

[[nodiscard]] std::array<Fx, 3> shieldCentre(
    const UnitCatalog::ShieldInfo& shield, const Transform& owner) noexcept {
    std::array<Fx, 3> centre = positionOf(owner);
    centre[0] += shield.collisionCenterElmos[0];
    centre[1] += shield.verticalOffsetElmos + shield.collisionCenterElmos[1];
    centre[2] += shield.collisionCenterElmos[2];
    return centre;
}

[[nodiscard]] bool shieldContains(const UnitCatalog::ShieldInfo& shield,
                                  std::array<Fx, 3> centre,
                                  std::array<Fx, 3> point) noexcept {
    if (shield.shape == unitdef::ShieldShape::Sphere) {
        const Fx dx = point[0] - centre[0];
        const Fx dy = point[1] - centre[1];
        const Fx dz = point[2] - centre[2];
        return fxSqrt(dx * dx + dy * dy + dz * dz) <= shield.radiusElmos;
    }
    for (std::size_t axis = 0; axis < 3; ++axis) {
        if (point[axis] < centre[axis] - shield.boxHalfExtentsElmos[axis]
            || point[axis] > centre[axis] + shield.boxHalfExtentsElmos[axis]) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool shieldIntersectsSphere(const UnitCatalog::ShieldInfo& shield,
                                          std::array<Fx, 3> shieldAt,
                                          std::array<Fx, 3> sphereAt,
                                          Fx sphereRadius) noexcept {
    if (shield.shape == unitdef::ShieldShape::Sphere) {
        return sphereBoxOverlap(sphereAt, shieldAt, shieldAt,
                                shield.radiusElmos + sphereRadius, true);
    }
    std::array<Fx, 3> minimum{};
    std::array<Fx, 3> maximum{};
    for (std::size_t axis = 0; axis < 3; ++axis) {
        minimum[axis] = shieldAt[axis] - shield.boxHalfExtentsElmos[axis];
        maximum[axis] = shieldAt[axis] + shield.boxHalfExtentsElmos[axis];
    }
    return sphereBoxOverlap(sphereAt, minimum, maximum, sphereRadius, true);
}

[[nodiscard]] std::optional<SweepFraction> segmentShieldEntry(
    std::array<Fx, 3> from, std::array<Fx, 3> to,
    const UnitCatalog::ShieldInfo& shield, std::array<Fx, 3> centre,
    SweepFraction minimumFraction, SweepFraction maximumFraction) noexcept {
    if (shield.shape == unitdef::ShieldShape::Sphere) {
        return segmentSphereEntry(from, to, centre, shield.radiusElmos,
                                  minimumFraction, maximumFraction);
    }
    std::array<Fx, 3> minimum{};
    std::array<Fx, 3> maximum{};
    for (std::size_t axis = 0; axis < 3; ++axis) {
        minimum[axis] = centre[axis] - shield.boxHalfExtentsElmos[axis];
        maximum[axis] = centre[axis] + shield.boxHalfExtentsElmos[axis];
    }
    return segmentBoxEntry(from, to, minimum, maximum, minimumFraction, maximumFraction);
}

/// Retail `shield.lua` `Shield.OnCollisionCheck` (`C-397`): a STRATEGIC+MISSILE
/// shot penetrates — the gate answers false, so the sweep never stages a shield
/// impact for it and it reaches the hull beneath. Categories ride the shot
/// (`C-088`), sorted for binary search like every other category check here.
[[nodiscard]] bool penetratesShield(const Projectile& shot) noexcept {
    return std::binary_search(shot.categories.begin(), shot.categories.end(),
                              std::string{"MISSILE"})
        && std::binary_search(shot.categories.begin(), shot.categories.end(),
                              std::string{"STRATEGIC"});
}

/// First hostile body hit by this tick's extended 3D segment, or by C-168's radius-one sphere
/// at the old position when the motion is below 0.01 elmo. Blast radius belongs to damage after
/// impact, not the projectile's physical body.
[[nodiscard]] std::optional<SweptHit> firstStruck(const Projectile& shot,
                                                  std::array<Fx, 3> from,
                                                  std::array<Fx, 3> to,
                                                  const UnitStore& store,
                                                  std::span<const Army> armies,
                                                  const UnitCatalog* catalog) {
    const std::span<const Transform> transforms = store.transforms();
    const std::span<const MoveState> motion = store.motion();
    std::optional<SweptHit> best;

    const Fx half = Fx::fromRatio(1, 2);
    const Fx extension = Fx::fromRatio(1, 10);
    const Fx middleX = from[0] + (to[0] - from[0]) * half;
    const Fx middleZ = from[2] + (to[2] - from[2]) * half;
    const Fx spanX = std::max(from[0], to[0]) - std::min(from[0], to[0]);
    const Fx spanZ = std::max(from[2], to[2]) - std::min(from[2], to[2]);
    // The targets are boxes, so their centres occupy a SQUARE around the swept line rather
    // than its circumscribed circle. One fraction LSB covers a slab boundary rounded into the
    // accepted interval, and one position LSB covers the rounded midpoint.
    const Fx roundingGuard = Fx::fromRaw(1);
    const bool proximityFallback = usesProximityFallback(from, to);
    const Fx largestColliderRadius =
        std::max(largestRadius(store), catalog != nullptr ? catalog->largestShieldRadius() : Fx{});
    const Fx reach = proximityFallback
                        ? largestColliderRadius + kFxOne
                        : std::max(spanX, spanZ) * (half + extension + roundingGuard)
                              + largestColliderRadius + roundingGuard;
    const SweepFraction minimumFraction = -kSweepExtension;
    const SweepFraction maximumFraction = kSweepOne + kSweepExtension;
    const Fx queryX = proximityFallback ? from[0] : middleX;
    const Fx queryZ = proximityFallback ? from[2] : middleZ;

    for (const UnitIndex slot : store.space().candidates(queryX, queryZ, reach)) {
        // `C-088`'s friendly-fire channel: a redirected missile's Lua flips
        // `CollideFriendly`, so the sweep admits every live owned unit — the
        // source side included — rather than only hostiles.
        if (shot.friendlyFire
                ? (slot >= store.health().size() || !store.health()[slot].alive()
                   || armyFor(armyAt(store, slot), armies) == nullptr)
                : !shootable(shot.firedByArmy, store, slot, armies)) {
            continue;
        }
        if (slot >= transforms.size() || slot >= motion.size()) {
            continue;
        }

        // An active shield is its own swept collision primitive. It is considered
        // before the owner's body and is deliberately independent of unit target layers: the
        // native shield primitive occupies its own collision layer (`C-169`).
        if (!proximityFallback && catalog != nullptr && !penetratesShield(shot)) {
            const UnitCatalog::ShieldInfo& shield = shieldFor(store, *catalog, slot);
            if (shield.exists() && store.health()[slot].shield.active()
                && !store.scriptBitDisabledAt(slot, 0)) {
                const std::array<Fx, 3> centre = shieldCentre(shield, transforms[slot]);
                const std::optional<SweepFraction> hit = segmentShieldEntry(
                    from, to, shield, centre, minimumFraction, maximumFraction);
                if (hit && (!best || *hit < best->fraction)) {
                    best = SweptHit{
                        .slot = slot,
                        .fraction = *hit,
                        .proximityFallback = false,
                        .shield = true,
                    };
                }
            }
        }
        if (slot >= motion.size()
            || ((static_cast<std::uint8_t>(shot.targetLayers)
                 & static_cast<std::uint8_t>(motion[slot].airborne
                                                 ? unitdef::TargetLayerMask::Air
                                                 : unitdef::TargetLayerMask::Surface))
                == 0)) {
            continue;
        }
        const Fx radius = motion[slot].radiusElmos;
        if (radius <= Fx{}) {
            continue;
        }
        const std::array<Fx, 3> feet{
            transforms[slot].x, transforms[slot].y, transforms[slot].z};
        Fx height = catalog != nullptr ? catalog->intel(store.typeAt(slot)).eyeHeight : Fx{};
        if (height <= Fx{}) {
            height = radius * Fx::fromInt(2);
        }
        // `C-204`: a torpedo is an ordinary projectile pinned 0.08 elmos under
        // the waterline (`TANAnglerTorpedo01_proj.bp` `StayUnderwater`, retail
        // `0x006a2f31` `pos.y = min(pos.y, waterY - 0.01)`). That running depth
        // sits below a surfaced hull's feet, so a box starting at the feet lets
        // the torpedo sail under. A floating hull's volume reaches below the
        // waterline to meet the shot — the box drops one clamp depth deeper for
        // surface-water units only — and a SUBMERGED hull's volume reaches up
        // to the rail it rides under: the box top runs to the shot's running
        // depth (`waterY - clamp`) for `stayUnderwater` shots, so the anti-sub
        // weapon meets its primary target. Land hulls are untouched.
        const Fx footY = motion[slot].surfaceWater && shot.stayUnderwater
                             ? feet[1] - kStayUnderwaterClampElmos - Fx::fromRaw(1)
                             : feet[1];
        const bool submergedTarget = motion[slot].submersible && motion[slot].submerged;
        // A `stayUnderwater` rider never flies above `waterY - clamp`; a
        // level rider's endpoint IS the rail and a climber's is clamped to
        // it before the sweep, so the endpoint tops the box at the rail
        // without reaching into dry flight.
        const Fx boxTop = submergedTarget && shot.stayUnderwater
                              ? std::max(feet[1] + height, shot.position[1])
                              : feet[1] + height;
        const std::array<Fx, 3> minimum{feet[0] - radius, footY, feet[2] - radius};
        const std::array<Fx, 3> maximum{feet[0] + radius, boxTop, feet[2] + radius};
        std::optional<SweepFraction> hit;
        if (proximityFallback) {
            if (sphereBoxOverlap(from, minimum, maximum, kFxOne, false)) {
                hit = SweepFraction{0};
            }
        } else {
            hit = segmentBoxEntry(
                from, to, minimum, maximum, minimumFraction, maximumFraction);
        }
        if (hit && (!best || *hit < best->fraction)) {
            best = SweptHit{
                .slot = slot,
                .fraction = *hit,
                .proximityFallback = proximityFallback,
                .shield = false,
            };
        }
    }
    return best;
}

/// First place a flight segment enters terrain. Grid-line cuts keep every interval inside one
/// bilinear height-field cell. Along a straight segment that surface's clearance is quadratic,
/// so its endpoints and stationary point are enough to prove whether the shot crossed it.
[[nodiscard]] std::optional<SweepFraction> terrainEntry(
    std::array<Fx, 3> from, std::array<Fx, 3> to, const Terrain& terrain) noexcept {
    const auto clearanceAt = [&](SweepFraction fraction) {
        const Fx x = interpolateSweep(from[0], to[0], fraction);
        const Fx y = interpolateSweep(from[1], to[1], fraction);
        const Fx z = interpolateSweep(from[2], to[2], fraction);
        return y - terrain.heightAt(x, z);
    };
    if (clearanceAt(SweepFraction{}) <= Fx{}) {
        return SweepFraction{};
    }

    std::vector<SweepFraction> cuts{SweepFraction{}, kSweepOne};
    const auto addCuts = [&](Fx start, Fx finish, int squares) {
        const Fx delta = finish - start;
        if (delta == Fx{}) {
            return;
        }
        constexpr FxRaw squareRaw = Fx::fromInt(rm::kSquareSize).raw();
        const auto gridFloor = [](Fx coordinate) {
            int cell = coordinate.raw() / squareRaw;
            if (coordinate.raw() < 0 && coordinate.raw() % squareRaw != 0) {
                --cell;
            }
            return cell;
        };
        const int first =
            std::clamp(gridFloor(std::min(start, finish)) + 1, 0, squares);
        const int last = std::clamp(gridFloor(std::max(start, finish)), 0, squares);
        for (int line = first; line <= last; ++line) {
            const Fx boundary = Fx::fromInt(line * rm::kSquareSize);
            const SweepFraction fraction =
                ((FxWide{boundary.raw()} - start.raw()) * kSweepOne) / delta.raw();
            if (fraction > SweepFraction{} && fraction < kSweepOne) {
                cuts.push_back(fraction);
            }
        }
    };
    addCuts(from[0], to[0], terrain.field().squaresX);
    addCuts(from[2], to[2], terrain.field().squaresZ);
    std::ranges::sort(cuts);
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());

    const Fx two = Fx::fromInt(2);
    const auto firstRoot = [&](SweepFraction clear, SweepFraction blocked) {
        // Terrain and entity hits must use the same time precision. Returning the first Q31
        // blocked sample keeps a body one position raw unit behind the surface behind it.
        while (blocked - clear > 1) {
            const SweepFraction middle = clear + (blocked - clear) / 2;
            if (clearanceAt(middle) > Fx{}) {
                clear = middle;
            } else {
                blocked = middle;
            }
        }
        return blocked;
    };

    for (std::size_t i = 1; i < cuts.size(); ++i) {
        const SweepFraction begin = cuts[i - 1];
        const SweepFraction end = cuts[i];
        const Fx atBegin = clearanceAt(begin);
        if (atBegin <= Fx{}) {
            return begin;
        }

        const SweepFraction middle = begin + (end - begin) / 2;
        const Fx atMiddle = clearanceAt(middle);
        const Fx atEnd = clearanceAt(end);

        // q(u) = a*u^2 + b*u + q(0), reconstructed at u = 0, 1/2 and 1.
        const Fx a = two * (atEnd + atBegin - two * atMiddle);
        const Fx b = atEnd - atBegin - a;
        if (a > Fx{}) {
            const Fx stationary = -b / (two * a);
            if (stationary > Fx{} && stationary < kFxOne) {
                const SweepFraction fraction = begin + roundShift(
                    FxWide{end - begin} * stationary.raw(), kFxFractionalBits);
                if (clearanceAt(fraction) <= Fx{}) {
                    return firstRoot(begin, fraction);
                }
            }
        }
        if (atEnd <= Fx{}) {
            return firstRoot(begin, end);
        }
    }
    return std::nullopt;
}
/// `weapon.lua: SetOnTransport` disables a cargo weapon unless the CARGO's
/// own `Transport.CanFireFromTransport` is set (UEL0106's Transport block).
/// Tractor-claw victims keep the old silence: the sentinel bone is script
/// cargo, not a transport lift.
[[nodiscard]] bool cargoMayFireFromRack(const UnitStore& store, const UnitCatalog& catalog,
                                        UnitIndex slot) noexcept {
    if (store.attachmentBonesOf(store.idAt(slot)).parent == UnitStore::kTractorAttachBone) {
        return false;
    }
    const unitdef::UnitDef* def = catalog.def(store.typeAt(slot));
    return def != nullptr && def->transport.canFireFromTransport;
}

} // namespace

Fx projectileGravityPerTickSquared(TickRate rate) noexcept {
    // Per second squared -> per tick squared: divide by the rate twice. `perTick` does it
    // once; `fromRatio(1, ticksPerSecond)` does it again.
    return rate.perTick(kProjectileGravityElmosPerSecond2)
           * Fx::fromRatio(1, static_cast<std::int32_t>(rate.ticksPerSecond()));
}

std::array<Fx, 3> positionOf(const Transform& transform) noexcept {
    return {transform.x, transform.y, transform.z};
}

Fx groundDistanceElmos(std::array<Fx, 3> from, std::array<Fx, 3> to) noexcept {
    return fxHypot(to[0] - from[0], to[2] - from[2]);
}

namespace {

/// Retail's range/arc classification, `0x006dc5c0` (`C-167`). Lower is better.
///
/// **0** in range and within the arc; **1** inside the minimum radius; **2** outside the
/// firing arc; **3** out of maximum range *or* beyond the weapon's height reach — the engine
/// folds "too far" and "cannot elevate" into one class, so a weapon that cannot look up
/// treats a target above it as unreachable rather than merely distant.
///
/// Distance is 2-D and squared, ignoring Y, exactly as the engine computes it.
enum class ReachClass : int { InRange = 0, TooClose = 1, OutsideArc = 2, CannotReach = 3 };

// Retail initializes an unidentified radar contact's priority row to this sentinel (`C-158`):
// it remains acquirable but loses every authored row and compares by score against other blips.
constexpr std::size_t kUnidentifiedPriorityRow = 9999;

[[nodiscard]] ReachClass classifyReach(const unitdef::Weapon& weapon, Fx groundDistance,
                                        Fx heightDifference, std::optional<Brad> heading = std::nullopt,
                                        std::optional<Brad> targetBearing = std::nullopt,
                                        std::optional<Fx> maxRange = std::nullopt) noexcept {
    if (groundDistance > maxRange.value_or(weapon.maxRange)) {
        return ReachClass::CannotReach;
    }
    // Zero means unlimited: no shipped weapon states 0, and a literal zero would stop every
    // weapon shooting anything not exactly level with it.
    if (weapon.maxHeightDifference > Fx{} && heightDifference > weapon.maxHeightDifference) {
        return ReachClass::CannotReach;
    }
    if (groundDistance <= weapon.minRange) {
        return ReachClass::TooClose;
    }
    if (heading && targetBearing && weapon.arcRangeBrads < unitdef::kHalfTurnBrads) {
        const Brad arcCentre = static_cast<Brad>(static_cast<std::uint16_t>(*heading)
                                                 + static_cast<std::uint16_t>(weapon.arcCentreBrads));
        if (headingError(arcCentre, *targetBearing)
            > static_cast<std::uint32_t>(weapon.arcRangeBrads)) {
            return ReachClass::OutsideArc;
        }
    }
    return ReachClass::InRange;
}

/// Whether the active order is an explicit Attack, even when its target has gone stale.
///
/// A stale explicit order must hold fire rather than fall through into automatic acquisition.
/// That separation also keeps player intent from consulting automatic-target state.
[[nodiscard]] bool hasExplicitAttackOrder(UnitIndex slot, const UnitStore& store) noexcept {
    const std::span<const CommandQueue> orders = store.orders();
    return slot < orders.size() && orders[slot].active() != nullptr
           && orders[slot].active()->kind() == CommandKind::Attack;
}

/// The live entity target an active Attack order explicitly forces, if it has one.
///
/// An entity-target Attack is distinct from automatic acquisition: the command has already
/// The firer-side water gates (`C-321`, `C-327`) — retail's `UnitWeapon::CanFire`
/// checks at `0x6db78b`–`0x6db829`. `isAbove = firerY > elevation` compares the
/// firer's Y against the firer's OWN `Physics.Elevation` datum (default −10000
/// ogrids, `UnitDef::waterGateElevationElmos`), never the waterline: a unit with
/// no authored `Elevation` is always "above" and `BelowWaterFireOnly` can never
/// fire for it. The `FlyInWater` reject is a SEPARATE waterline test (`C-327`):
/// an Air-layer unit below the water plane cannot fire unless the blueprint
/// lets it fly under water — it does not depend on the elevation datum, so an
/// aircraft cruising at exactly its authored `Elevation` is unaffected.
[[nodiscard]] bool firerWaterGateOpen(const unitdef::Weapon& weapon,
                                      const unitdef::UnitDef& def, Fx firerY,
                                      bool firerAirborne,
                                      bool firerBelowWater) noexcept {
    if (firerAirborne && firerBelowWater && !def.airFlyInWater) {
        return false;  // C-327: submerged aircraft cannot fire
    }
    const Fx elevation = fxFromFloat(def.waterGateElevationElmos);
    const bool isAbove = firerY > elevation;
    if (!isAbove && weapon.aboveWaterFireOnly) {
        return false;
    }
    if (isAbove && weapon.belowWaterFireOnly) {
        return false;
    }
    return true;
}

/// The Y retail's `CanFire` gate actually reads (`0x6dbdb0`): the WEAPON BONE's
/// world Y — `weapon+0xa8` picks the bone, and the returned vector's `+4` is
/// its Y. This sim has no bone list, so the stand-in is the same one the
/// sight model uses for "where the hardware sits": the collision-box top
/// (`UnitDef::sizeYElmos`, the Fatboy's 12 elmos against its 8-elmo datum),
/// falling back to the mesh top when the blueprint states no `SizeY`. Reading
/// the origin instead puts every authored-`Elevation` unit under its own
/// datum — a Fatboy standing on flat ground could never fire.
[[nodiscard]] Fx weaponGateFirerY(const unitdef::UnitDef& def, Fx originY) noexcept {
    const Fx boneHeight = fxFromFloat(def.sizeYElmos > 0.0f ? def.sizeYElmos
                                                          : def.meshHeightElmos);
    return originY + boneHeight;
}

/// The target-side water gates (`C-322`), evaluated ONLY for Seabed-layer
/// candidates — a ground unit under water, never a submerged sub (the Sub
/// layer is not Seabed, so the flags are inert against it). The candidate's Y
/// is tested against its own `Physics.Elevation` datum; retail tests the bone
/// Ys, and the origin is the one bone this sim always has. With the −10000
/// default every seabed unit reads "above", so `AboveWaterTargetsOnly` passes
/// and `BelowWaterTargetsOnly` can never pass.
[[nodiscard]] bool passesWaterTargetGate(const unitdef::Weapon& weapon,
                                         const unitdef::UnitDef* targetDef,
                                         bool seabed, Fx targetY) noexcept {
    if (!seabed || (!weapon.aboveWaterTargetsOnly && !weapon.belowWaterTargetsOnly)) {
        return true;
    }
    const Fx elevation = fxFromFloat(
        targetDef != nullptr ? targetDef->waterGateElevationElmos
                             : -80000.0f);  // retail's −10000-ogrid default
    const bool isAbove = targetY > elevation;
    if (weapon.aboveWaterTargetsOnly && !isAbove) {
        return false;
    }
    if (weapon.belowWaterTargetsOnly && isAbove) {
        return false;
    }
    return true;
}

/// named its desired target, so it must not be replaced by a nearer hostile at fire time.
[[nodiscard]] std::optional<UnitId> explicitAttackTarget(UnitIndex slot,
                                                          const UnitStore& store) noexcept {
    const std::span<const CommandQueue> orders = store.orders();
    if (slot >= orders.size()) {
        return std::nullopt;
    }
    const QueuedCommand* order = orders[slot].active();
    if (!hasExplicitAttackOrder(slot, store) || !store.alive(order->target())) {
        return std::nullopt;
    }
    return order->target();
}

[[nodiscard]] bool passesTargetRestrictions(const unitdef::Weapon& weapon,
                                            const unitdef::UnitDef& candidate);

/// Whether an explicit Attack's target passes the same fire gates as an acquired target,
/// including a Seen contact when fog of war is active.
[[nodiscard]] bool canShootExplicitTarget(UnitId target, std::array<Fx, 3> from, int fromArmy,
                                           const unitdef::Weapon& weapon,
                                           const UnitStore& store,
                                           std::span<const Army> armies,
                                           const UnitCatalog& catalog,
                                           const Intel* intel, std::optional<bool> sourceSubmerged,
                                           UnitIndex shooter) noexcept {
    if (!shootable(fromArmy, store, target.index, armies)) {
        return false;
    }
    if (store.doNotTarget(target)) {
        return false;  // C-131 state bit 34, C-157 reject step 12: protected hulls are not shot
    }
    const std::span<const MoveState> motion = store.motion();
    if (target.index >= motion.size() || motion[target.index].attached
        || !weapon.canTarget(motion[target.index].airborne,
            motion[target.index].submersible && motion[target.index].submerged, sourceSubmerged)) {
        return false;
    }
    const unitdef::UnitDef* targetDef = catalog.def(store.typeAt(target.index));
    if (targetDef != nullptr && targetDef->hasCategory("BENIGN")) {
        return false;
    }
    if (targetDef != nullptr && !passesTargetRestrictions(weapon, *targetDef)) {
        return false;
    }
    // C-322: the target-side water gate applies to Seabed-layer candidates
    // only — a submerged sub is the Sub layer and passes untouched.
    if (!passesWaterTargetGate(weapon, targetDef, motion[target.index].seabed,
                               store.transforms()[target.index].y)) {
        return false;
    }
    if (intel != nullptr) {
        const Army* mine = armyFor(fromArmy, armies);
        if (mine == nullptr
            || contactKindForUnit(mine->alliance, target.index, store, catalog, armies, *intel)
                   != ContactKind::Seen) {
            return false;
        }
    }
    const Transform& transform = store.transforms()[target.index];
    const std::array<Fx, 3> to = positionOf(transform);
    const Fx heightDifference = to[1] > from[1] ? to[1] - from[1] : from[1] - to[1];
    const ReachClass reach = classifyReach(weapon, groundDistanceElmos(from, to), heightDifference,
                                           std::nullopt, std::nullopt,
                                           weaponMaxRangeFor(store, catalog, shooter, weapon));
    return reach != ReachClass::CannotReach && reach != ReachClass::TooClose;
}

/// Automatic acquisition keeps its selected UnitId and truth-based rank. Only the muzzle's
/// point of aim is uncertain: a radar-only contact aims at its deterministic blip, a seen
/// one at the true position. EITHER is then led — retail leads with the target's real
/// velocity unconditionally (`C-171`: two Newton iterations of `targetPos + targetVel·t`),
/// so the blip's contribution is positional error, never a hidden step. A shot at a led
/// blip lands at the predicted true point displaced by the blip's own wander — radar fire
/// is a bit less certain than sighted fire, which is the whole point of the model.

[[nodiscard]] std::array<Fx, 3> automaticProjectileAimPosition(
    UnitId target, std::array<Fx, 3> from, int fromArmy, const unitdef::Weapon& weapon,
    Fx muzzlePerTick, const UnitStore& store, const UnitCatalog& catalog,
    std::span<const Army> armies, const Intel* intel, TickIndex tick, TickRate rate) noexcept {
    const std::array<Fx, 3> position = positionOf(store.transforms()[target.index]);
    std::array<Fx, 3> aim = position;
    if (intel != nullptr) {
        const Army* mine = armyFor(fromArmy, armies);
        // A sonar contact is never sighted (`C-490`: sonar sets RECON_Sonar,
        // never LOSNow), so its muzzle inherits the same blip uncertainty
        // radar fire already uses — truth never enters the shot (96 elmos
        // per `LosHandler.h:322`).
        const std::optional<ContactKind> kind =
            mine != nullptr ? contactKindForUnit(mine->alliance, target.index, store, catalog, armies,
                                                 *intel)
                            : std::nullopt;
        if (kind == ContactKind::Radar || kind == ContactKind::Sonar) {
            const auto [x, z] = radarBlipPosition(target, position[0], position[2], tick, rate);
            aim = {x, position[1], z};
        }
    }
    // A beam is hitscan: it arrives now and never chases flight, so it lays
    // at the unled blip (`C-277` family) — truth for sightings. Projectile
    // logic below is untouched.
    if (weapon.beam) {
        (void)from;
        (void)muzzlePerTick;
        return aim;
    }
    if (!weapon.leadTarget) {
        return aim;
    }
    const MoveState& motion = store.motion()[target.index];
    return leadUnitPosition(from, aim, motion.stepX, motion.stepZ, muzzlePerTick);
}

/// Which priority row a candidate matches, or `npos` for none.
///
/// The row index is retail's one true lexicographic sort key (`C-157`): a row-0 match beats a
/// row-1 match however far away it is.
///
[[nodiscard]] std::size_t priorityRow(const unitdef::Weapon& weapon,
                                       const unitdef::UnitDef& candidate) {
    if (weapon.targetPriorities.empty()) {
        return std::numeric_limits<std::size_t>::max();
    }
    for (std::size_t row = 0; row < weapon.targetPriorities.size(); ++row) {
        if (unitdef::matchesExpression(
                unitdef::CategoryExpression{weapon.targetPriorities[row]}, candidate)) {
            return row;
        }
    }
    return std::numeric_limits<std::size_t>::max();
}

/// Whether a candidate survives the weapon's category restrictions. This intentionally uses the
/// common expression matcher: restrictions have the same AND-within, OR-across semantics as the
/// other FA category expressions rather than treating their text as special targeting layers.
[[nodiscard]] bool passesTargetRestrictions(const unitdef::Weapon& weapon,
                                            const unitdef::UnitDef& candidate) {
    if (weapon.targetRestrictOnlyAllow
        && !unitdef::matchesExpression(
            unitdef::CategoryExpression{*weapon.targetRestrictOnlyAllow}, candidate)) {
        return false;
    }
    return !weapon.targetRestrictOnlyDisallow
           || !unitdef::matchesExpression(
               unitdef::CategoryExpression{*weapon.targetRestrictOnlyDisallow}, candidate);
}

/// Retail's `UnitWeapon::CanFire` ANDs `HasSiloAmmo` (ART-E001 `0x006E01D9`), reached from
/// Lua's `OnGotTarget` early return for counted weapons (ART-S010
/// `lua/sim/defaultweapons.lua:416`): a counted weapon fires only while its slot holds
/// ammunition. A counted weapon with NO silo record still fires — `HasSiloAmmo` is true
/// when the unit has no silo object (`C-085`).
[[nodiscard]] bool siloGateOpen(const UnitId owner, const unitdef::Weapon& weapon,
                                std::span<const SiloAmmo> siloAmmo) noexcept {
    if (!weapon.countedProjectile) {
        return true;
    }
    const std::uint8_t slot = static_cast<std::uint8_t>(weapon.nukeWeapon);
    for (const SiloAmmo& ammo : siloAmmo) {
        if (ammo.owner == owner && ammo.slot == slot) {
            return ammo.stored > 0;
        }
    }
    return true;
}

/// The `C-085` accounting in our call shape: the launch above creates the projectile
/// FIRST (ART-S010 `defaultweapons.lua:582`ff), and this guarded consume follows it.
void consumeSiloAmmo(const UnitId owner, const unitdef::Weapon& weapon,
                     std::span<SiloAmmo> siloAmmo) noexcept {
    if (!weapon.countedProjectile) {
        return;
    }
    const std::uint8_t slot = static_cast<std::uint8_t>(weapon.nukeWeapon);
    for (SiloAmmo& ammo : siloAmmo) {
        if (ammo.owner == owner && ammo.slot == slot && ammo.stored > 0) {
            --ammo.stored;
            return;
        }
    }
}

} // namespace

/// A barrel waiting on its reload tracks the same estimate the shot will use — a radar or
/// sonar contact's blip, truth for a sighting or with no intel. Unled: the ring lays on
/// the contact, it does not lead it (`C-277` counter-intel family; blip error per `LosHandler.h:322`, 96 elmos).
[[nodiscard]] std::array<Fx, 3> automaticTrackPosition(
    UnitId target, int fromArmy, const UnitStore& store, const UnitCatalog& catalog,
    std::span<const Army> armies, const Intel* intel, TickIndex tick, TickRate rate) noexcept {
    const std::array<Fx, 3> position = positionOf(store.transforms()[target.index]);
    if (intel != nullptr) {
        const Army* mine = armyFor(fromArmy, armies);
        if (mine != nullptr) {
            const std::optional<ContactKind> kind = contactKindForUnit(
                mine->alliance, target.index, store, catalog, armies, *intel);
            if (kind == ContactKind::Radar || kind == ContactKind::Sonar) {
                const auto [x, z] = radarBlipPosition(target, position[0], position[2], tick, rate);
                return {x, position[1], z};
            }
        }
    }
    return position;
}

std::optional<UnitId> nearestTarget(std::array<Fx, 3> from, int fromArmy,
                                      UnitIndex shooter,
                                      const unitdef::Weapon& weapon, const UnitStore& store,
                                      std::span<const Army> armies, const Intel* intel,
                                      const UnitCatalog* catalog, std::optional<Brad> heading,
                                      std::optional<UnitId> incumbent,
                                      const PlayableRect* playableRect,
                                      std::span<const WorkClaim> claims,
                                      std::optional<bool> sourceSubmerged, TickIndex tick,
                                      TickRate rate, TargetFocus focus,
                                      std::optional<Brad> aimBearing) {
    // The enhancement gate needs the shooter's def, so it is asked only when a
    // catalog came along; a catalog-less caller gets the def-level answer,
    // which is the only one it could check anyway.
    const bool fires = catalog != nullptr
        ? weaponFiresFor(store, *catalog, shooter, weapon)
        : (weapon.fires() && !weapon.targetsProjectiles);
    if (!fires || weapon.targetPriorities.empty()) {
        return std::nullopt;
    }

    const std::span<const Transform> transforms = store.transforms();
    const std::span<const MoveState> motion = store.motion();

    struct Candidate {
        UnitIndex slot;
        ReachClass reach;
        std::size_t row;
        std::uint64_t score;
    };

    const auto classifyCandidate = [&](UnitIndex slot) -> std::optional<Candidate> {
        if (slot >= transforms.size()
            || (playableRect != nullptr
                && !playableRect->contains(positionOf(transforms[slot])))) {
            return std::nullopt;
        }
        if (!shootable(fromArmy, store, slot, armies)) {
            return std::nullopt;
        }
        // C-157's exemption, in retail's place: step 11, ahead of DoNotTarget. A unit an
        // own-side engineer is un-building is not shot, whatever its priority row, and the
        // incumbent passes through here too, so it is dropped the tick the reclaim begins.
        for (const WorkClaim& claim : claims) {
            if (claim.target != slot) continue;
            const bool ownSide = claim.workerArmy == fromArmy
                || (claim.workerArmy >= 0 && fromArmy >= 0
                    && static_cast<std::size_t>(claim.workerArmy) < armies.size()
                    && static_cast<std::size_t>(fromArmy) < armies.size()
                    && allied(armies[static_cast<std::size_t>(claim.workerArmy)],
                              armies[static_cast<std::size_t>(fromArmy)]));
            if (ownSide) return std::nullopt;
        }
        if (store.doNotTarget(store.idAt(slot))) {
            return std::nullopt;
        }
        if (slot >= motion.size() || motion[slot].attached
            || !weapon.canTarget(motion[slot].airborne,
                motion[slot].submersible && motion[slot].submerged, sourceSubmerged)) {
            // An attached unit rides its carrier's hull — guns shoot the transport,
            // not the cargo racked under it (retail's transport invulnerability).
            return std::nullopt;
        }
        const unitdef::UnitDef* def = catalog != nullptr ? catalog->def(store.typeAt(slot))
                                                           : nullptr;
        if (def != nullptr && def->hasCategory("BENIGN")) {
            return std::nullopt;
        }
        if (def != nullptr && !passesTargetRestrictions(weapon, *def)) {
            return std::nullopt;
        }
        // C-322: the target-side water gate applies to Seabed-layer candidates
        // only — a submerged sub is the Sub layer and passes untouched.
        if (!passesWaterTargetGate(weapon, def, motion[slot].seabed,
                                   transforms[slot].y)) {
            return std::nullopt;
        }
        bool prioritiesApply = true;
        std::optional<ContactKind> contact;
        if (intel != nullptr) {
            const Army* mine = armyFor(fromArmy, armies);
            if (mine == nullptr || catalog == nullptr) {
                return std::nullopt;
            }
            contact = contactKindForUnit(mine->alliance, slot, store, *catalog, armies, *intel);
            if (!contact
                || (*contact != ContactKind::Seen && *contact != ContactKind::Radar
                    && *contact != ContactKind::Sonar)) {
                return std::nullopt;
            }
            // A beam is hitscan, not ballistic: it acquires a blip-only contact
            // like any automatic weapon (`C-277` family) and lays its endpoint
            // at the same deterministic blip the score used — truth never
            // enters. Damage still lands on the acquired hull directly.
            // A sonar contact is acquirable exactly where its target swims: a
            // submerged hull needs a weapon that reaches underwater, while a
            // surfaced one takes the ordinary layer checks above.
            if (*contact == ContactKind::Sonar
                && motion[slot].submersible && motion[slot].submerged
                && !weapon.canTarget(false, true, sourceSubmerged)) {
                return std::nullopt;
            }
            prioritiesApply = *contact == ContactKind::Seen
                           || intel->hasSeenEver(mine->alliance, store.idAt(slot));
        }

        // The player's target focus (#15809) narrows the authored set on
        // identified contacts — the same rule `prioritiesApply` states: a blip
        // the side has never seen cannot be filtered on what it is, because
        // nothing honest knows yet.
        if (prioritiesApply
            && (focus == TargetFocus::AirOnly || focus == TargetFocus::EconomyOnly)) {
            const char* category = focus == TargetFocus::AirOnly ? "AIR" : "ECONOMIC";
            if (def == nullptr || !def->hasCategory(category)) {
                return std::nullopt;
            }
        }

        // A blip-only contact competes at its deterministic blip, the same estimate
        // the muzzle aims with — truth never enters the score, the rank, or the
        // reach check. Identity is untouched: the candidate that wins is still
        // this slot's UnitId.
        Fx candidateX = transforms[slot].x;
        Fx candidateZ = transforms[slot].z;
        if (contact == ContactKind::Radar || contact == ContactKind::Sonar) {
            const auto blip =
                radarBlipPosition(store.idAt(slot), candidateX, candidateZ, tick, rate);
            candidateX = blip[0];
            candidateZ = blip[1];
        }
        const Fx dx = candidateX - from[0];
        const Fx dz = candidateZ - from[2];
        const Fx distance = fxHypot(dx, dz);
        const Fx dy = transforms[slot].y > from[1] ? transforms[slot].y - from[1]
                                                    : from[1] - transforms[slot].y;
        const std::array<Fx, 3> aimAt{candidateX, transforms[slot].y, candidateZ};
        const ReachClass reach = classifyReach(weapon, distance, dy, heading,
                                                bearingTo(from, aimAt),
                                                weaponMaxRangeFor(store, *catalog, shooter, weapon));
        if (reach == ReachClass::CannotReach || reach == ReachClass::TooClose) {
            return std::nullopt;
        }

        std::size_t row = !prioritiesApply ? kUnidentifiedPriorityRow
                         : def != nullptr  ? priorityRow(weapon, *def)
                                           : 0;
        if (row == std::numeric_limits<std::size_t>::max()) {
            return std::nullopt;
        }
        // Snipe is a preference, not a filter: a high-tier contact is promoted
        // to row 0 — the unconditional win, ahead of any distance — while
        // everything else keeps its authored order one rung down.
        if (focus == TargetFocus::Snipe && prioritiesApply && def != nullptr
            && (def->hasCategory("TECH3") || def->hasCategory("EXPERIMENTAL")
                || def->hasCategory("COMMAND"))) {
            row = 0;
        } else if (focus == TargetFocus::Snipe && prioritiesApply) {
            ++row;
        }

        // `C-092`/`C-493`: the score is not always distance. A turreted or
        // `SlavedToBody` weapon answers "least slew" — retail's weighted dot
        // product against the current aim direction — so its score is the
        // angular error to the candidate, scaled by distance to keep the
        // ordering total. A candidate dead ahead scores zero and wins
        // outright, which is exactly "prefers what it is already pointing at".
        const bool aimMode = aimBearing && (weapon.turreted || weapon.slavedToBody);
        std::uint64_t score;
        if (aimMode) {
            const std::uint32_t slew =
                headingError(*aimBearing, bearingTo(from, aimAt));
            score = static_cast<std::uint64_t>(distance.raw())
                    * static_cast<std::uint64_t>(slew);
        } else {
            const FxWide dxRaw = dx.raw();
            const FxWide dzRaw = dz.raw();
            score = static_cast<std::uint64_t>(dxRaw * dxRaw)
                  + static_cast<std::uint64_t>(dzRaw * dzRaw);
        }
        // `C-493` (`0x005de95c`-`0x005de988`): the reach-class penalty applies
        // only when `AutoInitiateAttackCommand` is unset (`[[weapon+0x48]+0x4c]`),
        // and is mode-dependent — distance mode MULTIPLIES by 4.0 (`mulss`,
        // `0x00e4d3e0`) while aim mode ADDS 4.0 (`addss`, same constant).
        if (reach != ReachClass::InRange && !weapon.autoInitiateAttackCommand) {
            if (aimMode) {
                score += 4;
            } else {
                score *= 4;
            }
        }
        return Candidate{.slot = slot, .reach = reach, .row = row, .score = score};
    };

    // An incumbent is evaluated before the grid walk, so insertion order cannot dislodge it on
    // an equal score. The same predicate clears stale, dead, invisible, restricted, or
    // out-of-range handles by declining to seed the comparison.
    std::optional<Candidate> best;
    if (incumbent && store.alive(*incumbent)) {
        best = classifyCandidate(incumbent->index);
    }

    // THE GRID, rather than every slot in the store (§7 P5.2). The query radius is the
    // weapon's own reach, so a scan that used to be over every unit in the match is now
    // over the handful within range — widened by the blip wander while intel is active,
    // so a contact just outside the disc can still compete from inside it. The
    // per-candidate reach check below still decides on blip coordinates; `minRange` is
    // still applied there, because a dead zone is a hole in the middle of the disc and
    // not a smaller disc.
    const Fx baseRange = weaponMaxRangeFor(store, *catalog, shooter, weapon);
    const Fx queryRange = intel != nullptr ? baseRange + Fx::fromInt(kRadarErrorElmos)
                                           : baseRange;
    const bool hasIncumbent = best.has_value();
    for (const UnitIndex slot : store.space().within(from[0], from[2], queryRange)) {
        const std::optional<Candidate> candidate = classifyCandidate(slot);
        if (!candidate) {
            continue;
        }
        // `C-091` (`0x005de9f9`-`0x005dea7f`): selection orders (class, row,
        // score, incumbency) — a candidate whose class is worse than the
        // INCUMBENT's is dropped outright, before row or score are compared.
        // Fresh challengers compare among themselves by row then score only:
        // the gate is incumbent-relative, not a running best-class filter.
        if (hasIncumbent && best && candidate->reach > best->reach) {
            continue;
        }
        if (!best || candidate->row < best->row
            || (candidate->row == best->row && candidate->score < best->score)) {
            best = candidate;
        }
    }

    if (!best) {
        return std::nullopt;
    }
    return store.idAt(best->slot);
}

Brad bearingTo(std::array<Fx, 3> from, std::array<Fx, 3> to) noexcept {
    // The axis order IS the convention: measured from +Z toward +X, which is what the vertex
    // shader does with a yaw. `fxBearing` takes its arguments in the same order so the
    // convention lives in one signature rather than in comments at every call.
    return fxBearing(to[0] - from[0], to[2] - from[2]);
}

std::uint32_t headingError(Brad from, Brad to) noexcept {
    // Two lines where the float version needed eight. The difference of two `Brad` in 16 bits
    // IS the shortest way round — [-32,768, 32,767) is exactly [-half turn, +half turn) — so
    // the wrapping the loops above did by hand falls out of two's complement.
    const auto signed16 = static_cast<std::int16_t>(static_cast<std::uint16_t>(to)
                                                    - static_cast<std::uint16_t>(from));
    return static_cast<std::uint32_t>(std::abs(static_cast<std::int32_t>(signed16)));
}

bool canFireAt(const unitdef::Weapon& weapon, Brad yaw, Brad bearing) noexcept {
    if (weapon.turreted) {
        return true;
    }
    // Converted once at load — `firingToleranceBradsFromDegrees`, in the unit layer where
    // content's floats belong. The tick only ever compares integers; it used to re-run the
    // degrees→brad lround on every ready shot, which was both wasted work and a float
    // expression the no-float check could not see.
    return static_cast<std::int64_t>(headingError(yaw, bearing))
           <= static_cast<std::int64_t>(weapon.firingToleranceBrads);
}

// --- The turret's own aim -------------------------------------------------------
//
// `aimAtTargets` skips turreted weapons — the hull stays put — so the barrel owes
// its own slew, and the mount UnitCatalog publishes is the geometry it slews on.
// Everything below is fixed point and per tick: `MoveState::turretYaw`/`turretPitch`
// are hashed sim state, the same two scalars the shader applies to the posed bones.
//
// Overflow is the trap to respect: `Fx` saturates near 131k elmos, so every dot or
// cross product runs on NORMALISED vectors, never on elmo positions. The only
// products of raw positions are the projections against a unit axis, which stay at
// position magnitude.

[[nodiscard]] std::array<Fx, 3> fx3Sub(const std::array<Fx, 3>& a,
                                       const std::array<Fx, 3>& b) noexcept {
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

[[nodiscard]] std::array<Fx, 3> fx3Add(const std::array<Fx, 3>& a,
                                       const std::array<Fx, 3>& b) noexcept {
    return {a[0] + b[0], a[1] + b[1], a[2] + b[2]};
}

[[nodiscard]] std::array<Fx, 3> fx3Scale(const std::array<Fx, 3>& v, Fx s) noexcept {
    return {v[0] * s, v[1] * s, v[2] * s};
}

[[nodiscard]] Fx fx3Dot(const std::array<Fx, 3>& a, const std::array<Fx, 3>& b) noexcept {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

[[nodiscard]] std::array<Fx, 3> fx3Cross(const std::array<Fx, 3>& a,
                                         const std::array<Fx, 3>& b) noexcept {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
            a[0] * b[1] - a[1] * b[0]};
}

[[nodiscard]] std::array<Fx, 3> fx3Normalise(const std::array<Fx, 3>& v) noexcept {
    const Fx len = fxHypot(fxHypot(v[0], v[2]), v[1]);
    if (len <= Fx{}) {
        return {};
    }
    return {v[0] / len, v[1] / len, v[2] / len};
}

/// Rodrigues rotation about a unit axis — the same formula the shader's
/// `rotateBuilderAxis` applies, in the sim's own arithmetic.
[[nodiscard]] std::array<Fx, 3> fxRotateAxis(const std::array<Fx, 3>& v,
                                             const std::array<Fx, 3>& axis,
                                             Brad angle) noexcept {
    const Fx c = fxCos(angle);
    const Fx s = fxSin(angle);
    return fx3Add(fx3Add(fx3Scale(v, c), fx3Scale(fx3Cross(axis, v), s)),
                  fx3Scale(axis, fx3Dot(axis, v) * (kFxOne - c)));
}

[[nodiscard]] std::array<Fx, 3> fxRotateAround(const std::array<Fx, 3>& point,
                                               const std::array<Fx, 3>& pivot,
                                               const std::array<Fx, 3>& axis,
                                               Brad angle) noexcept {
    return fx3Add(pivot, fxRotateAxis(fx3Sub(point, pivot), axis, angle));
}

/// Signed angle from `from` to `to` about `axis`, in binary radians — the CORDIC
/// twin of `signedAngle` in BuilderAim.cpp. `axis` is unit length.
[[nodiscard]] std::int32_t signedAngleBrads(const std::array<Fx, 3>& from,
                                            const std::array<Fx, 3>& to,
                                            const std::array<Fx, 3>& axis) noexcept {
    const std::array<Fx, 3> flatFrom =
        fx3Normalise(fx3Sub(from, fx3Scale(axis, fx3Dot(from, axis))));
    const std::array<Fx, 3> flatTo =
        fx3Normalise(fx3Sub(to, fx3Scale(axis, fx3Dot(to, axis))));
    if (flatFrom == std::array<Fx, 3>{} || flatTo == std::array<Fx, 3>{}) {
        return 0;
    }
    // fxBearing(across, along) is atan2 of its arguments in this engine's
    // convention — across is the sin term, so the axis-cross projection goes first.
    return static_cast<std::int16_t>(
        fxBearing(fx3Dot(axis, fx3Cross(flatFrom, flatTo)), fx3Dot(flatFrom, flatTo)));
}

/// The UNSIGNED angle between two directions, in binary radians — atan2 of
/// the cross magnitude over the dot, so no axis is needed when the sign does
/// not matter. Zero-length input reads as zero angle rather than NaN, the
/// same convention `signedAngleBrads` keeps.
[[nodiscard]] std::int32_t angleBetweenBrads(const std::array<Fx, 3>& a,
                                             const std::array<Fx, 3>& b) noexcept {
    const std::array<Fx, 3> na = fx3Normalise(a);
    const std::array<Fx, 3> nb = fx3Normalise(b);
    if (na == std::array<Fx, 3>{} || nb == std::array<Fx, 3>{}) {
        return 0;
    }
    const std::array<Fx, 3> across = fx3Cross(na, nb);
    const Fx sinTerm = fxHypot(fxHypot(across[0], across[2]), across[1]);
    return static_cast<std::int16_t>(fxBearing(sinTerm, fx3Dot(na, nb)));
}

/// Undoes `unitOrient`'s roll/pitch/yaw so a world-space vector lands in model
/// space — the transform a turret aim solve runs in.
[[nodiscard]] std::array<Fx, 3> modelFromHull(const std::array<Fx, 3>& v,
                                              const Transform& self) noexcept {
    const Fx cY = fxCos(self.heading);
    const Fx sY = fxSin(self.heading);
    const Fx cP = fxCos(self.pitch);
    const Fx sP = fxSin(self.pitch);
    const Fx cR = fxCos(self.roll);
    const Fx sR = fxSin(self.roll);
    const std::array<Fx, 3> unyawed{cY * v[0] - sY * v[2], v[1], sY * v[0] + cY * v[2]};
    const std::array<Fx, 3> unpitched{unyawed[0], cP * unyawed[1] + sP * unyawed[2],
                                      -sP * unyawed[1] + cP * unyawed[2]};
    return {cR * unpitched[0] + sR * unpitched[1], -sR * unpitched[0] + cR * unpitched[1],
            unpitched[2]};
}

/// `unitOrient` itself: roll about +Z, pitch about +X, yaw about +Y, in that order.
[[nodiscard]] std::array<Fx, 3> hullFromModel(const std::array<Fx, 3>& v,
                                              const Transform& self) noexcept {
    const Fx cY = fxCos(self.heading);
    const Fx sY = fxSin(self.heading);
    const Fx cP = fxCos(self.pitch);
    const Fx sP = fxSin(self.pitch);
    const Fx cR = fxCos(self.roll);
    const Fx sR = fxSin(self.roll);
    const std::array<Fx, 3> rolled{cR * v[0] - sR * v[1], sR * v[0] + cR * v[1], v[2]};
    const std::array<Fx, 3> pitched{rolled[0], cP * rolled[1] - sP * rolled[2],
                                    sP * rolled[1] + cP * rolled[2]};
    return {cY * pitched[0] + sY * pitched[2], pitched[1], -sY * pitched[0] + cY * pitched[2]};
}

/// The clamped slew goal for the mounted turret: signed brads to rotate the ring
/// and the trunnion by, exactly what `builderAimAt` produces in floats. Both rest
/// references come from the barrel's own line (muzzle − trunnion), the direction
/// rather than the position — the fix the float solver documents for the Titan's
/// side-mounted barrels.
[[nodiscard]] std::pair<std::int32_t, std::int32_t>
mountSolve(const UnitCatalog::TurretMount& mount, const Transform& self,
           const std::array<Fx, 3>& worldTarget) noexcept {
    const std::array<Fx, 3> local =
        modelFromHull(fx3Sub(worldTarget, positionOf(self)), self);
    const std::array<Fx, 3> restDir = fx3Sub(mount.muzzle, mount.pitchPivot);
    // The reference point is the MUZZLE, not either pivot: the barrel direction
    // the solver produces is the direction the shot's launch velocity takes —
    // muzzle to target — so aiming the pose at the pivots would leave a fixed
    // parallax error of the muzzle's lateral offset (~3 degrees on the Titan,
    // whose muzzle sits four elmos off the ring axis). And because yawing the
    // ring MOVES the muzzle, a single pass still leaves ~2 degrees; a second
    // pass from the just-posed muzzle collapses the residual below a brad.
    std::array<Fx, 3> aimFrom = mount.muzzle;
    std::int32_t yaw = 0, pitch = 0;
    for (int pass = 0; pass < 2; ++pass) {
        yaw = std::clamp(
            signedAngleBrads(fx3Normalise(restDir), fx3Sub(local, aimFrom),
                             mount.yawAxis),
            mount.yawMinBrads, mount.yawMaxBrads);
        // Pitch is measured with the ring already turned: undo the chosen yaw,
        // then read the elevation about the trunnion — the inverse of the
        // shader's pitch-then-yaw application.
        const std::array<Fx, 3> turned = fxRotateAround(
            local, mount.yawPivot, mount.yawAxis, static_cast<Brad>(-yaw));
        const std::array<Fx, 3> fromTurned = fxRotateAround(
            aimFrom, mount.yawPivot, mount.yawAxis, static_cast<Brad>(-yaw));
        pitch = std::clamp(
            signedAngleBrads(restDir, fx3Sub(turned, fromTurned),
                             mount.pitchAxis),
            mount.pitchMinBrads, mount.pitchMaxBrads);
        // Pose the muzzle under this pass's answer for the next pass to aim from.
        aimFrom = fxRotateAround(
            fxRotateAround(mount.muzzle, mount.pitchPivot, mount.pitchAxis,
                           static_cast<Brad>(pitch)),
            mount.yawPivot, mount.yawAxis, static_cast<Brad>(yaw));
    }
    return {yaw, pitch};
}

/// The DUAL manipulator's own solve — retail's 'Left' aim controller, which
/// yaws and pitches its own arm bone to put ITS muzzle on the target, inside
/// the frame the ring yaw already chose (`weapon.lua`'s `CreateAimController`
/// triple: 'Torso' plus a 'Right'/'Left' pair per arm). Its yaw range is a
/// twelfth of the ring's — the corridor an arm needs to close the splay, no
/// more. `ringYaw` is the yaw the primary solve just committed, so the arm's
/// answer is expressed in the torso's frame.
[[nodiscard]] std::pair<std::int32_t, std::int32_t>
mountSolveDual(const UnitCatalog::TurretMount& mount, const Transform& self,
               const std::array<Fx, 3>& worldTarget, Brad ringYaw) noexcept {
    const std::array<Fx, 3> local =
        modelFromHull(fx3Sub(worldTarget, positionOf(self)), self);
    const std::array<Fx, 3> inTorso = fxRotateAround(
        local, mount.yawPivot, mount.yawAxis,
        static_cast<Brad>(-static_cast<std::int16_t>(ringYaw)));
    const std::array<Fx, 3> restDir = fx3Sub(mount.muzzle2, mount.pitchPivot2);
    // Same two-pass aim as the primary solve: the arm's own yaw moves its
    // muzzle too, so the second pass aims from the just-posed position.
    std::array<Fx, 3> aimFrom = mount.muzzle2;
    std::int32_t yaw = 0, pitch = 0;
    for (int pass = 0; pass < 2; ++pass) {
        yaw = std::clamp(
            signedAngleBrads(fx3Normalise(restDir), fx3Sub(inTorso, aimFrom),
                             mount.yawAxis),
            mount.yawMinBrads / 12, mount.yawMaxBrads / 12);
        // Then elevation in the arm's own frame: undo its yaw about its trunnion.
        const std::array<Fx, 3> turned = fxRotateAround(
            inTorso, mount.pitchPivot2, mount.yawAxis, static_cast<Brad>(-yaw));
        const std::array<Fx, 3> fromTurned = fxRotateAround(
            aimFrom, mount.pitchPivot2, mount.yawAxis, static_cast<Brad>(-yaw));
        pitch = std::clamp(
            signedAngleBrads(restDir, fx3Sub(turned, fromTurned),
                             mount.pitchAxis2),
            mount.pitchMinBrads, mount.pitchMaxBrads);
        aimFrom = fxRotateAround(
            fxRotateAround(mount.muzzle2, mount.pitchPivot2, mount.pitchAxis2,
                           static_cast<Brad>(pitch)),
            mount.pitchPivot2, mount.yawAxis, static_cast<Brad>(yaw));
    }
    return {yaw, pitch};
}

/// The muzzle's world position under the CURRENT slew — where the shot leaves.
/// `second` selects the dual manipulator's barrel (the `turretMuzzlePhase` bit),
/// which rides the ring AND its own two angles — the order the shader applies.
[[nodiscard]] std::array<Fx, 3> mountMuzzleWorld(const UnitCatalog::TurretMount& mount,
                                                 const Transform& self,
                                                 const MoveState& state,
                                                 bool second) noexcept {
    std::array<Fx, 3> tip = second ? mount.muzzle2 : mount.muzzle;
    tip = fxRotateAround(tip, second ? mount.pitchPivot2 : mount.pitchPivot,
                         second ? mount.pitchAxis2 : mount.pitchAxis,
                         second ? state.turretPitch2 : state.turretPitch);
    if (second) {
        tip = fxRotateAround(tip, mount.pitchPivot2, mount.yawAxis,
                             state.turretYaw2);
    }
    tip = fxRotateAround(tip, mount.yawPivot, mount.yawAxis, state.turretYaw);
    return fx3Add(hullFromModel(tip, self), positionOf(self));
}

/// The trunnion's world position under the CURRENT slew — the bore line's
/// other end. The pivot rides only the ring: rotating it about itself by its
/// own two angles leaves it still, which is what makes the arm's trunnion the
/// ring-posed `pitchPivot2` and no more.
[[nodiscard]] std::array<Fx, 3> mountTrunnionWorld(const UnitCatalog::TurretMount& mount,
                                                   const Transform& self,
                                                   const MoveState& state,
                                                   bool second) noexcept {
    std::array<Fx, 3> pivot = second ? mount.pitchPivot2 : mount.pitchPivot;
    pivot = fxRotateAround(pivot, mount.yawPivot, mount.yawAxis, state.turretYaw);
    return fx3Add(hullFromModel(pivot, self), positionOf(self));
}

/// One slew step toward the goal at the authored per-tick rate, shortest way
/// round — the same wraparound subtraction `headingError` uses. A mount with no
/// authored rate snaps: an unstated slew speed is an instant traverse, not a
/// frozen barrel.
[[nodiscard]] Brad slewBrad(Brad current, std::int32_t goalBrads,
                            std::int32_t perTick) noexcept {
    const Brad goal = static_cast<Brad>(goalBrads);
    if (perTick <= 0) {
        return goal;
    }
    const std::int32_t delta = static_cast<std::int16_t>(
        static_cast<std::uint16_t>(goal) - static_cast<std::uint16_t>(current));
    if (std::abs(delta) <= perTick) {
        return goal;
    }
    return static_cast<Brad>(static_cast<std::uint16_t>(current)
                             + static_cast<std::uint16_t>(delta > 0 ? perTick : -perTick));
}

/// Whether the barrel has arrived — the turret's half of `canFireAt`, which for a
/// turreted weapon asks "is the BORE on the launch line" rather than "is the hull
/// aimed". One composed check on the firing barrel rather than a per-angle one:
/// a ring allowed one slew step short AND an arm allowed one step short stack
/// into several steps of bore error on a retarget (the Titan read 12.9 degrees).
/// Authored `FiringTolerance` sets the baseline. A per-tick floor prevents a
/// chase stall, but never above the visual 3.9-degree ceiling: a fast mount
/// previously fired 12 degrees short in the UEL0303 trial.
[[nodiscard]] bool turretOnTarget(const UnitCatalog::TurretMount& mount,
                                  const Transform& self, const MoveState& state,
                                  const std::array<Fx, 3>& worldTarget,
                                  const unitdef::Weapon& weapon,
                                  const UnitCatalog::WeaponRates& rates,
                                  bool second) noexcept {
    const std::array<Fx, 3> muzzle = mountMuzzleWorld(mount, self, state, second);
    const std::array<Fx, 3> bore =
        fx3Sub(muzzle, mountTrunnionWorld(mount, self, state, second));
    const std::int32_t error =
        angleBetweenBrads(bore, fx3Sub(worldTarget, muzzle));
    // 710 brads = 3.90015 degrees: the user's four-degree rig/launch limit
    // minus a tenth-degree fixed-point margin (360 degrees = 65,536 brads).
    constexpr std::int32_t kMaximumBoreFireErrorBrads = 710;
    const std::int32_t tolerance = std::min(
        kMaximumBoreFireErrorBrads,
        std::max({weapon.firingToleranceBrads, rates.turretYawPerTick,
                  rates.turretPitchPerTick}));
    return error <= tolerance;
}

std::size_t aimAtTargets(UnitStore& store, const UnitCatalog& catalog,
                           std::span<const Army> armies, const Intel* intel,
                           const std::vector<Projectile>* projectiles,
                           const PlayableRect* playableRect, TickIndex tick, TickRate rate,
                           std::span<const WorkClaim> claims, std::span<const SiloAmmo> siloAmmo) {
    const std::span<Transform> transforms = store.transforms();
    const std::span<const MoveState> motion = store.motion();
    const std::span<const Health> healths = store.health();

    // FORK-JOINED per slot (ADR-036/D15): the acquisition queries are read-only
    // over the shared world, and the only write — the hull's heading — lands in
    // the worker's own slots, so no result can depend on which lane ran it.
    // `turned` is summed per range and folded after the join for the same reason.
    std::atomic<std::size_t> turned{0};
    rm::parallelFor(
        std::min(transforms.size(), motion.size()),
        [&](std::size_t first, std::size_t last) {
            std::size_t turnedHere = 0;
            for (UnitIndex slot = static_cast<UnitIndex>(first);
                 slot < static_cast<UnitIndex>(last); ++slot) {
        if (motion[slot].moving) {
            continue;  // an order is already deciding where this one points
        }
        if (motion[slot].attached) {
            continue;  // cargo aims nothing — it rides the rack
        }
        if (motion[slot].radiusElmos <= Fx{}) {
            continue;  // retired
        }

        const unitdef::UnitDef* def = catalog.def(store.typeAt(slot));
        if (def == nullptr) {
            continue;
        }

        const bool hasExplicitAttack = hasExplicitAttackOrder(slot, store);
        const std::optional<UnitId> forced = explicitAttackTarget(slot, store);

        // Only the weapons that need the hull pointed are worth turning for, and the longest
        // reach among them decides how far away a unit bothers to aim. Per unit now rather
        // than per batch, because the definition is per unit — the loop is over a handful of
        // weapons and costs nothing next to the sweep below.
        // Query the real weapons. Combining the longest range with a union of target masks
        // invents a gun the unit does not own (for example long surface range plus short AA).
        std::optional<std::array<Fx, 3>> targetPosition;
        std::optional<UnitId> targetUnit;
        Fx targetDistance{};
        for (std::size_t w = 0; w < def->weapons.size(); ++w) {
            const unitdef::Weapon& weapon = def->weapons[w];
            const auto& sourceMotion = store.motion()[slot];
            const std::optional<bool> sourceSubmerged = sourceMotion.submersible
                ? std::optional<bool>{sourceMotion.submerged} : std::nullopt;
            if ((!weaponFiresFor(store, catalog, slot, weapon)
                 && !weaponFiresAtProjectilesFor(store, catalog, slot, weapon))
                || weapon.turreted) {
                continue;
            }
            // A weapon the water gates silence (`C-321`/`C-327`) is not worth
            // turning the hull for — the fire pass will hold its shot anyway.
            if (!firerWaterGateOpen(weapon, *def, weaponGateFirerY(*def, transforms[slot].y),
                                    sourceMotion.airborne,
                                    sourceMotion.belowWater)) {
                continue;
            }
            const std::array<Fx, 3> from = positionOf(transforms[slot]);
            std::optional<std::array<Fx, 3>> candidatePosition;
            std::optional<UnitId> candidateUnit;
            if (weapon.targetsProjectiles) {
                // `C-511`/`C-423`: the third `HasSiloAmmo` site (`0x005DEAD0`) is a
                // silo-target-acquire helper — an empty counted silo does not even scan
                // for incoming missiles, so the hull holds for a shot the weapon cannot
                // answer. A counted weapon with no silo record still acquires (`C-085`).
                if (weapon.countedProjectile && !siloGateOpen(store.idAt(slot), weapon, siloAmmo)) {
                    continue;
                }
                if (projectiles != nullptr) {
                    if (const Projectile* candidate = nearestProjectileTarget(
                            from, motion[slot].armyIndex, weapon, *projectiles, armies)) {
                        // The facing gate reads the same lead the muzzle will fire
                        // with, so aim and fire cannot disagree about the bearing.
                        candidatePosition = interceptLead(
                            from, *candidate,
                            interceptorCruiseSpeed(
                                weapon,
                                catalog.weaponRates(store.typeAt(slot), w).muzzlePerTick,
                                rate));
                    }
                }
            } else {
                if (hasExplicitAttack) {
                    candidateUnit = forced && canShootExplicitTarget(
                                                 *forced, from, motion[slot].armyIndex, weapon,
                                                 store, armies, catalog, intel, sourceSubmerged, slot)
                                        ? forced
                                        : std::nullopt;
                } else {
                    const std::optional<UnitId> incumbent =
                        slot < healths.size() && w < healths[slot].automaticTargets.size()
                            ? std::optional<UnitId>{healths[slot].automaticTargets[w]}
                            : std::nullopt;
                    // `C-093`: aim follows the same cadence the fire pass keeps —
                    // a weapon between scans holds its incumbent rather than
                    // re-asking, so the hull cannot be turned toward a target
                    // the gun will not fire at.
                    const bool gated =
                        slot < healths.size()
                        && w < healths[slot].targetCheckTick.size()
                        && tick < healths[slot].targetCheckTick[w];
                    if (gated) {
                        // Same liveness check the firing pass applies: a dead or
                        // never-set incumbent (UnitId{} names slot 0!) is nobody's
                        // target — without this the hull aims at whatever lives in
                        // slot 0 while the gun correctly holds its fire.
                        candidateUnit = incumbent && store.alive(*incumbent)
                                            ? incumbent
                                            : std::nullopt;
                    } else {
                        const Brad aim = static_cast<Brad>(
                            static_cast<std::uint16_t>(transforms[slot].heading)
                            + static_cast<std::uint16_t>(sourceMotion.turretYaw));
                        candidateUnit = nearestTarget(from, motion[slot].armyIndex, slot, weapon, store,
                                                       armies, intel, &catalog,
                                                       transforms[slot].heading, incumbent, playableRect,
                                                       claims, sourceSubmerged, tick, rate,
                                                       store.targetFocuses()[slot], aim);
                    }
                }
                if (candidateUnit) {
                    const Fx muzzlePerTick =
                        catalog.weaponRates(store.typeAt(slot), w).muzzlePerTick;
                    // The hull faces the same estimate the shot will use: the
                    // helper already lays the blip for automatic radar/sonar
                    // fire — beam unled, projectiles led — and truth for
                    // sightings and explicit attacks. Aim and fire share one
                    // bearing (`C-277` family).
                    candidatePosition = hasExplicitAttack
                        ? std::optional<std::array<Fx, 3>>{
                              weapon.leadTarget && !weapon.beam
                                  ? leadUnitPosition(
                                        from, positionOf(transforms[candidateUnit->index]),
                                        motion[candidateUnit->index].stepX,
                                        motion[candidateUnit->index].stepZ, muzzlePerTick)
                                  : positionOf(transforms[candidateUnit->index])}
                        : std::optional<std::array<Fx, 3>>{automaticProjectileAimPosition(
                              *candidateUnit, from, motion[slot].armyIndex, weapon,
                              muzzlePerTick, store, catalog, armies, intel, tick, rate)};
                }
            }
            if (!candidatePosition) {
                continue;
            }
            const Fx distance = groundDistanceElmos(from, *candidatePosition);
            if (!targetPosition || distance < targetDistance
                || (distance == targetDistance && candidateUnit && targetUnit
                    && candidateUnit->index < targetUnit->index)) {
                targetPosition = candidatePosition;
                targetUnit = candidateUnit;
                targetDistance = distance;
            }
        }
        if (!targetPosition) {
            continue;
        }

        const Brad bearing = bearingTo(positionOf(transforms[slot]), *targetPosition);
        const std::uint32_t error = headingError(transforms[slot].heading, bearing);
        // Aimed exactly: nothing to turn. (This used to read `error <= 1e-4f`, a float
        // literal against an unsigned integer — invisible to the no-float check because it
        // names neither `float` nor a cast, and degenerate either way: an integral error is
        // below 1e-4 only when it is zero.)
        if (error == 0) {
            continue;
        }

        // Turned at the unit's OWN rate, so a slow hull is slow to bring its gun to bear —
        // which is the whole reason `turnrate` is read off the blueprint.
        const std::int32_t step = motion[slot].turnPerTick;
        const auto delta = static_cast<std::int32_t>(static_cast<std::int16_t>(
            static_cast<std::uint16_t>(bearing)
            - static_cast<std::uint16_t>(transforms[slot].heading)));
        transforms[slot].heading = static_cast<Brad>(
            static_cast<std::uint16_t>(transforms[slot].heading)
            + static_cast<std::uint16_t>(std::clamp(delta, -step, step)));
        ++turnedHere;
            }
            turned.fetch_add(turnedHere, std::memory_order_relaxed);
        });
    return turned.load();
}

namespace {

/// `C-381`: the Galactic Colossus's tractor claw, keyed the way the catalog
/// keys every script-only rule — blueprint id plus the weapon `Label` the
/// script binds (`C-265`'s precedent). `UAL0401_Script.lua:20-21` binds
/// `RightArmTractor`/`LeftArmTractor` to `ADFTractorClaw`, and no other
/// shipped unit carries the class.
[[nodiscard]] bool isTractorClaw(const unitdef::UnitDef& def,
                                 const unitdef::Weapon& weapon) noexcept {
    return def.name == "UAL0401"
           && (weapon.label == "RightArmTractor" || weapon.label == "LeftArmTractor");
}

/// The grab half of `ADFTractorClaw.PlayFxBeamStart`
/// (`aeonweapons.lua:51-83`). The category refusal lives INSIDE the firing
/// effect, not in acquisition — the claw still fires on a structure, it just
/// never picks it up — so this runs after the weapon's own target and arc
/// checks have passed, and a `false` return falls through to the ordinary
/// shot (the authored `Damage = 0.01` is the beam's chip damage).
///
/// `IsTargetAlreadyUsed` — the sibling-weapon check that keeps both claws
/// off one victim — reduces to the attachment test here: a victim already on
/// an arm is `attached`, which also covers a claw that grabbed it this same
/// tick. `GetRealTarget`'s blip unwrap is already done: acquisition never
/// hands down a recon blip.
[[nodiscard]] bool clawGrab(UnitStore& store, const UnitCatalog& catalog, UnitId holder,
                            UnitId victim) noexcept {
    if (!store.alive(victim) || store.parentOf(victim).has_value()) {
        return false;
    }
    const unitdef::UnitDef* victimDef = catalog.def(store.typeAt(victim.index));
    if (victimDef == nullptr || victimDef->hasCategory("STRUCTURE")
        || victimDef->hasCategory("COMMAND") || victimDef->hasCategory("SUBCOMMANDER")
        || victimDef->hasCategory("EXPERIMENTAL") || victimDef->hasCategory("NAVAL")) {
        return false;
    }
    // `TractorThread`'s order: do-not-target first, then `AttachBoneTo(-1,
    // unit, muzzle)`. The sentinel parent bone marks the victim as SCRIPT
    // cargo rather than transport cargo — `kill`/`destroy` read it to drop
    // the unit alive instead of rolling `C-197`'s 99% cascade.
    (void)store.setDoNotTarget(victim, true);
    return store.attach(holder, victim,
                        UnitStore::AttachBones{.parent = UnitStore::kTractorAttachBone});
}

/// The slider half of `TractorThread` (`aeonweapons.lua:121-160`): every
/// claw-held victim's stored offset retracts toward the muzzle at the
/// slider's `SetSpeed(15)` — 15 elmos a second — and arrival is the crush,
/// `target:Kill(self.unit, 'Damage', 100)` credited to the colossus. A
/// victim that died on the way is detached, `TractorWatchThread`'s
/// `DetachAll(muzzle)`; a holder that died already dropped its victims in
/// `kill`, so this pass only ever sees live pairs.
void slideTractorVictims(UnitStore& store, const UnitCatalog& catalog,
                         std::span<const Army> armies, UnitId holder, UnitIndex slot,
                         TickRate rate, EventQueue* events) {
    const std::vector<UnitId> held = store.childrenOf(holder);
    for (const UnitId victim : held) {
        if (store.attachmentBonesOf(victim).parent != UnitStore::kTractorAttachBone) {
            continue;
        }
        if (!store.alive(victim) || !store.health()[victim.index].alive()) {
            (void)store.detach(victim);
            (void)store.setDoNotTarget(victim, false);
            continue;
        }
        const std::array<Fx, 2> offset = store.attachmentOffsetOf(victim);
        const Fx height = store.attachmentHeightOf(victim);
        const Fx distance = fxSqrt(offset[0] * offset[0] + height * height
                                   + offset[1] * offset[1]);
        const Fx step = Fx::fromInt(15)
                        / Fx::fromInt(static_cast<std::int32_t>(rate.ticksPerSecond()));
        if (distance <= step) {
            // The crush: retail's `Kill` is not a damage packet — no armour
            // multiplier, no shield — so this is a magnitude the hull cannot
            // stand, through the ordinary damage path for the death event,
            // the kill credit, and the overkill that vaporises the wreck.
            (void)damageTarget(victim.index,
                               unitdef::DamageProfile{.base = Mag::fromInt(1'000'000)},
                               armyAt(store, slot), store, armies, &catalog, holder,
                               events, unitdef::TargetLayerMask::Both);
            if (store.parentOf(victim).has_value()) {
                (void)store.detach(victim);
            }
            continue;
        }
        const Fx scale = (distance - step) / distance;
        store.setAttachmentOffset(victim, {offset[0] * scale, offset[1] * scale},
                                  height * scale);
    }
}

} // namespace

std::size_t fireWeapons(UnitStore& store, const UnitCatalog& catalog,
                          std::span<const Army> armies,
                           std::vector<Projectile>& projectiles, TickRate rate,
                           EventQueue* events, const Intel* intel,
                           const PlayableRect* playableRect, TickIndex tick,
                           std::span<SiloAmmo> siloAmmo, FeatureStore* features,
                           std::span<const WorkClaim> claims,
                           std::span<const AdjacencyEffects> adjacency) {
    std::size_t fired = 0;

    const std::span<const Transform> transforms = store.transforms();
    const std::span<MoveState> motions = store.motion();
    const std::span<Health> healths = store.health();

    // ACQUISITION, fork-joined (ADR-036/D15): `nearestTarget` is a read-only
    // query over the post-movement world, so every (slot, weapon) answer lands
    // in its own cell here and the serial pass below reads the cells in slot
    // order — the results it applies are exactly what the inline queries would
    // have produced. Only the queries the pass can REACH are computed: a
    // weapon asks nothing until this tick's decrement leaves its reload at
    // zero, so a pre-tick value above one is never a question.
    std::vector<std::vector<std::optional<UnitId>>> automaticTargets(transforms.size());
    rm::parallelFor(transforms.size(), [&](std::size_t first, std::size_t last) {
        for (UnitIndex slot = static_cast<UnitIndex>(first);
             slot < static_cast<UnitIndex>(last); ++slot) {
            if (slot >= healths.size() || !healths[slot].alive()) {
                continue;
            }
            if (slot < motions.size() && motions[slot].attached
                && !cargoMayFireFromRack(store, catalog, slot)) {
                continue;  // cargo rides silent unless its own Transport block allows it
            }
            const unitdef::UnitDef* def = catalog.def(store.typeAt(slot));
            if (def == nullptr || def->weapons.empty()) {
                continue;
            }
            if (hasExplicitAttackOrder(slot, store)) {
                continue;  // the explicit path checks its named target inline
            }
            const int army = armyAt(store, slot);
            const std::array<Fx, 3> from = positionOf(transforms[slot]);
            const MoveState& sourceMotion = motions[slot];
            const std::optional<bool> sourceSubmerged = sourceMotion.submersible
                ? std::optional<bool>{sourceMotion.submerged} : std::nullopt;
            std::vector<std::optional<UnitId>>& row = automaticTargets[slot];
            row.resize(def->weapons.size());
            for (std::size_t w = 0; w < def->weapons.size(); ++w) {
                const unitdef::Weapon& weapon = def->weapons[w];
                if (!weaponFiresFor(store, catalog, slot, weapon)) {
                    continue;  // projectile intercepts and non-firing weapons
                }
                const int reload = w < healths[slot].reloadRemaining.size()
                                       ? healths[slot].reloadRemaining[w]
                                       : 0;
                if (reload > 1) {
                    continue;
                }
                const std::optional<UnitId> incumbent =
                    w < healths[slot].automaticTargets.size()
                        ? std::optional<UnitId>{healths[slot].automaticTargets[w]}
                        : std::nullopt;
                // `C-424`: the re-acquisition cadence. A weapon whose last scan
                // found nothing waits `targetCheckTicks` before asking again —
                // retail's `max(1, round(TargetCheckInterval x rate))` reschedule
                // (`0x006B3AF0`, `frndint`) — while a live incumbent re-checks
                // every tick, the "reschedule at 1" of a successful acquire. A
                // stale incumbent is kept rather than re-validated: retail holds
                // the target until the task next runs, and the firing pass's own
                // gates still apply to it.
                Health& health = healths[slot];
                if (w >= health.targetCheckTick.size()) {
                    health.targetCheckTick.resize(def->weapons.size(), 0);
                }
                if (tick < health.targetCheckTick[w]) {
                    row[w] = incumbent && store.alive(*incumbent)
                                 ? incumbent
                                 : std::optional<UnitId>{};
                    continue;
                }
                // `C-092`: the aim the score is measured against — the hull's
                // heading plus the mounted turret's slew, which is the same
                // bearing the barrel currently points along.
                const Brad aim = static_cast<Brad>(
                    static_cast<std::uint16_t>(transforms[slot].heading)
                    + static_cast<std::uint16_t>(sourceMotion.turretYaw));
                row[w] = nearestTarget(from, army, slot, weapon, store, armies, intel,
                                       &catalog, transforms[slot].heading, incumbent,
                                       playableRect, claims, sourceSubmerged, tick,
                                       rate, store.targetFocuses()[slot], aim);
                health.targetCheckTick[w] =
                    tick + (row[w] ? TickIndex{1}
                                   : TickIndex{catalog.weaponRates(
                                                 store.typeAt(slot), w)
                                                 .targetCheckTicks});
            }
        }
    });

    // `C-095`: the anti-overkill table the point-defence branch reads — how
    // many in-flight interceptors are already committed to each projectile.
    // Computed once per tick from launch-time intent, not per weapon: a
    // projectile's engaged count is a fact about the world, not about the
    // weapon asking.
    const std::vector<int> engaged = engagedShooters(projectiles);

    for (UnitIndex slot = 0; slot < transforms.size(); ++slot) {
        if (slot >= healths.size() || !healths[slot].alive()) {
            continue;  // the dead do not shoot
        }
        if (slot < motions.size() && motions[slot].attached
            && !cargoMayFireFromRack(store, catalog, slot)) {
            continue;  // cargo rides silent unless its own Transport block allows it
        }

        // `C-381`: the tractor claw's pull runs here, in the same pass that
        // fires it — a victim grabbed last tick retracts toward the muzzle
        // this tick, and the crush lands through the ordinary damage path.
        slideTractorVictims(store, catalog, armies, store.idAt(slot), slot, rate, events);

        const unitdef::UnitDef* def = catalog.def(store.typeAt(slot));
        if (def == nullptr || def->weapons.empty()) {
            continue;
        }

        Health& health = healths[slot];
        health.reloadRemaining.resize(def->weapons.size(), 0);
        health.burstRemaining.resize(def->weapons.size(), 0);

        const int army = armyAt(store, slot);
        const std::array<Fx, 3> from = positionOf(transforms[slot]);
        const UnitCatalog::TurretMount& mount = catalog.turretMount(store.typeAt(slot));
        const bool hasExplicitAttack = hasExplicitAttackOrder(slot, store);
        const std::optional<UnitId> forced = explicitAttackTarget(slot, store);
        if (!hasExplicitAttack) {
            health.automaticTargets.resize(def->weapons.size());
        }

        for (std::size_t w = 0; w < def->weapons.size(); ++w) {
            const unitdef::Weapon& weapon = def->weapons[w];
            const auto& sourceMotion = store.motion()[slot];
            const std::optional<bool> sourceSubmerged = sourceMotion.submersible
                ? std::optional<bool>{sourceMotion.submerged} : std::nullopt;
            if (!weaponFiresFor(store, catalog, slot, weapon)
                && !weaponFiresAtProjectilesFor(store, catalog, slot, weapon)) {
                // A MANUAL weapon's reload still counts down here, where every reload
                // does — `fireOvercharge` only checks readiness, and a cooldown that
                // ticked only while an order was held would punish the second click for
                // the first one's timing.
                if (weaponManuallyFiredFor(store, catalog, slot, weapon)
                    && health.reloadRemaining[w] > 0) {
                    --health.reloadRemaining[w];
                }
                continue;
            }

            // A mounted barrel keeps laying on the target it already holds while
            // the reload counts down — the ring should arrive WITH the shell, not
            // begin its traverse once the breach is closed. The angles it writes
            // are the same two scalars the shader poses the bones by.
            const bool mounted = mount.present && mount.weapon == w;
            if (mounted && health.reloadRemaining[w] > 0 && slot < motions.size()) {
                const UnitId tracked = hasExplicitAttack
                    ? forced.value_or(UnitId{})
                    : (w < health.automaticTargets.size() ? health.automaticTargets[w]
                                                          : UnitId{});
                if (store.alive(tracked)) {
                    // Automatic fire lays the same blip the shot will use — a radar
                    // contact's barrel tracks its wander, not truth. Explicit
                    // attacks keep truth: the order names the hull, not the blip.
                    const std::array<Fx, 3> laid = hasExplicitAttack
                        ? positionOf(transforms[tracked.index])
                        : automaticTrackPosition(tracked, army, store, catalog,
                                                 armies, intel, tick, rate);
                    const UnitCatalog::WeaponRates& trackRates =
                        catalog.weaponRates(store.typeAt(slot), w);
                    const auto [wantYaw, wantPitch] =
                        mountSolve(mount, transforms[slot], laid);
                    MoveState& own = motions[slot];
                    own.turretYaw =
                        slewBrad(own.turretYaw, wantYaw, trackRates.turretYawPerTick);
                    own.turretPitch =
                        slewBrad(own.turretPitch, wantPitch, trackRates.turretPitchPerTick);
                    // The arm closes its arc here too, not just on fire
                    // ticks: a manipulator that only slewed when the breach
                    // was open would spend whole volleys still traversing —
                    // on the Titan's slow arm that is one slew step per
                    // volley, ninety degrees of catch-up across a minute.
                    if (mount.dual) {
                        const auto [wantYaw2, wantPitch2] = mountSolveDual(
                            mount, transforms[slot], laid, own.turretYaw);
                        own.turretYaw2 = slewBrad(own.turretYaw2, wantYaw2,
                                                  trackRates.turretYawPerTick);
                        own.turretPitch2 = slewBrad(own.turretPitch2, wantPitch2,
                                                    trackRates.turretPitchPerTick);
                    }
                }
            }

            // Tick the reload down FIRST, then fire if it is ready. Checking before
            // decrementing puts the shots reloadTicks + 1 apart, which is a rate of
            // fire 10% slow at ten ticks and 50% slow at two — a discrepancy that
            // reads as a balance complaint rather than as an off-by-one.
            //
            // The reload runs whether or not there is anything to shoot, so a unit
            // that comes into contact fires immediately rather than starting a fresh
            // reload on sighting — which is what `defaultweapons.lua` does, and the
            // difference between an ambush working and not.
            if (health.reloadRemaining[w] > 0) {
                --health.reloadRemaining[w];
                // `HideMuzzle` restore: the muzzle shows again once the breach
                // is closed ("before muzzle recharge"), so idle aims unhide it.
                if (health.reloadRemaining[w] == 0 && def->weapons[w].hideMuzzle) {
                    (void)store.setBoneHidden(store.idAt(slot), kMuzzleBone, false);
                }
            }
            if (health.reloadRemaining[w] > 0) {
                continue;
            }

            // The firer-side water gates (`C-321`/`C-327`), retail's
            // `UnitWeapon::CanFire` checks: `AboveWaterFireOnly`/
            // `BelowWaterFireOnly` compare the firer's Y against its own
            // `Physics.Elevation` datum, and an Air-layer unit below that
            // datum cannot fire unless `Air.FlyInWater`. The gate holds the
            // shot rather than spending the reload — the weapon fires the
            // tick the hull crosses its datum again.
            if (!firerWaterGateOpen(weapon, *def, weaponGateFirerY(*def, from[1]),
                                    sourceMotion.airborne,
                                    sourceMotion.belowWater)) {
                continue;
            }

            if (weapon.targetsProjectiles) {
                const Projectile* target =
                    nearestProjectileTarget(from, army, weapon, projectiles, armies,
                                            engaged);
                if (target == nullptr) {
                    continue;
                }
                const UnitCatalog::WeaponRates& rates =
                    catalog.weaponRates(store.typeAt(slot), w);
                // Acquisition holds the current position; the muzzle fires at the
                // intercept lead, and the facing gate reads the lead too. A fast
                // crossing shot met head-on beats a stern chase the turn budget
                // cannot finish.
                const std::array<Fx, 3> targetPosition = interceptLead(
                    from, *target,
                    interceptorCruiseSpeed(weapon, rates.muzzlePerTick, rate));
                if (mounted && slot < motions.size()) {
                    MoveState& own = motions[slot];
                    const auto [wantYaw, wantPitch] =
                        mountSolve(mount, transforms[slot], targetPosition);
                    own.turretYaw = slewBrad(own.turretYaw, wantYaw, rates.turretYawPerTick);
                    own.turretPitch =
                        slewBrad(own.turretPitch, wantPitch, rates.turretPitchPerTick);
                    if (mount.dual) {
                        const auto [wantYaw2, wantPitch2] = mountSolveDual(
                            mount, transforms[slot], targetPosition, own.turretYaw);
                        own.turretYaw2 =
                            slewBrad(own.turretYaw2, wantYaw2, rates.turretYawPerTick);
                        own.turretPitch2 =
                            slewBrad(own.turretPitch2, wantPitch2, rates.turretPitchPerTick);
                    }
                    if (!turretOnTarget(mount, transforms[slot], own, targetPosition,
                                        weapon, rates,
                                        mount.dual && own.turretMuzzlePhase != 0)) {
                        continue;
                    }
                } else if (!canFireAt(weapon, transforms[slot].heading,
                                      bearingTo(from, targetPosition))) {
                    continue;
                }

                // Empty silo holds the shot entirely (`C-085`'s gate, now read); the reload
                // is NOT consumed by waiting, so the weapon fires the tick ammo arrives.
                if (!siloGateOpen(store.idAt(slot), weapon, siloAmmo)) {
                    continue;
                }
                const int volley = weapon.bursts() ? 1 : rates.burstSize;
                // `C-095`: the engagement this volley represents, captured
                // BEFORE the push — `push_back` may reallocate and `target`
                // would dangle.
                const std::size_t targetIndex =
                    static_cast<std::size_t>(target - projectiles.data());
                const std::uint64_t targetSerial = target->serial;
                const bool muzzled = mounted && slot < motions.size();
                // The event below describes the volley's LAST shot: remember
                // which barrel that was, so its bore line can ride along.
                bool lastSecond = false;
                for (int shot = 0; shot < volley; ++shot) {
                    const bool second =
                        muzzled && mount.dual && motions[slot].turretMuzzlePhase != 0;
                    lastSecond = second;
                    const std::size_t pushIndex = projectiles.size();
                    projectiles.push_back(
                        launch(from, targetPosition, weapon, army, rate,
                               rates.muzzlePerTick, rates.damage, store.idAt(slot), true, {},
                               muzzled
                                   ? std::optional{mountMuzzleWorld(mount, transforms[slot],
                                                                    motions[slot], second)}
                                   : std::nullopt));
                    // `C-095`: the shot's serial and the engagement it
                    // represents — the pair `engagedShooters` counts next tick.
                    Projectile& interceptor = projectiles.back();
                    interceptor.serial = projectileSerial(tick, pushIndex);
                    interceptor.visualWeaponIndex = static_cast<int>(w);
                    interceptor.visualMuzzleIndex = muzzled && mount.dual
                        ? static_cast<std::uint8_t>(second)
                        : weapon.salvoExit(health.burstRemaining[w], shot);
                    interceptor.interceptTargetIndex = targetIndex;
                    interceptor.interceptTargetSerial = targetSerial;
                    if (muzzled && mount.dual) {
                        motions[slot].turretMuzzlePhase ^= 1;
                    }
                }
                consumeSiloAmmo(store.idAt(slot), weapon, siloAmmo);
                emit(events, Event{
                                 .kind = EventKind::WeaponFired,
                                 .unit = store.idAt(slot),
                                 .army = army,
                                 .amount = weapon.damage,
                                 .at = from,
                                 .at2 = projectiles.back().position,
                                 .visualId = def->name + ":" + weapon.label,
                                 .visualWeaponIndex = static_cast<int>(w),
                                 .visualDirection = {targetPosition[0]-from[0], targetPosition[1]-from[1], targetPosition[2]-from[2]},
                                .launchVelocity = projectiles.back().velocity,
                                .visualBarrel = muzzled
                                    ? fx3Sub(projectiles.back().position,
                                             mountTrunnionWorld(mount, transforms[slot],
                                                                motions[slot], lastSecond))
                                    : std::array<Fx, 3>{},
                                .visualMuzzleIndex = projectiles.back().visualMuzzleIndex,
                             });
                ++fired;
                if (weapon.bursts()) {
                    if (health.burstRemaining[w] == 0) {
                        health.burstRemaining[w] = rates.burstSize;
                    }
                    --health.burstRemaining[w];
                    health.reloadRemaining[w] = health.burstRemaining[w] > 0
                                                    ? static_cast<int>(rates.burstDelayTicks)
                                                    : static_cast<int>(adjacencyReload(adjacency, slot, rates.reloadTicks));
                } else {
                    health.burstRemaining[w] = 0;
                    health.reloadRemaining[w] = static_cast<int>(adjacencyReload(adjacency, slot, rates.reloadTicks));
                }
                continue;
            }

            // The answer the acquisition pass computed — identical inputs, so
            // identical answer to the inline query it replaced.
            const std::optional<UnitId> target = hasExplicitAttack
                ? (forced && canShootExplicitTarget(*forced, from, army, weapon, store, armies,
                                                    catalog, intel, sourceSubmerged, slot)
                       ? forced
                       : std::nullopt)
                : (w < automaticTargets[slot].size()
                       ? automaticTargets[slot][w]
                       : std::optional<UnitId>{});
            if (!hasExplicitAttack) {
                health.automaticTargets[w] = target.value_or(UnitId{});
            }
            if (!target) {
                continue;
            }

            // The weapon's derived per-tick rates come from the catalog, which computed them
            // when it learned the type — not from the weapon, which only knows its authored
            // per-second figures (§5.1). Fetched before the aim point now because a led
            // target's flight time reads the muzzle speed, and before the gate because the
            // turret's slew step and its on-target test read the authored traverse speed.
            const UnitCatalog::WeaponRates& rates =
                catalog.weaponRates(store.typeAt(slot), w);

            const std::array<Fx, 3> to = [&] {
                if (weapon.needToComputeBombDrop) {
                    // `C-224`: the release point — the target's position led by
                    // the firer's `PredictAheadForBombDrop` seconds. Automatic
                    // fire leads from the deterministic blip for a radar/sonar
                    // contact (`C-277` family; 96 elmos per `LosHandler.h:322`),
                    // from truth for a sighting or an explicit attack — the
                    // same estimate the shot will use, so aim and fire agree.
                    // Units: blip and step in elmos, lead in ticks. No sim RNG.
                    const std::array<Fx, 3> exact = positionOf(transforms[target->index]);
                    const Fx lead = Fx::fromInt(static_cast<std::int32_t>(
                        rate.ticks(seconds(def->airPredictAheadForBombDropSec))));
                    std::array<Fx, 3> base = exact;
                    if (!hasExplicitAttack && intel != nullptr) {
                        const Army* mine = armyFor(army, armies);
                        const std::optional<ContactKind> kind =
                            mine != nullptr
                                ? contactKindForUnit(mine->alliance, target->index, store,
                                                     catalog, armies, *intel)
                                : std::nullopt;
                        if (kind == ContactKind::Radar || kind == ContactKind::Sonar) {
                            const auto [blipX, blipZ] = radarBlipPosition(
                                *target, exact[0], exact[2], tick, rate);
                            base = {blipX, exact[1], blipZ};
                        }
                    }
                    return std::array<Fx, 3>{base[0] + motions[target->index].stepX * lead,
                                             base[1],
                                             base[2] + motions[target->index].stepZ * lead};
                }
                // Automatic fire lays the helper's estimate — the blip for a
                // radar/sonar contact (beam unled, projectiles led), truth
                // for sightings — so aim and fire share one bearing
                // (`C-277` family). Explicit attacks keep truth (led unless
                // the weapon is a beam).
                if (!hasExplicitAttack) {
                    return automaticProjectileAimPosition(
                        *target, from, army, weapon, rates.muzzlePerTick, store, catalog,
                        armies, intel, tick, rate);
                }
                const std::array<Fx, 3> exact = positionOf(transforms[target->index]);
                return weapon.leadTarget && !weapon.beam
                    ? leadUnitPosition(from, exact, motions[target->index].stepX,
                                       motions[target->index].stepZ, rates.muzzlePerTick)
                    : exact;
            }();

            const bool muzzled = mounted && slot < motions.size();

            // The point the barrel must bear on is the one `launch` aims at —
            // `to` lifted half a muzzle-height so shots fly at the target's
            // middle, not its feet. Solving the mount at plain `to` would leave
            // every barrel with a fixed elevation error of that offset over
            // the range (~1.2 degrees on a hundred-elmo shot).
            const std::array<Fx, 3> aimTo{to[0],
                                          to[1] + kMuzzleHeight * Fx::fromRatio(1, 2),
                                          to[2]};

            // Pointing at it? For a mounted turret that asks the RING, which takes its
            // slew step here — the reload above already ticked, so waiting on traverse
            // does not spend the shot, and a barrel that never arrives simply never fires.
            // An unturreted weapon still answers with the hull, which `aimAtTargets` turns.
            if (muzzled) {
                MoveState& own = motions[slot];
                const auto [wantYaw, wantPitch] =
                    mountSolve(mount, transforms[slot], aimTo);
                own.turretYaw = slewBrad(own.turretYaw, wantYaw, rates.turretYawPerTick);
                own.turretPitch =
                    slewBrad(own.turretPitch, wantPitch, rates.turretPitchPerTick);
                // The second arm has an aim controller of its own and tracks
                // on every tick — retail's 'Left' never waits for the 'Right'
                // that owns the trigger. Same rates, its own twelfth-wide arc.
                if (mount.dual) {
                    const auto [wantYaw2, wantPitch2] =
                        mountSolveDual(mount, transforms[slot], aimTo, own.turretYaw);
                    own.turretYaw2 =
                        slewBrad(own.turretYaw2, wantYaw2, rates.turretYawPerTick);
                    own.turretPitch2 =
                        slewBrad(own.turretPitch2, wantPitch2, rates.turretPitchPerTick);
                }
                if (!turretOnTarget(mount, transforms[slot], own, aimTo, weapon, rates,
                                    mount.dual && own.turretMuzzlePhase != 0)) {
                    continue;
                }
            } else if (weapon.needToComputeBombDrop) {
                // `C-494` (CanFire Winged path, `0x006db8d8`-`0x006dbc55`,
                // FAF `UnitWeapon.lua:42-56`): two head gates before the zone.
                // A winged bomber slower than 0.25 x MaxAirspeed holds its
                // bombs, and outside an attack run (`MakingAttackRun`: HeadOn,
                // TailChase or BreakOff, `C-224`) they stay racked too — unless
                // the weapon auto-initiates (`AutoInitiateAttackCommand` skips
                // the speed arm per `UnitWeapon.lua:42-43`). Horizontal speed
                // is the planar hypotenuse of the per-second velocity.
                const MoveState& hull = motions[slot];
                if (hull.airWinged && !weapon.autoInitiateAttackCommand
                    && fxHypot(hull.velocity[0], hull.velocity[2])
                           < hull.airMaxSpeedElmosPerSec * Fx::fromRatio(1, 4)) {
                    continue;
                }
                if (hull.airWinged && !hull.makingAttackRun()) {
                    continue;
                }
                // The zone itself: the bomb leaves inside `BombDropThreshold`
                // of the release point; past twice the threshold it holds;
                // between, it leaves only with the nose on the release point
                // — aim dot > 0, then dot >= 0.866 (the same 30-degree cone as
                // `C-224`'s attack-run transitions, 0.866f at `.rdata`).
                const Fx dropDistance = groundDistanceElmos(from, to);
                if (dropDistance > weapon.bombDropThreshold * Fx::fromInt(2)) {
                    continue;
                }
                if (dropDistance > weapon.bombDropThreshold) {
                    const Fx aimDx = to[0] - from[0];
                    const Fx aimDz = to[2] - from[2];
                    const Fx aimLeg = fxHypot(aimDx, aimDz);
                    const Fx noseX = fxSin(transforms[slot].heading);
                    const Fx noseZ = fxCos(transforms[slot].heading);
                    const Fx dot = aimLeg > Fx{}
                        ? (aimDx * noseX + aimDz * noseZ) / aimLeg
                        : Fx{};
                    if (dot <= Fx{} || dot < Fx::fromRatio(866, 1000)) {
                        continue;
                    }
                }
            } else if (!canFireAt(weapon, transforms[slot].heading, bearingTo(from, to))) {
                continue;
            }

            // `C-381`: the tractor claw's trigger pull is a GRAB, not a shot.
            // The gate sits here — after the turret is on the target, before
            // any damage — because retail's refusal is inside
            // `PlayFxBeamStart`: a structure still eats the beam's 0.01, it
            // is simply never picked up. A refused or failed grab falls
            // through to the ordinary fire path below.
            if (isTractorClaw(*def, weapon)
                && clawGrab(store, catalog, store.idAt(slot), *target)) {
                emit(events, Event{
                                 .kind = EventKind::BeamFired,
                                 .unit = store.idAt(slot),
                                 .instigator = *target,
                                 .army = army,
                                 .amount = weapon.damage,
                                 .at = to,
                                 .at2 = from,
                                 .visualId = def->name + ":" + weapon.label,
                                 .visualWeaponIndex = static_cast<int>(w),
                                 .visualDuration =
                                     Fx::fromRatio(static_cast<std::int32_t>(rates.reloadTicks),
                                                   static_cast<std::int32_t>(rate.ticksPerSecond())),
                                 .visualDirection = {to[0]-from[0], to[1]-from[1], to[2]-from[2]},
                             });
                ++fired;
                health.burstRemaining[w] = 0;
                health.reloadRemaining[w] = static_cast<int>(
                    adjacencyReload(adjacency, slot, rates.reloadTicks));
                continue;
            }

            if (weapon.beam) {
                // A BEAM DELIVERS NOW: no projectile, no flight, the damage lands where
                // the target stands this tick. The event carries both ends because the
                // beam is the line between them, and it is all a renderer needs.
                emit(events, Event{
                                 .kind = EventKind::BeamFired,
                                 .unit = store.idAt(slot),
                                 .instigator = *target,
                                 .army = army,
                                 .amount = weapon.damage,
                                 .at = to,
                                 .at2 = muzzled
                                     ? mountMuzzleWorld(mount, transforms[slot],
                                                        motions[slot], false)
                                     : std::array<Fx, 3>{from[0],
                                         from[1]
                                             + (weapon.muzzleHeight > Fx{}
                                                    ? weapon.muzzleHeight
                                                    : kMuzzleHeight),
                                         from[2]},
                                 .visualId = def->name + ":" + weapon.label,
                                 .visualWeaponIndex = static_cast<int>(w),
                                 .visualDuration = weapon.beamVisualLifetime > Fx{}
                                     ? weapon.beamVisualLifetime
                                     : Fx::fromRatio(static_cast<std::int32_t>(rates.reloadTicks),
                                                     static_cast<std::int32_t>(rate.ticksPerSecond())),
                                 .visualDirection = {to[0]-from[0], to[1]-from[1], to[2]-from[2]},
                             });
                // `C-255`: the enhancement-widened blast, resolved like damage at
                // launch — the reader is the same `weaponDamageRadiusFor` the
                // install tests pin.
                const Fx blastRadius = weaponDamageRadiusFor(store, catalog, slot, weapon);
                if (blastRadius <= Fx{}) {
                    (void)damageTarget(target->index, rates.damage, army, store, armies,
                                       &catalog, store.idAt(slot), events,
                                       weapon.targetLayers);
                } else {
                    damageArea(to, blastRadius, rates.damage, army, store, armies,
                               &catalog, store.idAt(slot), events, weapon.targetLayers, features);
                }
            } else {
                // THE SIMULTANEOUS SALVO (11 §3.3): a salvo size above one with NO delay
                // means every muzzle fires on the same trigger pull — Moho sets
                // numMuzzlesFiring to the whole rack. It is a different mechanic from the
                // timed burst below (delay > 0), and reading it as one shot per reload
                // cost those 106 weapons up to half their authored damage.
                //
                // The same `C-085` silo gate as the projectile-target branch: a tactical
                // launcher's trigger pull is a counted launch too.
                if (!siloGateOpen(store.idAt(slot), weapon, siloAmmo)) {
                    continue;
                }
                const int volley = weapon.bursts() ? 1 : rates.burstSize;
                // As in the projectile-target branch: the event describes the
                // volley's last shot, so remember which barrel that was.
                bool lastSecond = false;
                for (int shot = 0; shot < volley; ++shot) {
                    // The shot leaves the barrel that is on the trigger: the posed
                    // primary muzzle, or the dual manipulator's when the phase bit
                    // has walked there — the Titan's two arms firing in turn.
                    const bool second =
                        muzzled && mount.dual && motions[slot].turretMuzzlePhase != 0;
                    lastSecond = second;
                    const std::size_t pushIndex = projectiles.size();
                    unitdef::DamageProfile damage = rates.damage;
                    damage.base += weaponDamageModFor(store, catalog, slot, weapon);
                    projectiles.push_back(
                        launch(from, to, weapon, army, rate, rates.muzzlePerTick,
                               damage, store.idAt(slot), false, *target,
                               muzzled
                                   ? std::optional{mountMuzzleWorld(mount, transforms[slot],
                                                                    motions[slot], second)}
                                   : std::nullopt));
                    Projectile& launched = projectiles.back();
                    launched.serial = projectileSerial(tick, pushIndex);
                    launched.visualWeaponIndex = static_cast<int>(w);
                    launched.visualMuzzleIndex = muzzled && mount.dual
                        ? static_cast<std::uint8_t>(second)
                        : weapon.salvoExit(health.burstRemaining[w], shot);
                    // `C-255`: the enhancement-widened blast rides the shot like
                    // `damage` above, so impact needs no catalog reach-back.
                    launched.damageRadiusElmos =
                        weaponDamageRadiusFor(store, catalog, slot, weapon);
                    // `C-262`: a ringed warhead carries its bands with it —
                    // resolved at launch like `damage`, so the impact path
                    // does not reach back into the catalog.
                    launched.innerRing = rates.innerRing;
                    launched.outerRing = rates.outerRing;
                    launched.innerRingRadiusElmos = weapon.innerRingRadius;
                    launched.outerRingRadiusElmos = weapon.outerRingRadius;
                    if (muzzled && mount.dual) {
                        motions[slot].turretMuzzlePhase ^= 1;
                    }
                }
                consumeSiloAmmo(store.idAt(slot), weapon, siloAmmo);

                emit(events, Event{
                                 .kind = EventKind::WeaponFired,
                                 .unit = store.idAt(slot),
                                 .instigator = *target,
                                 .army = army,
                                 .amount = weapon.damage,
                                 .at = from,
                                 .at2 = projectiles.back().position,
                                 .visualId = def->name + ":" + weapon.label,
                                 .visualWeaponIndex = static_cast<int>(w),
                                 .visualDirection = {to[0]-from[0], to[1]-from[1], to[2]-from[2]},
                                .launchVelocity = projectiles.back().velocity,
                                .visualBarrel = muzzled
                                    ? fx3Sub(projectiles.back().position,
                                             mountTrunnionWorld(mount, transforms[slot],
                                                                motions[slot], lastSecond))
                                    : std::array<Fx, 3>{},
                                .visualMuzzleIndex = projectiles.back().visualMuzzleIndex,
                             });
            }
            // `HideMuzzle` (retail rack field): the muzzle bone hides when the
            // shot leaves the art. Restored above when the reload completes,
            // which is retail's "before muzzle recharge and during idle".
            if (weapon.hideMuzzle) {
                (void)store.setBoneHidden(store.idAt(slot), kMuzzleBone, true);
            }
            ++fired;

            // THE BURST (§7 P3.5). A trigger-pull owes `burstSize` shots: the gap after any but
            // the last of them is the burst delay, and only the last one starts a real reload.
            // For the 462 weapons that do not burst, `burstSize` is 1 and `burstDelayTicks` is
            // the reload, so this reduces to exactly what it replaced.
            //
            // A burst is NOT abandoned when the target dies or walks out of range: the loop
            // above simply finds no target and this state persists, so the weapon resumes its
            // burst on the next thing it sees. That is the game's behaviour too — the salvo is
            // a coroutine that has already committed to its count — and it is also the only
            // version that is order-independent, since a burst that reset on a lost target
            // would depend on which shooter's projectile resolved first.
            // `ChangeRateOfFire` rewrites the reload, not the burst gap
            // (`C-255`): the burst delay is authored per-shot cadence.
            const Fx effectiveRate = weaponRateOfFireFor(store, catalog, slot, weapon);
            const TickCount effectiveReload = rate.ticksForRate(effectiveRate);
            if (weapon.bursts()) {
                if (health.burstRemaining[w] == 0) {
                    health.burstRemaining[w] = rates.burstSize;
                }
                --health.burstRemaining[w];
                health.reloadRemaining[w] = health.burstRemaining[w] > 0
                                                ? static_cast<int>(rates.burstDelayTicks)
                                                : static_cast<int>(adjacencyReload(adjacency, slot, effectiveReload));
            } else {
                // The volley above delivered the whole rack at once; a plain reload
                // follows. Letting the burst cycle run here with a zero delay would fire
                // again next tick and deliver the salvo twice over.
                health.burstRemaining[w] = 0;
                health.reloadRemaining[w] = static_cast<int>(adjacencyReload(adjacency, slot, effectiveReload));
            }
        }
    }

    return fired;
}

std::size_t fireOvercharge(UnitStore& store, const UnitCatalog& catalog,
                           std::span<const Army> armies,
                           std::vector<Projectile>& projectiles,
                           std::span<Economy> economies, TickRate rate, EventQueue* events,
                           std::span<const AdjacencyEffects> adjacency, TickIndex tick) {
    std::size_t fired = 0;

    const std::span<const Transform> transforms = store.transforms();
    const std::span<Health> healths = store.health();
    const std::span<CommandQueue> orders = store.orders();

    for (UnitIndex slot = 0; slot < orders.size(); ++slot) {
        if (!store.slotAlive(slot) || slot >= healths.size() || !healths[slot].alive()) {
            continue;
        }
        QueuedCommand* head = orders[slot].activeMutable();
        if (head == nullptr || head->kind() != CommandKind::Overcharge
            || !store.alive(head->target())
            || head->target().index >= store.health().size()
            || !store.health()[head->target().index].alive()) {
            continue;  // no order, or a spent/expired one advanceOrders will retire
        }

        const unitdef::UnitDef* def = catalog.def(store.typeAt(slot));
        if (def == nullptr) {
            continue;
        }

        const int army = armyAt(store, slot);
        const int theirArmy = armyAt(store, head->target().index);
        const Army* mine = armyFor(army, armies);
        const Army* theirs = armyFor(theirArmy, armies);
        if (mine == nullptr || theirs == nullptr || !hostile(*mine, *theirs)) {
            // A target that stopped being shootable — captured maps aside, a defeated
            // army — retires the order the same way a fired one does.
            head->setTarget(UnitId{});
            continue;
        }

        for (std::size_t w = 0; w < def->weapons.size(); ++w) {
            const unitdef::Weapon& weapon = def->weapons[w];
            const auto& sourceMotion = store.motion()[slot];
            const std::optional<bool> sourceSubmerged = sourceMotion.submersible
                ? std::optional<bool>{sourceMotion.submerged} : std::nullopt;
            if (!weaponManuallyFiredFor(store, catalog, slot, weapon)) {
                continue;
            }
            if (!weapon.canTarget(store.motion()[head->target().index].airborne,
                    store.motion()[head->target().index].submersible
                        && store.motion()[head->target().index].submerged, sourceSubmerged)) {
                continue;
            }
            // The same `CanFire` water gates as the automatic path (`C-321`/
            // `C-327`): a manual click does not exempt a submerged barrel.
            if (!firerWaterGateOpen(weapon, *def, weaponGateFirerY(*def, transforms[slot].y),
                                    sourceMotion.airborne,
                                    sourceMotion.belowWater)) {
                continue;
            }
            // Cargo rides silent unless its own Transport block allows it
            // (`weapon.lua:SetOnTransport`, C-198) — the firer-side hold the
            // automatic pass keeps (`cargoMayFireFromRack`).
            if (slot < store.motion().size() && store.motion()[slot].attached
                && !cargoMayFireFromRack(store, catalog, slot)) {
                continue;
            }
            healths[slot].reloadRemaining.resize(def->weapons.size(), 0);
            if (healths[slot].reloadRemaining[w] > 0) {
                continue;  // still cooling from the last click; `fireWeapons` ticks it
            }

            // An attached unit rides its carrier's hull — guns shoot the
            // transport, not the cargo racked under it (retail's transport
            // invulnerability, the attached reject `nearestTarget` and
            // `canShootExplicitTarget` already hold on).
            if (store.motion()[head->target().index].attached) {
                continue;
            }
            // C-156 (`FindBestEnemy` reject step 8): BENIGN hulls are never valid
            // targets — explicit Attack already holds on them, overcharge does too.
            const unitdef::UnitDef* overchargeDef =
                catalog.def(store.typeAt(head->target().index));
            if (overchargeDef != nullptr && overchargeDef->hasCategory("BENIGN")) {
                continue;
            }
            if (overchargeDef != nullptr && !passesTargetRestrictions(weapon, *overchargeDef)) {
                continue;  // C-229's per-weapon restrict, in the explicit path's place
            }
            if (!passesWaterTargetGate(weapon, overchargeDef,
                                       store.motion()[head->target().index].seabed,
                                       transforms[head->target().index].y)) {
                continue;  // C-322: the Seabed-only target gate, in the explicit path's place
            }
            const std::array<Fx, 3> from = positionOf(transforms[slot]);
            const std::array<Fx, 3> to = positionOf(transforms[head->target().index]);
            const Fx overchargeGap = groundDistanceElmos(from, to);
            if (overchargeGap > weaponMaxRangeFor(store, catalog, slot, weapon)
                || overchargeGap <= weapon.minRange) {
                continue;  // the pursuit is still closing — the dead zone stays
            }

            // THE ENERGY GATE, and the mechanic: the shot costs `EnergyRequired` from the
            // army's store the tick it fires, and a short bar holds the shot rather than
            // spending what is not there. `C-051`'s `EnergyWeapon` adjacency discounts
            // the cost — `AdjEnergyMod` multiplies `EnergyRequired` in retail's
            // `GetWeaponEnergyRequired` (`defaultweapons.lua:153`), floored at zero.
            if (army < 0 || static_cast<std::size_t>(army) >= economies.size()) {
                continue;
            }
            const Mag shotCost =
                slot < adjacency.size()
                    ? std::max(Mag{}, weapon.energyRequired * adjacency[slot].energyWeapon)
                    : weapon.energyRequired;
            Economy& economy = economies[static_cast<std::size_t>(army)];
            if (economy.stored.energy < shotCost) {
                continue;
            }
            economy.stored.energy -= shotCost;

            const UnitCatalog::WeaponRates& rates = catalog.weaponRates(store.typeAt(slot), w);
            const UnitCatalog::TurretMount& mount = catalog.turretMount(store.typeAt(slot));
            const std::span<const MoveState> motions = store.motion();
            const bool muzzled =
                mount.present && mount.weapon == w && slot < motions.size();
            const std::size_t pushIndex = projectiles.size();
            unitdef::DamageProfile damage = rates.damage;
            // `AddDamageMod` adds to the profile's base amount (`C-255`).
            damage.base += weaponDamageModFor(store, catalog, slot, weapon);
            projectiles.push_back(
                launch(from, to, weapon, army, rate, rates.muzzlePerTick,
                       damage, store.idAt(slot), false, head->target(),
                       muzzled
                           ? std::optional{mountMuzzleWorld(mount, transforms[slot],
                                                            motions[slot], false)}
                           : std::nullopt));
            projectiles.back().serial = projectileSerial(tick, pushIndex);
            projectiles.back().visualWeaponIndex = static_cast<int>(w);
            projectiles.back().damageRadiusElmos =
                weaponDamageRadiusFor(store, catalog, slot, weapon);
            const Fx effectiveRate = weaponRateOfFireFor(store, catalog, slot, weapon);
            healths[slot].reloadRemaining[w] =
                static_cast<int>(rate.ticksForRate(effectiveRate));
            emit(events, Event{
                             .kind = EventKind::WeaponFired,
                             .unit = store.idAt(slot),
                             .instigator = head->target(),
                             .army = army,
                             .amount = weapon.damage,
                             .at = from,
                             .at2 = projectiles.back().position,
                             .visualId = def->name + ":" + weapon.label,
                             .visualWeaponIndex = static_cast<int>(w),
                             .visualDirection = {to[0]-from[0], to[1]-from[1], to[2]-from[2]},
                             .launchVelocity = projectiles.back().velocity,
                         });
            ++fired;

            // ONE SHOT PER ORDER: forgetting the target is what completes it —
            // `advanceOrders` retires a targetless overcharge like any arrival.
            head->setTarget(UnitId{});
            break;
        }
    }

    return fired;
}

std::size_t fireMissiles(UnitStore& store, const UnitCatalog& catalog,
                         std::span<const Army> armies,
                         std::vector<Projectile>& projectiles,
                         std::span<SiloAmmo> siloAmmo, const Terrain& terrain, TickRate rate,
                         EventQueue* events, TickIndex tick) {
    std::size_t fired = 0;

    const std::span<const Transform> transforms = store.transforms();
    const std::span<Health> healths = store.health();
    const std::span<CommandQueue> orders = store.orders();

    for (UnitIndex slot = 0; slot < orders.size(); ++slot) {
        if (!store.slotAlive(slot) || slot >= healths.size() || !healths[slot].alive()) {
            continue;
        }
        QueuedCommand* head = orders[slot].activeMutable();
        if (head == nullptr || head->kind() != CommandKind::MissileLaunch
            || head->target() == store.idAt(slot)) {
            continue;  // no order, or a spent one advanceOrders will retire
        }

        const unitdef::UnitDef* def = catalog.def(store.typeAt(slot));
        if (def == nullptr) {
            continue;
        }

        const int army = armyAt(store, slot);
        const std::array<Fx, 3> from = positionOf(transforms[slot]);

        // The aim: a named unit's real position, or the clicked ground zero lifted to the
        // terrain — `launch` aims foot-to-foot otherwise, and ground zero has no feet.
        std::array<Fx, 3> to{head->targetX(), terrain.heightAt(head->targetX(), head->targetZ()),
                             head->targetZ()};
        UnitId aimTarget{};
        if (head->target().generation != 0) {
            if (!store.alive(head->target())
                || head->target().index >= store.health().size()
                || !store.health()[head->target().index].alive()) {
                continue;  // C-231: liveness is HEALTH, not the handle — a zero-health
                // corpse whose death `retireDead` has not reported yet is already
                // dead, and the order holds like overcharge's gate above.
            }
            const int theirArmy = armyAt(store, head->target().index);
            const Army* mine = armyFor(army, armies);
            const Army* theirs = armyFor(theirArmy, armies);
            if (mine == nullptr || theirs == nullptr || !hostile(*mine, *theirs)) {
                // A target that stopped being shootable retires the order the same way a
                // fired one does — overcharge's rule, in the self-marker's shape.
                head->setTarget(store.idAt(slot));
                continue;
            }
            // C-156 (`FindBestEnemy` reject step 8): BENIGN hulls are never valid
            // targets — explicit Attack, automatic acquisition, and overcharge
            // already hold on them, and the launch order holds too.
            const unitdef::UnitDef* aimDef = catalog.def(store.typeAt(head->target().index));
            if (aimDef != nullptr && aimDef->hasCategory("BENIGN")) {
                continue;
            }
            // An attached unit rides its carrier's hull — guns shoot the
            // transport, not the cargo racked under it (retail's transport
            // invulnerability, the attached reject `nearestTarget` and
            // `canShootExplicitTarget` already hold on).
            if (store.motion()[head->target().index].attached) {
                continue;
            }
            to = positionOf(transforms[head->target().index]);
            aimTarget = head->target();
        }

        const auto& sourceMotion = store.motion()[slot];
        const std::optional<bool> sourceSubmerged = sourceMotion.submersible
            ? std::optional<bool>{sourceMotion.submerged} : std::nullopt;
        for (std::size_t w = 0; w < def->weapons.size(); ++w) {
            const unitdef::Weapon& weapon = def->weapons[w];
            if (!weaponSiloLaunchedFor(store, catalog, slot, weapon)) {
                continue;
            }
            // Cargo rides silent unless its own Transport block allows it
            // (`weapon.lua:SetOnTransport`, C-198) — the firer-side hold the
            // automatic pass and `fireOvercharge` already keep.
            if (slot < store.motion().size() && store.motion()[slot].attached
                && !cargoMayFireFromRack(store, catalog, slot)) {
                continue;
            }
            if (aimTarget.generation != 0
                && !weapon.canTarget(store.motion()[aimTarget.index].airborne,
                    store.motion()[aimTarget.index].submersible
                        && store.motion()[aimTarget.index].submerged, sourceSubmerged)) {
                continue;
            }
            if (aimTarget.generation != 0) {
                // C-229's per-weapon restrict + C-322's Seabed-only target gate, in the
                // launch order's place — overcharge and `canShootExplicitTarget` both
                // apply them to named targets, and `fireMissiles` walked past them.
                const unitdef::UnitDef* namedDef =
                    catalog.def(store.typeAt(aimTarget.index));
                if (namedDef != nullptr && !passesTargetRestrictions(weapon, *namedDef)) {
                    continue;
                }
                if (!passesWaterTargetGate(weapon, namedDef,
                                           store.motion()[aimTarget.index].seabed,
                                           transforms[aimTarget.index].y)) {
                    continue;
                }
            }
            // The same `CanFire` water gates as the automatic path (`C-321`/
            // `C-327`): a launch order does not exempt a submerged silo.
            if (!firerWaterGateOpen(weapon, *def, weaponGateFirerY(*def, from[1]),
                                    sourceMotion.airborne,
                                    sourceMotion.belowWater)) {
                continue;
            }
            healths[slot].reloadRemaining.resize(def->weapons.size(), 0);
            if (healths[slot].reloadRemaining[w] > 0) {
                continue;  // still cooling; `fireWeapons` ticks it
            }

            const Fx gap = groundDistanceElmos(from, to);
            if (gap > weaponMaxRangeFor(store, catalog, slot, weapon) || gap <= weapon.minRange) {
                continue;  // outside the envelope — the pursuit closes, the dead zone stays
            }
            // THE TUBE. An empty silo holds the order rather than refusing it: the
            // stockpile build may still be running, which is what a queued retail launch
            // waits on.
            if (!siloGateOpen(store.idAt(slot), weapon, siloAmmo)) {
                continue;
            }

            const UnitCatalog::WeaponRates& rates = catalog.weaponRates(store.typeAt(slot), w);
            const UnitCatalog::TurretMount& mount = catalog.turretMount(store.typeAt(slot));
            const std::span<const MoveState> motions = store.motion();
            const bool muzzled =
                mount.present && mount.weapon == w && slot < motions.size();
            const std::size_t pushIndex = projectiles.size();
            unitdef::DamageProfile damage = rates.damage;
            damage.base += weaponDamageModFor(store, catalog, slot, weapon);
            projectiles.push_back(
                launch(from, to, weapon, army, rate, rates.muzzlePerTick,
                       damage, store.idAt(slot), false, aimTarget,
                       muzzled
                           ? std::optional{mountMuzzleWorld(mount, transforms[slot],
                                                            motions[slot], false)}
                           : std::nullopt));
            Projectile& missile = projectiles.back();
            missile.serial = projectileSerial(tick, pushIndex);
            missile.visualWeaponIndex = static_cast<int>(w);
            missile.damageRadiusElmos =
                weaponDamageRadiusFor(store, catalog, slot, weapon);
            // `C-262`: a ringed warhead carries its bands — the Yolona Oss's
            // `NukeInner/OuterRing*` — resolved at launch like `damage`.
            missile.innerRing = rates.innerRing;
            missile.outerRing = rates.outerRing;
            missile.innerRingRadiusElmos = weapon.innerRingRadius;
            missile.outerRingRadiusElmos = weapon.outerRingRadius;
            consumeSiloAmmo(store.idAt(slot), weapon, siloAmmo);
            const Fx effectiveRate = weaponRateOfFireFor(store, catalog, slot, weapon);
            healths[slot].reloadRemaining[w] =
                static_cast<int>(rate.ticksForRate(effectiveRate));
            emit(events, Event{
                             .kind = EventKind::WeaponFired,
                             .unit = store.idAt(slot),
                             .instigator = aimTarget,
                             .army = army,
                             .amount = weapon.damage,
                             .at = from,
                             .at2 = projectiles.back().position,
                             .visualId = def->name + ":" + weapon.label,
                             .visualWeaponIndex = static_cast<int>(w),
                             .visualDirection = {to[0]-from[0], to[1]-from[1], to[2]-from[2]},
                             .launchVelocity = projectiles.back().velocity,
                         });
            // `C-501`'s nuke-launch arm: a strategic (ESiloType-nuke) launch fires
            // `OnNukeLaunched` — the retail hook behind the launch audio. Tactical
            // shots report nothing extra.
            if (weapon.nukeWeapon) {
                emit(events, Event{
                                 .kind = EventKind::NukeLaunched,
                                 .unit = store.idAt(slot),
                                 .army = army,
                                 .at = from,
                             });
            }
            ++fired;

            // ONE SHOT PER ORDER: the spent marker is the LAUNCHER itself — a position
            // order has no target to forget, so the self-aim is the overcharge trick in a
            // shape ground zero can carry.
            head->setTarget(store.idAt(slot));
            break;
        }
    }

    return fired;
}

void tickShields(UnitStore& store, const UnitCatalog& catalog, EventQueue* events,
                 std::span<const Economy> economies) {
    const std::span<Health> health = store.health();
    for (UnitIndex slot = 0; slot < health.size(); ++slot) {
        if (!store.slotAlive(slot) || !health[slot].alive()) {
            continue;
        }
        ShieldState& state = health[slot].shield;
        const UnitCatalog::ShieldInfo& shield = shieldFor(store, catalog, slot);
        // Script bit 0 (`RULEUTC_ShieldToggle`) is retail's manual off switch:
        // `OffState` kills the regen thread and removes the collision shape, so a
        // disabled shield neither absorbs (the call sites above) nor regenerates.
        // Its health is kept — retail's `OffHealth` — for the re-enable.
        if (store.scriptBitDisabledAt(slot, 0)) {
            continue;
        }
        if (!shield.exists() || state.maximum <= Mag{}) {
            continue;
        }
        if (state.rechargeRemaining > 0) {
            // `C-145`: recharge progress accrues at the army's funded fraction —
            // `shield.lua`'s `ChargingUp` adds `GetResourceConsumed()/10` per
            // tick, so a brownout stretches the recharge instead of the
            // countdown running flat out. An army with no economy row — tests
            // and scenes that never built one — pays in full.
            const int army = armyAt(store, slot);
            const Fx paid = (army >= 0
                             && static_cast<std::size_t>(army) < economies.size())
                                ? economies[static_cast<std::size_t>(army)].fundedFraction
                                : kFxOne;
            state.rechargeProgress += paid;
            while (state.rechargeProgress >= kFxOne && state.rechargeRemaining > 0) {
                --state.rechargeRemaining;
                state.rechargeProgress -= kFxOne;
            }
            if (state.rechargeRemaining == 0) {
                state.rechargeProgress = Fx{};
                if (state.rechargeRestoresFull) {
                    state.current = state.maximum;
                }
                emit(events, Event{.kind = EventKind::ShieldRestored,
                                   .unit = store.idAt(slot),
                                   .army = armyAt(store, slot),
                                   .at = positionOf(store.transforms()[slot])});
            }
            continue;
        }
        if (state.current >= state.maximum) {
            state.current = state.maximum;
            continue;
        }
        if (state.regenDelayRemaining > 0) {
            --state.regenDelayRemaining;
            continue;
        }
        state.current = std::min(state.maximum, state.current + shield.regenPerTick);
        if (state.current == state.maximum) {
            emit(events, Event{.kind = EventKind::ShieldRestored,
                               .unit = store.idAt(slot),
                               .army = armyAt(store, slot),
                               .at = positionOf(store.transforms()[slot])});
        }
    }
}

Projectile launch(std::array<Fx, 3> from, std::array<Fx, 3> to,
                   const unitdef::Weapon& weapon, int byArmy, TickRate rate, Fx muzzlePerTick,
                   const unitdef::DamageProfile& damage, UnitId firedBy, bool interceptor,
                   UnitId target, std::optional<std::array<Fx, 3>> muzzleWorld) {
    Projectile shot;
    shot.firedBy = firedBy;
    shot.visualId = weapon.projectileId;
    shot.visualOrigin = muzzleWorld.value_or(from);
    if (weapon.projectileTraits.trackTarget) {
        constexpr float kRadiansPerDegree = 0.017453292519943295f;
        shot.guidanceTarget = target;
        shot.turnPerTick = rate.bradPerTick(weapon.projectileTraits.turnRateDegreesPerSecond
                                            * kRadiansPerDegree);
        shot.accelerationPerTickSquared = rate.perTick(weapon.projectileTraits.accelerationElmosPerSecond2)
            / Fx::fromInt(static_cast<int>(rate.ticksPerSecond()));
        shot.maxSpeedPerTick = rate.perTick(weapon.projectileTraits.maxSpeedElmosPerSecond);
        shot.zigZagAmplitudeElmos = fxFromFloat(weapon.projectileTraits.maxZigZagElmos);
        shot.zigZagPeriodTicks = static_cast<int>(
            rate.ticks(seconds(weapon.projectileTraits.zigZagPeriodSeconds)));
    }
    shot.aimPoint = to;
    // The mount's posed muzzle when the caller resolved one — the point the barrel
    // actually points from — and otherwise the model's authored muzzle when the
    // app set one, the old constant when not: Weapon::muzzleHeight's contract.
    const Fx muzzle = weapon.muzzleHeight > Fx{} ? weapon.muzzleHeight : kMuzzleHeight;
    shot.position = muzzleWorld.value_or(
        std::array<Fx, 3>{from[0], from[1] + muzzle, from[2]});
    shot.damage = damage;
    shot.damageRadiusElmos = weapon.damageRadius;
    shot.targetLayers = weapon.targetLayers;
    shot.firedByArmy = byArmy;
    shot.interceptor = interceptor;
    // The authored damage pool rides the shot out of the muzzle (`C-087`): a shot whose
    // shooter dies mid-flight keeps the pool it was launched with. The corpus authors
    // `Defense = {Health, MaxHealth}` side by side (`CIFMissileTactical02_proj.bp`,
    // `SIMAntiMissile01_proj.bp`), so the tube leaves full — max AND current.
    shot.maxHealth = weapon.projectileTraits.maxHealth;
    shot.health = weapon.projectileTraits.maxHealth;
    // So does the shot's own category set (`C-088`): restriction checks evaluate the
    // target's categories, and a shot with no resolved blueprint carries none.
    shot.categories = weapon.projectileTraits.categories;
    // And `C-204`'s water pair: `StayUnderwater`/`DestroyOnWater` are the
    // projectile blueprint's own keys, resolved into `projectileTraits` at load.
    shot.stayUnderwater = weapon.projectileTraits.stayUnderwater;
    shot.destroyOnWater = weapon.projectileTraits.destroyOnWater;
    // The smart-charge divert radius rides the shot like the water pair above:
    // authored on the WEAPON (`DepthCharge = {Radius}`), carried on the shot.
    shot.depthChargeRadiusElmos = weapon.depthChargeRadiusElmos;
    // `weapon.lua:GetDamageTable` threads the weapon blueprint's `DamageFriendly`
    // into the shot's damage table (`C-428`'s sphere bit). This is SPLASH-only:
    // the point-hit sweep keeps its hostile-only gate (`CollideFriendly` stays
    // redirect-only) — an authored splash admits the shooter's SIDE, never the
    // shooter itself, and never steers a direct hit onto an ally.
    shot.splashFriendly = weapon.damageFriendly;
    // `C-095`/`C-169`/`C-172`: the cap, the assigned-target gate, the
    // `DoNotCollideList` refusal, and the gravity flag — all authored on the
    // projectile blueprint, carried on the shot like `maxHealth` above.
    shot.desiredShooterCap = weapon.projectileTraits.desiredShooterCap;
    shot.hitAssignedTarget = weapon.projectileTraits.hitAssignedTarget;
    shot.doNotCollide = weapon.projectileTraits.doNotCollide;
    shot.useGravity = weapon.projectileTraits.useGravity;
    shot.arc = weapon.arc;
    // The authored `Physics.LifeTime`/`Lifetime` arrives as ticks (converted
    // at parse): the Aeon interceptor flies 4 seconds, tacticals/strategics
    // 30, nukes 600. `ProjectileLifetime` (weapon+0x98, "if 0 use the
    // projectile's own") is correctly parsed but NOT applied here: the
    // corpus shows stated values routinely cut flight short of MaxRadius
    // (e.g. `UAS0401:Torpedo01` 5 elmo/s x 7 s = 35 < 80), so applying it as
    // a hard expiry breaks the sweep — 2 failures. The precedence question
    // (multiplier vs expiry) needs a retail Moho read; until then the shot
    // flies its blueprint span. Unstated keeps the 30 s engine default,
    // scaled by the rate — a hardcoded 300 is only 30 s at 10 Hz.
    const int authoredTicks = weapon.projectileTraits.lifeTimeTicks;
    shot.ticksRemaining =
        authoredTicks > 0 ? authoredTicks : static_cast<int>(rate.ticks(seconds(30.0f)));

    // Aimed from the MUZZLE at the target's middle, not from foot to foot: a shot that
    // leaves four elmos up and is aimed level would sail over its target.
    const Fx dx = to[0] - shot.position[0];
    const Fx dy = (interceptor ? to[1] : to[1] + kMuzzleHeight * Fx::fromRatio(1, 2))
                  - shot.position[1];
    const Fx dz = to[2] - shot.position[2];
    const Fx ground = fxHypot(dx, dz);

    // A muzzle velocity of zero is a weapon whose shot is instantaneous — 111 of the 494
    // state one. Rather than special-case an instant hit, it is given a speed that
    // crosses its own maximum range in a single tick, so one code path carries every
    // shot and the arithmetic below never divides by zero.
    const Fx speedPerTick = muzzlePerTick > Fx{} ? muzzlePerTick : weapon.maxRange;

    if (ground <= Fx{}) {
        // Straight up, or at something in the same spot. Neither is worth a division.
        shot.velocity = {Fx{}, dy >= Fx{} ? speedPerTick : -speedPerTick, Fx{}};
        return shot;
    }

    // Flight time IN TICKS, which is the unit everything below is in. The per-second version
    // of this divided by a per-second speed; the shape is identical with the unit of time
    // already folded in.
    const Fx flightTicks = ground / speedPerTick;
    const Fx gravityPerTickSquared = projectileGravityPerTickSquared(rate);

    // FLAT: point at the target and let it fly. ARCED: the same horizontal velocity,
    // with the vertical component chosen so gravity brings it down exactly where the
    // target is — which is the closed-form solution rather than an iteration, because
    // the flight time is already known from the horizontal distance.
    //
    //   y = y0 + vy*t - g*t^2/2   solved for vy at t = flightSeconds
    const Fx vy = shot.arc == unitdef::BallisticArc::None
                    ? dy / flightTicks
                    : dy / flightTicks
                          + Fx::fromRatio(1, 2) * gravityPerTickSquared * flightTicks;

    shot.velocity = {dx / flightTicks, vy, dz / flightTicks};
    return shot;
}

Mag damageArea(std::array<Fx, 3> centre, Fx radiusElmos, Mag damage, int byArmy,
               UnitStore& store, std::span<const Army> armies, UnitId by,
               EventQueue* events, const UnitCatalog* catalog, FeatureStore* features) {
    // The scalar form, kept because it is what two dozen call sites mean — most of them tests
    // asserting blast reach, which is a property of the geometry and has nothing to say
    // about armour. A flat profile answers the same for every class, so this is not an
    // approximation of the call below: it is the same call with a table that has no entries.
    return damageArea(centre, radiusElmos, unitdef::flatDamage(damage), byArmy, store, armies,
                       catalog, by, events, unitdef::TargetLayerMask::Both, features);
}

namespace {
Mag damageTargets(std::array<Fx, 3> centre, Fx radiusElmos,
                  const unitdef::DamageProfile& damage, int byArmy, UnitStore& store,
                  std::span<const Army> armies, const UnitCatalog* catalog, UnitId by,
                  EventQueue* events, unitdef::TargetLayerMask targetLayers, bool damageFriendly,
                  std::optional<UnitIndex> exactTarget,
                  std::optional<UnitIndex> impactTarget, FeatureStore* features = nullptr,
                  bool damageSelf = false, Fx innerRadiusElmos = Fx{},
                  bool shieldPenetrating = false) {
    Mag dealt{};

    // C-086/C-137: area queries (0xF00) include props; ordinary projectile sweeps (0xD00)
    // exclude them. Enumerate the feature pool only for a positive-radius blast. Its IDs can
    // numerically equal unit IDs and must never be resolved through UnitStore.
    if (features != nullptr && radiusElmos > Fx{} && damage.base > Mag{}) {
        for (UnitIndex slot = 0; slot < features->size(); ++slot) {
            if (!features->slotAlive(slot)) continue;
            const auto& wreck = features->all()[slot];
            if (wreck.radiusElmos <= Fx{} || wreck.health <= Mag{}) continue;
            // Use the same upright box approximation as unit blast geometry. Exact authored
            // wreck offsets and orientation need a persisted prop collision shape.
            const Fx radius = wreck.radiusElmos;
            Fx height = catalog != nullptr ? catalog->intel(wreck.fromType).eyeHeight : Fx{};
            if (height <= Fx{}) height = radius * Fx::fromInt(2);
            const std::array<Fx, 3> minimum{wreck.at[0] - radius, wreck.at[1], wreck.at[2] - radius};
            const std::array<Fx, 3> maximum{wreck.at[0] + radius, wreck.at[1] + height, wreck.at[2] + radius};
            if (sphereBoxOverlap(centre, minimum, maximum, radiusElmos, true)) {
                // Prop.OnDamage receives raw damage, not the former unit's armour multiplier.
                dealt += damageFeature(*features, features->idAt(slot), damage.base);
            }
        }
    }

    const std::span<const Transform> transforms = store.transforms();
    const std::span<const MoveState> motion = store.motion();
    const std::span<Health> healths = store.health();
    const auto damageable = [&](UnitIndex slot) {
        if (!damageFriendly) {
            return shootable(byArmy, store, slot, armies);
        }
        if (slot >= healths.size() || !healths[slot].alive()) {
            return false;
        }
        const Army* source = armyFor(byArmy, armies);
        const Army* target = armyFor(armyAt(store, slot), armies);
        return source != nullptr && !source->defeated
               && target != nullptr && !target->defeated
               && (damageSelf || store.idAt(slot) != by);
    };

    // A blast is a sphere against collision boxes, not a centre-only ground circle. A square
    // box corner is at sqrt(2) body radii, so two radii are a cheap conservative broadphase;
    // `sphereBoxOverlap` below remains the answer. Point hits retain their old tolerance.
    const Fx largestBodyRadius = largestRadius(store);
    const Fx reach = radiusElmos > Fx{}
                       ? radiusElmos + largestBodyRadius * Fx::fromInt(2)
                       : std::max(kFxOne, largestBodyRadius);

    // Retail builds one shield list for the whole area blast (`C-143`): the blast sphere must
    // intersect the dome, while a blast centre inside the dome's radius minus 0.1 skips it.
    // Every admitted dome pays once, even if no target beneath it is hit. Coverage is still
    // checked per target, so one admitted dome can shelter every hull below it for that price.
    //
    // Radius-zero damage retains the existing point-hit bridge until projectiles can collide
    // with shield entities: it gathers nearby domes and charges only those covering a target.
    //
    // WHAT IS NOT CHANGED, deliberately: the reduction stays a proportional rescale rather
    // than becoming a flat subtraction, even though retail subtracts flat. `DamageProfile`
    // holds damage already resolved per armour class (`ADR-033`), so `against(c) = A·M(c)`,
    // and scaling by `(A−S)/A` yields `(A−S)·M(c)` — exactly retail's subtract-then-multiply.
    // The two are the same arithmetic in different coordinates; a literal flat subtraction on
    // a resolved profile would be the thing that is wrong.
    struct BlastShield {
        UnitIndex slot;
        std::array<Fx, 3> centre;
        UnitCatalog::ShieldInfo geometry;
        Mag incoming;    ///< damage after this owner's armour multiplier
        Mag absorb;      ///< decided once from the whole blast, spent across every target
        bool covered;    ///< radius-zero compatibility: whether this dome covered the hit
        bool ownerHit = false; ///< whether the owner's own hull took blast damage below
    };
    std::vector<BlastShield> shields;
    const bool areaBlast = radiusElmos > Fx{};

    if (catalog != nullptr && damage.harmful() && catalog->largestShieldRadius() > Fx{}
        && !shieldPenetrating) {
        // A bubble whose CENTRE is far outside the blast can still cover a target inside it,
        // so the search has to be widened by the largest bubble's radius. Querying at the
        // blast radius alone is how the old code came to miss shields it should have found.
        // `reach` already includes collision-box corners. Add only the distance from a covered
        // body to the generator at the centre of its shield bubble.
        const Fx search = reach + catalog->largestShieldRadius();
        for (const UnitIndex slot : store.space().within(centre[0], centre[2], search)) {
            if (!damageable(slot) || slot >= healths.size()) {
                continue;
            }
            const UnitCatalog::ShieldInfo& shield = shieldFor(store, *catalog, slot);
            if (!shield.exists() || !healths[slot].shield.active()
                || store.scriptBitDisabledAt(slot, 0)) {
                continue;
            }
            // shield.lua:100-108 asks the OWNER for its armour multiplier. A shield has no
            // synthetic armour class of its own; two generators under the same blast can
            // therefore take different amounts from the same damage type.
            // `C-396`: the per-shield value already includes owner-armour AND handicap —
            // retail runs each shield through `DealDamage` (`0x0073dbc0`), whose
            // `amount/=(1+h)` divide (`C-428`) reads the TARGET's army, here the
            // owner's. Fixed-point `Mag` has no division, so halve by ratio.
            Mag incoming = damage.against(catalog->armorOf(store.typeAt(slot)));
            if (const Army* ownerArmy = armyFor(armyAt(store, slot), armies);
                ownerArmy != nullptr && ownerArmy->handicap > 0) {
                incoming = incoming * Fx::fromRatio(1, ownerArmy->handicap + 1);
            }
            const std::array<Fx, 3> shieldAt = shieldCentre(shield, transforms[slot]);
            if (areaBlast) {
                const Fx insideRadius = shield.boundingRadiusElmos - Fx::fromRatio(1, 10);
                // A degenerate box is an exact point-distance test using the helper's widened
                // raw squares; ordinary Fx multiplication would saturate above ~362 elmos.
                const bool centreInside =
                    (insideRadius == Fx{} && centre == shieldAt)
                    || sphereBoxOverlap(centre, shieldAt, shieldAt, insideRadius, true);
                if (centreInside
                    || !shieldIntersectsSphere(shield, shieldAt, centre, radiusElmos)) {
                    continue;
                }
            }
            shields.push_back(BlastShield{
                .slot = slot,
                .centre = shieldAt,
                .geometry = shield,
                .incoming = incoming,
                .absorb = std::min(healths[slot].shield.current, incoming),
                .covered = false,
            });
        }
    }

    /// How much the bubbles over `at` take off this shot.
    ///
    /// Summed across every covering bubble rather than stopping at the first, because
    /// overlapping shields stacking is a real Forged Alliance mechanic and the old `break`
    /// silently gave it away — a probe put 150 damage into two overlapping 100-point domes and
    /// drained one to zero while the other never fired.
    const auto shieldedFractionOver = [&shields](UnitIndex target, std::array<Fx, 3> at) {
        Fx absorbed{};
        for (BlastShield& bubble : shields) {
            // A personal bubble shelters only its generator: nearby friendlies
            // under the same blast take it unsheltered. The bubble itself still
            // intercepts as a swept primitive and still charges when admitted.
            // `TransportShield` shelters nobody either — retail's version routes
            // no damage at all and instead denies damage to carrier and cargo
            // inside `damageOne` (`lua/shield.lua:1190-1203`); it stays in the
            // list so an intersecting blast still charges the shield pool.
            if ((bubble.geometry.personalBubble && bubble.slot != target)
                || bubble.geometry.transportShield) {
                continue;
            }
            if (!shieldContains(bubble.geometry, bubble.centre, at)) {
                continue;
            }
            bubble.covered = true;
            absorbed += fraction(bubble.absorb, bubble.incoming);
        }
        return kFxOne - std::min(kFxOne, absorbed);
    };

    const auto damageOne = [&](UnitIndex slot) {
        if (exactTarget && slot != *exactTarget) {
            return;
        }
        if (!damageable(slot)) {
            return;
        }
        // `C-265`'s invulnerability, retail's `SetCanTakeDamage(false)` — the
        // Othuy's script calls it (`seraphimunits.lua:614-700`) and no blueprint
        // key exists, so `UnitCatalog` sets `UnitDef::invulnerable` by id. The
        // gate sits at the one point damage lands: every path — projectile
        // impacts, area blasts, death explosions, overcharge — resolves through
        // this lambda, so the unit is still aimed at and still hit, and simply
        // takes nothing, which is exactly what the retail flag does. What it
        // does NOT gate is `UnitStore::destroy`: retail's `SetCanBeKilled(false)`
        // blocks `Kill()` but never `Destroy()`, which is how the Othuy's own
        // `Lifetime` expiry still removes it.
        if (catalog != nullptr) {
            const unitdef::UnitDef* targetDef = catalog->def(store.typeAt(slot));
            if (targetDef != nullptr && targetDef->invulnerable) {
                return;
            }
            // `C-061`'s second per-target filter: a `NOSPLASHDAMAGE` target is
            // immune to AREA damage — the sphere worker's category test. A
            // point hit (`radiusElmos == 0`) is not splash and still lands.
            if (radiusElmos > Fx{} && targetDef != nullptr
                && targetDef->hasCategory("NOSPLASHDAMAGE")) {
                return;
            }
            // `TransportShield` (`lua/shield.lua:1165-1237`) routes no damage at
            // all: while the shield is up it sets `CanTakeDamage = false` on the
            // transport AND every cargo unit. Denial, not absorption — a blast
            // inside the bubble still lands nothing on carrier or cargo, and
            // the shield pool is charged only by blasts/sweeps that reach the
            // shield itself. `active()` covers the recharge window, so a
            // collapsed transport shield exposes the rack again.
            const auto shieldedByTransport = [&](UnitIndex s) {
                const UnitCatalog::ShieldInfo& sh = shieldFor(store, *catalog, s);
                return sh.transportShield && healths[s].shield.active()
                       && !store.scriptBitDisabledAt(s, 0);
            };
            if (shieldedByTransport(slot)) {
                return;
            }
            if (motion[slot].attached) {
                if (const std::optional<UnitId> parent =
                        store.parentOf(store.idAt(slot));
                    parent && parent->index < healths.size()
                    && shieldedByTransport(parent->index)) {
                    return;
                }
            }
        }
        if (slot >= motion.size()
            || ((static_cast<std::uint8_t>(targetLayers)
                 & static_cast<std::uint8_t>(motion[slot].airborne
                                                  ? unitdef::TargetLayerMask::Air
                                                  : unitdef::TargetLayerMask::Surface))
                == 0)) {
            return;
        }

        const Fx distance = groundDistanceElmos(centre, positionOf(transforms[slot]));

        // WITHIN THE RADIUS IS WITHIN THE RADIUS — no distance falloff, because Forged
        // Alliance has none.
        //
        // This used to be `1 - distance/radius`, which is what Total Annihilation and Spring
        // do and what most people assume every RTS does. Supreme Commander does not. Traced
        // through the retail executable: `DealDamage` (`0x0073dbc0`) is reached from the
        // sphere worker (`0x0073e100`) and the ring worker (`0x0073e5b0`), and between the
        // spatial query and that call the *only* thing that touches the amount is shield
        // absorption — a flat subtraction with no distance term. The target-to-centre delta is
        // computed, but it is written into the damage record as a DIRECTION and never
        // multiplied in. See `docs/fa-exe-analysis-plan.md`, claim `C-061`.
        //
        // The correction matters more than it looks. Under linear falloff the average victim
        // of a blast took roughly half the stated damage; now every one of them takes all of
        // it, so blast weapons hit far harder, more units die per shot, and the wreck and
        // state-hash consequences follow. Blueprint damage numbers finally mean what the
        // blueprint says.
        Fx share{};
        if (radiusElmos <= Fx{}) {
            // A point hit. Only what is essentially AT the centre takes it, and the
            // tolerance is the unit's own radius rather than zero — a shot aimed at
            // a unit's position that lands a tenth of an elmo away has hit it.
            const Fx tolerance =
                std::max(kFxOne, slot < motion.size() ? motion[slot].radiusElmos : kFxOne);
            share = distance <= tolerance ? kFxOne : Fx{};
        } else {
            // Uniform wherever the sphere overlaps the current collision primitive, including
            // the rim. Rechecking at delivery keeps a delayed splash at its recorded point: it
            // neither follows the body originally struck nor misses one that moved into it.
            const Fx bodyRadius = motion[slot].radiusElmos;
            Fx height = catalog != nullptr
                          ? catalog->intel(store.typeAt(slot)).eyeHeight
                          : Fx{};
            if (height <= Fx{}) {
                height = bodyRadius * Fx::fromInt(2);
            }
            const std::array<Fx, 3> feet = positionOf(transforms[slot]);
            const std::array<Fx, 3> minimum{
                feet[0] - bodyRadius, feet[1], feet[2] - bodyRadius};
            const std::array<Fx, 3> maximum{
                feet[0] + bodyRadius, feet[1] + height, feet[2] + bodyRadius};
            share = bodyRadius > Fx{}
                            && sphereBoxOverlap(centre, minimum, maximum, radiusElmos, true)
                      ? kFxOne
                      : Fx{};
        }

        // `C-059`'s ring: a target wholly inside the inner radius takes
        // nothing — the annulus is the region between the two radii. "Wholly"
        // is the farthest box corner, the complement of the overlap test above.
        if (innerRadiusElmos > Fx{} && radiusElmos > Fx{}) {
            const Fx bodyRadius = motion[slot].radiusElmos;
            const std::array<Fx, 3> feet = positionOf(transforms[slot]);
            const Fx farX = (feet[0] > centre[0] ? feet[0] - centre[0]
                                                 : centre[0] - feet[0]) + bodyRadius;
            const Fx farZ = (feet[2] > centre[2] ? feet[2] - centre[2]
                                                 : centre[2] - feet[2]) + bodyRadius;
            Fx height = catalog != nullptr
                            ? catalog->intel(store.typeAt(slot)).eyeHeight
                            : Fx{};
            if (height <= Fx{}) {
                height = bodyRadius * Fx::fromInt(2);
            }
            const Fx farY = feet[1] + height > centre[1]
                                ? feet[1] + height - centre[1]
                                : centre[1] - feet[1];
            if (fxHypot(fxHypot(farX, farZ), farY) < innerRadiusElmos) {
                return;
            }
        }

        if (share <= Fx{}) {
            return;
        }

        // WHAT THIS WEAPON DOES TO THIS TARGET (PLAN2.md §7 P10.1). The armour class comes from
        // the catalog, which is where a type's content was resolved; with no catalog every
        // target is `kDefaultArmor` and a flat profile answers `base` — the pre-P10.1 engine,
        // exactly.
        //
        // LOOKED UP PER TARGET rather than hoisted, because it genuinely varies within one
        // blast: a shell landing between a tank and a bunker hits two armour classes, and that
        // is the whole point of the table.
        const ArmorClass armor =
            catalog != nullptr ? catalog->armorOf(store.typeAt(slot)) : kDefaultArmor;

        // The share is a fraction of the blast, so it is geometry: `Fx`. Multiplying a `Mag`
        // by an `Fx` is how a rate or a fraction becomes an amount, and it is the one mixed
        // operation the two types have.
        //
        // ORDER USED TO MATTER HERE and no longer does, which is worth saying rather than
        // silently deleting: the armour lookup ran first and a distance falloff scaled what it
        // left. `C-061` removed the falloff, so the share is now 1 or 0 and the two operations
        // commute. The lookup stays inside the loop because the armour CLASS still varies per
        // target — a shell landing between a tank and a bunker hits two classes.
        // WHAT THE BUBBLES OVER **THIS** TARGET TAKE OFF THE SHOT. Tested against the target's
        // own position, which is the whole of `C-110`: a unit is sheltered when it is under a
        // dome, not when the explosion happens to be.
        const Fx shielded = shieldedFractionOver(slot, positionOf(transforms[slot]));
        if (shielded <= Fx{}) {
            return;   // fully covered: this target takes nothing at all
        }

        Mag wanted = damage.against(armor) * share * shielded;
        // `C-060`'s handicap divide, in retail's place between armour and the
        // non-positive return: the TARGET's army's `handicap` scales the
        // amount down — `/(h+1)`, so the default zero changes nothing.
        if (const Army* targetArmy = armyFor(armyAt(store, slot), armies);
            targetArmy != nullptr && targetArmy->handicap > 0) {
            wanted = wanted * Fx::fromRatio(1, targetArmy->handicap + 1);
        }
        // Retail returns after mitigation when the final amount is non-positive. Besides
        // preventing negative damage from healing, this matters for the shipped 0.0 armour
        // multipliers: no `UnitDamaged` callback is raised for a blow that became nothing.
        if (wanted <= Mag{}) {
            return;
        }
        const Mag applied = std::min(healths[slot].current, wanted);
        healths[slot].current -= applied;
        dealt += applied;
        // A shield owner's own hull hit below already received its unshielded
        // remainder through `damageOne` — the charge loop must not forward the
        // same excess a second time (`PassOverkillDamage` below).
        for (BlastShield& bubble : shields) {
            if (bubble.slot == slot) {
                bubble.ownerHit = true;
            }
        }
        if (healths[slot].current <= Mag{}) {
            // `C-146`/`Unit.lua:803-808`: the killing blow's excess is the
            // wreck's overkill ratio numerator — `wanted` is the pre-clipping
            // amount, `applied` what health could absorb, so their difference
            // is exactly retail's `-excess`. Non-damage kills never set this,
            // which is what makes their wrecks zero-value like retail's.
            healths[slot].overkillExcess = wanted - applied;
        }

        // WHO DID IT, recorded on the unit rather than carried in the event alone — because the
        // event that needs it most is the DEATH, and a death is noticed a pass later by
        // `retireDead`, which sees only that health reached zero. Overwritten by each hit, so
        // the kill goes to whoever landed the last blow: the same rule Recoil's attacker triple
        // follows, and the only one that does not need a damage ledger per unit.
        healths[slot].lastHitBy = by;

        emit(events, Event{
                         .kind = EventKind::UnitDamaged,
                         .unit = store.idAt(slot),
                         .instigator = by,
                         .army = armyAt(store, slot),
                         // Retail publishes the incoming amount before health clips overkill.
                         .amount = wanted,
                         .at = positionOf(transforms[slot]),
                     });
    };

    // The grid returns ascending slots. Retain the contacted handle in this merge so slot order
    // stays stable, but damageOne rechecks its CURRENT primitive against the recorded sphere.
    bool impactHandled = false;
    for (const UnitIndex slot : store.space().within(centre[0], centre[2], reach)) {
        if (impactTarget && !impactHandled && *impactTarget < slot) {
            damageOne(*impactTarget);
            impactHandled = true;
        }
        damageOne(slot);
        impactHandled = impactHandled || (impactTarget && slot == *impactTarget);
    }
    if (impactTarget && !impactHandled) {
        damageOne(*impactTarget);
    }

    // THE BUBBLES ARE CHARGED LAST, and each exactly once however many targets it sheltered —
    // retail decides a shield's absorption up front and runs the shield itself through the
    // damage path afterwards (`C-062`). Charging inside the target loop instead would drain a
    // dome once per unit standing under it, which is a different and much harsher game.
    //
    // Area-blast admission itself incurs the charge. Radius-zero compatibility still requires
    // actual coverage because it has no blast sphere to intersect with the dome.
    for (const BlastShield& bubble : shields) {
        if ((!areaBlast && !bubble.covered) || bubble.absorb <= Mag{}) {
            continue;
        }
        Health& owner = healths[bubble.slot];
        const UnitCatalog::ShieldInfo& shield = shieldFor(store, *catalog, bubble.slot);
        const Mag absorbed = std::min(owner.shield.current, bubble.absorb);
        // Retail `PassOverkillDamage` (`shield.lua` `OnDamage`/`GetOverkill`,
        // corpus `UAL0303_unit.bp:78`): the excess over remaining shield
        // health reaches the owner's hull through `DoTakeDamage` — here the
        // same `DealDamage` armour+handicap value the shield itself absorbed.
        // The forward fires only when the owner's hull was NOT hit in the
        // target loop: a `damageOne` hit already delivered the unshielded
        // remainder, and forwarding `incoming - oldShield` on top would
        // charge the same excess twice. (The old `absorb > absorbed` arm
        // could never fire — `absorbed` is `min(current, absorb)` by
        // construction — so the live retail condition is collapse with no
        // hull hit, computed as `incoming - oldShield` like `GetOverkill`.)
        const Mag overkill = shield.passOverkillDamage && !bubble.ownerHit
                                 ? bubble.incoming - absorbed
                                 : Mag{};
        owner.shield.current -= absorbed;
        owner.shield.regenDelayRemaining = shield.regenDelay;
        dealt += absorbed;
        emit(events, Event{.kind = EventKind::ShieldDamaged,
                           .unit = store.idAt(bubble.slot),
                           .instigator = by,
                           .army = armyAt(store, bubble.slot),
                           .amount = absorbed,
                           .at = centre});

        if (owner.shield.current <= Mag{}) {
            owner.shield.current = Mag{};
            owner.shield.regenDelayRemaining = 0;
            owner.shield.rechargeRemaining = shield.recharge;
            owner.shield.rechargeRestoresFull = true;
            emit(events, Event{.kind = EventKind::ShieldCollapsed,
                               .unit = store.idAt(bubble.slot),
                               .instigator = by,
                               .army = armyAt(store, bubble.slot),
                               .at = centre});
            if (overkill > Mag{} && owner.current > Mag{}) {
                const Mag hullTaken = std::min(owner.current, overkill);
                owner.current -= hullTaken;
                dealt += hullTaken;
                owner.lastHitBy = by;
                if (owner.current <= Mag{}) {
                    // `C-146`/`Unit.lua:803-808` through the forward: the
                    // wreck's overkill ratio numerator is the HULL excess —
                    // what the forward could not fit — not the shield excess.
                    owner.overkillExcess = overkill - hullTaken;
                }
                emit(events, Event{
                                 .kind = EventKind::UnitDamaged,
                                 .unit = store.idAt(bubble.slot),
                                 .instigator = by,
                                 .army = armyAt(store, bubble.slot),
                                 .amount = overkill,
                                 .at = positionOf(transforms[bubble.slot]),
                             });
            }
        }
    }

    return dealt;
}

} // namespace

Mag damageRing(std::array<Fx, 3> centre, Fx innerRadiusElmos, Fx outerRadiusElmos,
               const unitdef::DamageProfile& damage, int byArmy, UnitStore& store,
               std::span<const Army> armies, const UnitCatalog* catalog, UnitId by,
               EventQueue* events, unitdef::TargetLayerMask targetLayers,
               FeatureStore* features) {
    return damageTargets(centre, outerRadiusElmos, damage, byArmy, store, armies,
                         catalog, by, events, targetLayers, false, std::nullopt,
                         std::nullopt, features, false, innerRadiusElmos);
}

namespace {

[[nodiscard]] Mag damageTarget(UnitIndex target, const unitdef::DamageProfile& damage,
                               int byArmy, UnitStore& store, std::span<const Army> armies,
                               const UnitCatalog* catalog, UnitId by, EventQueue* events,
                               unitdef::TargetLayerMask targetLayers,
                               bool friendlyFire, bool shieldPenetrating) {
    if (target >= store.transforms().size()) {
        return Mag{};
    }
    // `C-088`: a redirected missile's `DamageFriendly`/`DamageSelf` — the
    // point hit admits the source side, the launcher included.
    return damageTargets(positionOf(store.transforms()[target]), Fx{}, damage, byArmy, store,
                          armies, catalog, by, events, targetLayers, friendlyFire, target,
                          std::nullopt, nullptr, friendlyFire, Fx{}, shieldPenetrating);
}

} // namespace

Mag damageArea(std::array<Fx, 3> centre, Fx radiusElmos,
               const unitdef::DamageProfile& damage, int byArmy, UnitStore& store,
               std::span<const Army> armies, const UnitCatalog* catalog, UnitId by,
               EventQueue* events, unitdef::TargetLayerMask targetLayers, FeatureStore* features) {
    return damageTargets(centre, radiusElmos, damage, byArmy, store, armies, catalog, by,
                          events, targetLayers, false, std::nullopt, std::nullopt, features);
}

/// The part of a shot's tick that touches only the shot and the world —
/// lifetime, guidance, gravity, integration and the Aeon flare divert — shared
/// by the fork-joined flight pass and the serial interceptor path below.
///
/// Returns the tick-start position the swept segment begins at, captured
/// BEFORE integration, exactly where the serial loop captured it.
///
/// Writes only `shot`: a lane can run it on its own shot without reading or
/// writing anything another lane owns, which is the whole of what
/// ADR-036/D15 asks of the parallel phase. `redirectMissile` is deliberately
/// NOT in here — it writes the shared `redirects` cooldowns, so it runs in the
/// serial apply walk where ordering is defined.

[[nodiscard]] std::array<Fx, 3> advanceFlight(
    Projectile& shot, Fx gravityPerTickSquared, const UnitStore& store,
    const UnitCatalog* catalog, std::span<const Army> armies,
    const Terrain& terrain) noexcept {
    --shot.ticksRemaining;

    // `C-204`'s water gates, in retail's `MotionTick` order. `inWater`
    // (`proj+0x334`) is recomputed from the TICK-START position (`0x6a26d9`),
    // before this tick's integration — a shot crossing the surface this tick
    // answers next tick. `DestroyOnWater` (`0x6a27a3`) then kills the shot
    // outright: no impact, no damage, the same silent removal retail's
    // `Entity::Destroy` performs.
    shot.inWater = terrain.hasWater() && shot.position[1] < terrain.waterLevel();
    if (shot.destroyOnWater && shot.inWater) {
        shot.ticksRemaining = 0;
        return shot.position;
    }

    const std::array<Fx, 3> oldVelocity = shot.velocity;
    // `RedirectingState.Main`'s `other:TrackTarget(false)` (`C-088`): the
    // returned shot's steering ends when the rate cycle does. The budget
    // clears WITH the mark — a coasting shot flies straight and the gravity
    // gate below reads it as non-tracking, matching a Lua projectile whose
    // tracking flag is off.
    if (shot.trackTicksRemaining > 0 && --shot.trackTicksRemaining == 0) {
        shot.guidanceTarget = UnitId{};
        shot.turnPerTick = 0;
    }
    if (store.alive(shot.guidanceTarget) && shot.turnPerTick > 0) {
        const auto target = positionOf(store.transforms()[shot.guidanceTarget.index]);
        const Fx dx = target[0] - shot.position[0];
        const Fx dy = target[1] + kMuzzleHeight * Fx::fromRatio(1, 2) - shot.position[1];
        const Fx dz = target[2] - shot.position[2];
        const Brad yaw = fxBearing(shot.velocity[0], shot.velocity[2]);
        const Brad pitch = fxBearing(shot.velocity[1], fxHypot(shot.velocity[0], shot.velocity[2]));
        // A bounded yaw/pitch pursuit controller, not a claim of retail's native
        // steering law. Both axes share the authored angular budget.
        const auto error = [](Brad from, Brad to) {
            const std::uint16_t wrapped = static_cast<std::uint16_t>(to - from);
            return wrapped > kBradHalfTurn ? static_cast<std::int32_t>(wrapped) - 65536
                                           : static_cast<std::int32_t>(wrapped);
        };
        const Fx yawError = Fx::fromInt(error(yaw, fxBearing(dx, dz)));
        const Fx pitchError = Fx::fromInt(error(pitch, fxBearing(dy, fxHypot(dx, dz))));
        const Fx length = fxHypot(yawError, pitchError);
        const Fx fraction = length > Fx{} ? std::min(Fx::fromInt(1), Fx::fromInt(shot.turnPerTick) / length)
                                          : Fx{};
        const Brad nextYaw = static_cast<Brad>(yaw + (yawError * fraction).raw() / (1 << kFxFractionalBits));
        const Brad nextPitch = static_cast<Brad>(pitch + (pitchError * fraction).raw() / (1 << kFxFractionalBits));
        Fx speed = fxHypot(fxHypot(shot.velocity[0], shot.velocity[2]), shot.velocity[1]);
        if (shot.maxSpeedPerTick > Fx{}) {
            speed = std::min(shot.maxSpeedPerTick, speed + shot.accelerationPerTickSquared);
        }
        shot.velocity = {fxSin(nextYaw) * fxCos(nextPitch) * speed,
                         fxSin(nextPitch) * speed, fxCos(nextYaw) * fxCos(nextPitch) * speed};
    }
    // `C-172`: gravity is per-projectile, never global. An arced shot gets the
    // ballistic term it was solved for; a `UseGravity` shot gets the same
    // downward accel — except a TRACKING shot, whose steering owns the
    // velocity vector (retail's `TrackTarget` suppresses the accel).
    const bool tracking = shot.turnPerTick > 0;
    if (shot.arc != unitdef::BallisticArc::None || (shot.useGravity && !tracking)) {
        shot.velocity[1] -= gravityPerTickSquared;
    }

    const std::array<Fx, 3> from = shot.position;
    // Velocity is already per tick. Retail integrates the average before and after this
    // tick's acceleration; the delta form avoids overflowing `old + new` before halving.
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const Fx averageVelocity =
            oldVelocity[axis]
            + (shot.velocity[axis] - oldVelocity[axis]) * Fx::fromRatio(1, 2);
        shot.position[axis] += averageVelocity;
    }

    // `C-171`'s weave: a per-axis triangle oscillation — out to the rolled
    // offset at mid-period, back to the course line at the boundary — tapered
    // by `min(1, dist/maxZigZag)` measured to the live guidance target, else
    // the launch aim. The applied displacement is subtracted first so the
    // oscillation never accumulates: a bounded weave, not a random walk.
    if (shot.zigZagAmplitudeElmos > Fx{} && shot.zigZagPeriodTicks > 0) {
        const std::array<Fx, 3> anchor =
            store.alive(shot.guidanceTarget)
                ? positionOf(store.transforms()[shot.guidanceTarget.index])
                : shot.aimPoint;
        const Fx dist = fxHypot(fxHypot(anchor[0] - shot.position[0],
                                        anchor[2] - shot.position[2]),
                                anchor[1] - shot.position[1]);
        const Fx taper = std::min(Fx::fromInt(1), dist / shot.zigZagAmplitudeElmos);
        // Triangle phase: 0→1 over the first half-period, 1→0 over the
        // second — the shot is back on course exactly when the next roll
        // fires, so the boundary is continuous.
        const int elapsed = shot.zigZagPeriodTicks - shot.zigZagNextRoll;
        const int half = std::max(1, shot.zigZagPeriodTicks / 2);
        const Fx phase = elapsed <= half
            ? Fx::fromInt(elapsed) / Fx::fromInt(half)
            : Fx::fromInt(shot.zigZagPeriodTicks - elapsed) / Fx::fromInt(half);
        const Fx scale = shot.zigZagAmplitudeElmos * taper * phase;
        const std::array<Fx, 3> weave{shot.zigZagOffsetX * scale,
                                      shot.zigZagOffsetY * scale,
                                      shot.zigZagOffsetZ * scale};
        for (std::size_t axis = 0; axis < 3; ++axis) {
            shot.position[axis] += weave[axis] - shot.zigZagApplied[axis];
        }
        shot.zigZagApplied = weave;
    }

    // `StayUnderwater` (`C-204`, `0x006a2f31`): while the shot is in the water
    // its position Y is pinned just under the waterline — POSITION only, never
    // velocity, so a torpedo keeps its speed and simply cannot climb out.
    // Retail runs the clamp after integration and before the pending transform
    // is set, so the sweep below sees the clamped point exactly as `C-168`'s
    // does.
    if (shot.stayUnderwater && shot.inWater
        && shot.position[1] > terrain.waterLevel() - kStayUnderwaterClampElmos) {
        shot.position[1] = terrain.waterLevel() - kStayUnderwaterClampElmos;
    }

    // Aeon flares divert before anything impacts: a retargeted shot must not resolve
    // a unit hit on its pre-diversion course in the same tick (`C-088` (c)).
    divertToFlareOwner(shot, store, catalog, armies);
    return from;
}

/// Everything a shot's sweep decided this tick, held until the serial apply
/// walk reaches it. The lane that flew the shot computed these against the
/// same read-only world the serial pass would have, so applying them in list
/// order reproduces the serial pass exactly.
struct StagedFlight {
    std::array<Fx, 3> position{};
    std::array<Fx, 3> velocity{};
    UnitId guidanceTarget{};
    UnitId impactTarget{};
    int ticksRemaining = 0;
    ImpactType pendingImpact = ImpactType::Invalid;
    bool inWater = false;
    Fx depthChargeRadiusElmos{};
    std::array<Fx, 3> zigZagApplied{};
    int trackTicksRemaining = 0;
    std::int32_t turnPerTick = 0;
    bool computed = false;
};

/// The unit/terrain sweep a flying shot ends its tick with: strike detection,
/// the C-168 proximity fallback, and the ground-miss test. Writes the outcome
/// onto `shot` — pending impact, target, snapped position. Interceptors never
/// reach it: they take their own branch in the apply walk.
void sweepFlight(Projectile& shot, std::array<Fx, 3> from,
                 const UnitStore& store, std::span<const Army> armies,
                 const UnitCatalog* catalog, const Terrain& terrain) {
    // A `DestroyOnWater` shot killed this tick (`C-204`) is gone before the
    // sweep runs — retail's `Entity::Destroy` precedes the collision pass, so
    // it cannot hit anything on the tick it dies.
    if (shot.destroyOnWater && shot.inWater) {
        return;
    }
    // TWO ways a shot ends, and both are needed.
    //
    // It HITS something: the first hostile body on the extended sweep, or a body inside
    // C-168's old-position sphere when motion is too small for a sweep.
    //
    // Or it reaches the GROUND, which is what a miss does. Height is the test there
    // rather than proximity, because a near miss must land rather than fly on and hit
    // whatever happens to be behind it.
    // `C-169`'s surface block runs BEFORE the entity sweep: a segment
    // crossing the water plane meets it at a single fraction — straight-line
    // flight, one crossing at most — and raises `IMPACT_Water` there. The
    // flat field's seabed (y 0) sits far below the 80-elmo waterline
    // (corpus: 209 `DestroyOnWater = true` vs 77 false — the default kill
    // is the surface blast, not silent removal), so the water plane wins
    // where both are crossed. `DestroyOnWater` shots never reach here: `C-204`
    // kills them silently above, before the sweep runs. Retail's water
    // enter/exit tests run in both directions (`OnEnterWater` on the way
    // down, `OnExitWater` on the way up), so an upward broach crosses the
    // same plane: below-to-at-or-above counts exactly like above-to-at-or-below.
    std::optional<SweepFraction> waterHit;
    if (terrain.hasWater() && !shot.stayUnderwater) {
        const Fx fromDelta = from[1] - terrain.waterLevel();
        const Fx toDelta = shot.position[1] - terrain.waterLevel();
        const bool crossesDown = fromDelta > Fx{} && toDelta <= Fx{};
        const bool crossesUp = fromDelta < Fx{} && toDelta >= Fx{};
        if (crossesDown || crossesUp) {
            const Fx fromAbs = fromDelta > Fx{} ? fromDelta : Fx{} - fromDelta;
            const Fx toAbs = toDelta > Fx{} ? toDelta : Fx{} - toDelta;
            const FxWide spanRaw = FxWide{fromAbs.raw()} + FxWide{toAbs.raw()};
            if (spanRaw > 0) {
                waterHit = static_cast<SweepFraction>(
                    (FxWide{fromAbs.raw()} * kSweepOne) / spanRaw);
            } else {
                waterHit = SweepFraction{};
            }
        }
    }
    const std::optional<SweptHit> struck =
        firstStruck(shot, from, shot.position, store, armies, catalog);
    const std::optional<SweepFraction> groundHit =
        terrainEntry(from, shot.position, terrain);
    // The water plane pre-empts both: retail's surface tests run before the
    // entity sweep, and the crossing fraction sits ahead of any hull behind
    // the splash on a falling segment. `hitUnit`'s ground comparison is
    // untouched — water only wins where the segment actually crossed it.
    const bool hitWater = waterHit
        && (!struck || struck->proximityFallback || *waterHit < struck->fraction);
    if (hitWater) {
        for (std::size_t axis = 0; axis < 3; ++axis) {
            shot.position[axis] =
                interpolateSweep(from[axis], shot.position[axis], *waterHit);
        }
        shot.position[1] = terrain.waterLevel();
        shot.pendingImpact = ImpactType::Water;
        shot.impactTarget = {};
        return;
    }
    // Retail skips the fallback entity query entirely once this tick has a surface hit.
    const bool hitUnit =
        struck
        && (!groundHit
            || (!struck->proximityFallback
                && struck->fraction < *groundHit));

    if (!hitUnit && !groundHit) {
        if (shot.ticksRemaining <= 0) {
            shot.pendingImpact = shot.position[1] < terrain.waterLevel()
                                   ? ImpactType::Underwater
                                   : ImpactType::Air;
            shot.impactTarget = {};
        }
        return;
    }

    if (hitUnit) {
        if (struck->proximityFallback) {
            shot.position = from;
        } else {
            for (std::size_t axis = 0; axis < 3; ++axis) {
                shot.position[axis] =
                    interpolateSweep(from[axis], shot.position[axis], struck->fraction);
            }
        }
        shot.impactTarget = store.idAt(struck->slot);
        if (struck->shield) {
            shot.pendingImpact = ImpactType::Shield;
        } else if (shot.position[1] < terrain.waterLevel()) {
            shot.pendingImpact = ImpactType::UnitUnderwater;
        } else {
            shot.pendingImpact = store.motion()[struck->slot].airborne
                                   ? ImpactType::UnitAir
                                   : ImpactType::Unit;
        }
    } else {
        for (std::size_t axis = 0; axis < 3; ++axis) {
            shot.position[axis] =
                interpolateSweep(from[axis], shot.position[axis], *groundHit);
        }
        shot.position[1] = terrain.heightAt(shot.position[0], shot.position[2]);
        shot.pendingImpact = ImpactType::Terrain;
        shot.impactTarget = {};
    }
}

/// One pending impact resolved in place: the C-173 event, then the damage —
/// single-target or area — and finally the shot's own fields reset for
/// removal. This writes the world (health, features, events), which is why it
/// is the segment boundary the parallel flight phases are built around.
void resolvePendingImpact(Projectile& shot, std::vector<Projectile>& projectiles,
                          UnitStore& store, std::span<const Army> armies,
                          const UnitCatalog* catalog, EventQueue* events,
                          FeatureStore* features) {
    const UnitId target = store.alive(shot.impactTarget)
                            ? shot.impactTarget
                            : UnitId{};
    emit(events, Event{
                     .kind = EventKind::ProjectileImpact,
                     .unit = target,
                     .instigator = shot.firedBy,
                     .army = shot.firedByArmy,
                     // The BASE, because an event says what was thrown rather than
                     // what each target took — `UnitDamaged` carries the latter.
                     .amount = shot.damage.base,
                     .at = shot.position,
                     .impactType = shot.pendingImpact,
                     .blastRadiusElmos = shot.damageRadiusElmos,
                     .visualId = shot.visualId,
                     .visualDirection = shot.velocity,
                 });
    // `shield.lua` `Shield.OnCollisionCheck` (`C-397`): a penetrating shot's
    // shield refused the collision, so its damage admits no bubble either —
    // the point hit and its blast land on the hull beneath.
    const bool shieldPenetrating = penetratesShield(shot);
    if (shot.damageRadiusElmos <= Fx{}) {
        if (target.generation != 0) {
            (void)damageTarget(target.index, shot.damage, shot.firedByArmy, store,
                               armies, catalog, shot.firedBy, events,
                               shot.targetLayers, shot.friendlyFire, shieldPenetrating);
        }
    } else {
        const std::optional<UnitIndex> impactTarget = target.generation != 0
                                                        ? std::optional<UnitIndex>{
                                                              target.index}
                                                        : std::nullopt;
        // `C-262`: a ringed warhead resolves as two nested discs — the Lua
        // controllers' swept `DamageRing` bands each apply the ring's full
        // damage once, so the union over the sweep is a disc per ring. The
        // inner disc lands first, matching `explodeOnDeath`'s order.
        if (shot.innerRing.harmful() && shot.innerRingRadiusElmos > Fx{}) {
            (void)damageTargets(shot.position, shot.innerRingRadiusElmos,
                                 shot.innerRing, shot.firedByArmy, store, armies,
                                 catalog, shot.firedBy, events, shot.targetLayers,
                                 shot.friendlyFire || shot.splashFriendly, std::nullopt, impactTarget,
                                 features, shot.friendlyFire, Fx{}, shieldPenetrating);
        }
        if (shot.outerRing.harmful() && shot.outerRingRadiusElmos > Fx{}) {
            (void)damageTargets(shot.position, shot.outerRingRadiusElmos,
                                 shot.outerRing, shot.firedByArmy, store, armies,
                                 catalog, shot.firedBy, events, shot.targetLayers,
                                 shot.friendlyFire || shot.splashFriendly, std::nullopt, impactTarget,
                                 features, shot.friendlyFire, Fx{}, shieldPenetrating);
        }
        (void)damageTargets(shot.position, shot.damageRadiusElmos, shot.damage,
                            shot.firedByArmy, store, armies, catalog, shot.firedBy,
                            events, shot.targetLayers,
                            shot.friendlyFire || shot.splashFriendly, std::nullopt,
                            impactTarget, features, shot.friendlyFire, Fx{},
                            shieldPenetrating);
        // `C-086`: the area path queries 0xF00, which includes projectiles — a
        // blast overlapping a hostile in-flight missile damages its authored
        // pool like a contact hit, never the firing side's own shots. A ringed
        // warhead resolves the union of its discs (inner first, then outer,
        // matching `explodeOnDeath`'s order), so each band chips the shots it
        // overlaps: a missile inside the outer ring but beyond the small main
        // radius still takes the ring's damage.
        const auto chipBand = [&](Fx radiusElmos, Mag amount) {
            if (radiusElmos <= Fx{} || amount <= Mag{}) {
                return;
            }
            for (Projectile& other : projectiles) {
                if (&other == &shot || other.ticksRemaining <= 0
                    || other.pendingImpact != ImpactType::Invalid
                    || !projectileHostile(shot.firedByArmy, other, armies)) {
                    continue;
                }
                const Fx dx = other.position[0] - shot.position[0];
                const Fx dy = other.position[1] - shot.position[1];
                const Fx dz = other.position[2] - shot.position[2];
                if (fxHypot(fxHypot(dx, dz), dy) > radiusElmos) {
                    continue;
                }
                if (other.maxHealth > Mag{}) {
                    other.health -= amount;
                }
                if (other.maxHealth <= Mag{} || other.health <= Mag{}) {
                    other.pendingImpact = ImpactType::Invalid;
                    other.impactTarget = {};
                    other.ticksRemaining = 0;
                }
            }
        };
        if (shot.innerRing.harmful() && shot.innerRingRadiusElmos > Fx{}) {
            chipBand(shot.innerRingRadiusElmos, shot.innerRing.base);
        }
        if (shot.outerRing.harmful() && shot.outerRingRadiusElmos > Fx{}) {
            chipBand(shot.outerRingRadiusElmos, shot.outerRing.base);
        }
        chipBand(shot.damageRadiusElmos, shot.damage.base);
    }

    // Recoil Metal has no Lua projectile lifecycle yet, so retain its established
    // destroy-after-impact policy after reproducing the native one-tick timing.
    shot.pendingImpact = ImpactType::Invalid;
    shot.impactTarget = {};
    shot.ticksRemaining = 0;
}

void advanceProjectiles(std::vector<Projectile>& projectiles, UnitStore& store,
                        std::span<const Army> armies, const Terrain& terrain, TickRate rate,
                        EventQueue* events, const UnitCatalog* catalog,
                        std::span<MissileRedirect> redirects, FeatureStore* features,
                        RandomStream* random) {
    const Fx gravityPerTickSquared = projectileGravityPerTickSquared(rate);
    // Redirect rate cycles tick down whether or not a missile arrives — a unit that just
    // spent its redirect watches for exactly one full cycle (`C-088` MissileRedirect).
    for (MissileRedirect& redirect : redirects) {
        if (redirect.remaining > 0) {
            --redirect.remaining;
        }
    }
    std::vector<ProjectileTickStart> starts;
    starts.reserve(projectiles.size());
    for (const Projectile& shot : projectiles) {
        starts.push_back({.position = shot.position,
                          .inFlight = shot.ticksRemaining > 0
                                      && shot.pendingImpact == ImpactType::Invalid});
    }

    // `C-171`'s weave re-roll, SERIAL and in list order before any segment
    // flies: the draws come from the match's one stream, and a parallel lane
    // cannot consume them deterministically. A shot whose period elapsed
    // draws three uniforms in [-1, 1) — the offset it walks toward over the
    // next period. The weave itself is applied in `advanceFlight`.
    if (random != nullptr) {
        for (Projectile& shot : projectiles) {
            if (shot.ticksRemaining <= 0 || shot.zigZagAmplitudeElmos <= Fx{}
                || shot.zigZagPeriodTicks <= 0) {
                continue;
            }
            if (shot.zigZagNextRoll > 0) {
                --shot.zigZagNextRoll;
                continue;
            }
            shot.zigZagNextRoll = shot.zigZagPeriodTicks;
            const auto uniform = [&]() {
                // [0, 2^32) → [-1, 1) in fixed point: top 16 bits doubled
                // minus one full fraction.
                return Fx::fromRaw(static_cast<std::int32_t>(random->next() >> 16) * 2
                                   - (1 << kFxFractionalBits));
            };
            shot.zigZagOffsetX = uniform();
            shot.zigZagOffsetY = uniform();
            shot.zigZagOffsetZ = uniform();
        }
    }

    // FLIGHT, fork-joined in segments (ADR-036/D15). A flying shot's sweep
    // reads the UNIT world — alive flags, shields, airborne layers — and a
    // pending-impact resolution WRITES that world, so the shots between two
    // impacts must fly against exactly the state their serial position
    // implies: after every earlier resolution, before every later one. The
    // list is therefore split at each pending impact; a segment's flight runs
    // in parallel (each lane's shot reads read-only state and writes only its
    // own staged outcome), its outcomes land in list order, and the boundary
    // impact resolves where the serial pass resolved it.
    //
    // Staying serial inside a segment's apply walk:
    //   * interceptor shots — their sweep reads OTHER shots' live fields, a
    //     world that only exists in the mixed state the ordered walk produces;
    //   * `redirectMissile` — it spends a shared `redirects` cooldown.
    std::vector<StagedFlight> staged(projectiles.size());

    // One segment [lo, hi): parallel flight, then the ordered apply walk.
    const auto runSegment = [&](std::size_t lo, std::size_t hi) {
        rm::parallelFor(hi - lo, [&](std::size_t first, std::size_t last) {
            for (std::size_t i = lo + first; i < lo + last; ++i) {
                const Projectile& shot = projectiles[i];
                if (shot.ticksRemaining <= 0 || shot.interceptor) {
                    continue;
                }
                // The helpers mutate a Projectile, so the lane flies a COPY:
                // the staged outcome is the per-slot write, and the live list
                // keeps its tick-start values for the ordered walk below to
                // reproduce the mixed read pattern the serial pass made.
                Projectile flying = shot;
                const std::array<Fx, 3> from = advanceFlight(
                    flying, gravityPerTickSquared, store, catalog, armies, terrain);
                sweepFlight(flying, from, store, armies, catalog, terrain);
                staged[i] = StagedFlight{
                    .position = flying.position,
                    .velocity = flying.velocity,
                    .guidanceTarget = flying.guidanceTarget,
                    .impactTarget = flying.impactTarget,
                    .ticksRemaining = flying.ticksRemaining,
                    .pendingImpact = flying.pendingImpact,
                    .inWater = flying.inWater,
                    .depthChargeRadiusElmos = flying.depthChargeRadiusElmos,
                    .zigZagApplied = flying.zigZagApplied,
                    .trackTicksRemaining = flying.trackTicksRemaining,
                    .turnPerTick = flying.turnPerTick,
                    .computed = true,
                };
            }
        });

        for (std::size_t i = lo; i < hi; ++i) {
            Projectile& shot = projectiles[i];
            if (shot.ticksRemaining <= 0) {
                // Inert at tick start — or killed by an earlier interceptor,
                // in which case its staged flight is dropped like the serial
                // pass dropped the un-run iteration.
                continue;
            }

            if (shot.interceptor) {
                // The whole iteration runs inline: its flight mutates only the
                // shot, but the interception sweep reads every other shot's
                // live fields — decidable only at this point in the walk.
                const std::array<Fx, 3> from = advanceFlight(
                    shot, gravityPerTickSquared, store, catalog, armies, terrain);
                // The Cybran redirect answers second: it only fires on shots the
                // flare ignored.
                redirectMissile(shot, store, armies, redirects, rate);

                // C-087: interception DAMAGES; it does not force-destroy. The struck
                // shot dies only when its authored pool (`Defense.MaxHealth`:
                // tacticals 1-3, nukes 25) runs out; a shot with no authored pool
                // dies to any damage, and the interceptor itself is consumed on
                // contact either way.
                if (shot.damage.base > Mag{}) {
                    if (Projectile* target = interceptedProjectile(
                            shot, from, shot.position, projectiles, starts, armies)) {
                        if (target->maxHealth > Mag{}) {
                            target->health -= shot.damage.base;
                        }
                        if (target->maxHealth <= Mag{} || target->health <= Mag{}) {
                            target->pendingImpact = ImpactType::Invalid;
                            target->impactTarget = {};
                            target->ticksRemaining = 0;
                        }
                        shot.ticksRemaining = 0;
                    }
                }
                continue;
            }

            const StagedFlight& flight = staged[i];
            if (!flight.computed) {
                continue;  // unreachable for a live flying shot; kept as the
                           // cost of stating the invariant rather than asserting it
            }
            shot.position = flight.position;
            shot.velocity = flight.velocity;
            shot.guidanceTarget = flight.guidanceTarget;
            shot.turnPerTick = flight.turnPerTick;
            shot.trackTicksRemaining = flight.trackTicksRemaining;
            shot.ticksRemaining = flight.ticksRemaining;
            shot.inWater = flight.inWater;
            shot.depthChargeRadiusElmos = flight.depthChargeRadiusElmos;
            shot.zigZagApplied = flight.zigZagApplied;

            // Redirect AFTER flight, BEFORE the outcome — the serial pass's
            // order. Its decision reads the staged position and lifetime just
            // applied, matching what the serial sweep order showed it.
            redirectMissile(shot, store, armies, redirects, rate);
            // The depth-charge divert answers in the same slot: a TORPEDO the
            // flare ignored (flares match MISSILE, never TORPEDO) is turned
            // onto the in-flight charge whose radius it entered.
            divertToDepthChargeOwner(shot, projectiles, armies);
            if (flight.pendingImpact != ImpactType::Invalid) {
                // A hit is geometric — a redirect that killed the shot this
                // tick cannot unmake the contact the serial sweep still saw.
                shot.pendingImpact = flight.pendingImpact;
                shot.impactTarget = flight.impactTarget;
            } else if (shot.ticksRemaining <= 0
                       && !(shot.destroyOnWater && shot.inWater)) {
                // The redirect's kill IS the serial sweep's expiry gate: the
                // staged sweep ran while the shot still had lifetime, so a
                // no-hit flight now earns the same Air/Underwater impact the
                // serial pass gave a shot that died this tick. A
                // `DestroyOnWater` kill is EXCLUDED (`C-204`): retail's
                // `Entity::Destroy` is silent — no impact, no damage — so the
                // shot simply leaves the list below.
                shot.pendingImpact = shot.position[1] < terrain.waterLevel()
                                       ? ImpactType::Underwater
                                       : ImpactType::Air;
                shot.impactTarget = {};
            }
        }
    };

    // Walk the segments: everything before a pending-impact index flies
    // against the pre-resolution world, then the impact resolves — exactly
    // the interleaving the serial loop produced.
    std::size_t segmentStart = 0;
    for (std::size_t i = 0; i < projectiles.size(); ++i) {
        if (projectiles[i].pendingImpact == ImpactType::Invalid) {
            continue;
        }
        runSegment(segmentStart, i);
        resolvePendingImpact(projectiles[i], projectiles, store, armies, catalog,
                             events, features);
        segmentStart = i + 1;
    }
    runSegment(segmentStart, projectiles.size());

    // A zero-lifetime shot with an impact still has one tick of work left. Everything else at
    // zero is spent, removed after the pass so the list is not resized while it is walked.
    std::erase_if(projectiles, [](const Projectile& shot) {
        return shot.ticksRemaining <= 0 && shot.pendingImpact == ImpactType::Invalid;
    });
}

const unitdef::Weapon* deathWeapon(const unitdef::UnitDef& def) noexcept {
    for (const unitdef::Weapon& weapon : def.weapons) {
        if (weapon.role == unitdef::WeaponRole::Death) {
            return &weapon;
        }
    }
    return nullptr;
}
// The `C-086` half of a death blast: retail's `DeathWeaponDamageThread`
// (`lua/sim/Unit.lua:2000-2003`) calls the engine `DamageArea`, whose `0xF00`
// query includes projectiles — so a death detonation chips hostile in-flight
// shots overlapping it, like an impact blast does. Same rules as the impact
// sweep: authored pools only, never the firing side's own shots, and a spent
// pool zeroes the shot for removal. Null list keeps the direct-call shape.
void chipOverheadShots(std::array<Fx, 3> at, Mag amount, Fx radiusElmos, int byArmy,
                        std::span<const Army> armies,
                        std::vector<Projectile>* projectiles) noexcept {
    if (projectiles == nullptr || amount <= Mag{} || radiusElmos <= Fx{}) {
        return;
    }
    for (Projectile& other : *projectiles) {
        if (other.ticksRemaining <= 0 || other.pendingImpact != ImpactType::Invalid
            || !projectileHostile(byArmy, other, armies)) {
            continue;
        }
        const Fx dx = other.position[0] - at[0];
        const Fx dy = other.position[1] - at[1];
        const Fx dz = other.position[2] - at[2];
        if (fxHypot(fxHypot(dx, dz), dy) > radiusElmos) {
            continue;
        }
        if (other.maxHealth > Mag{}) {
            other.health -= amount;
        }
        if (other.maxHealth <= Mag{} || other.health <= Mag{}) {
            other.pendingImpact = ImpactType::Invalid;
            other.impactTarget = {};
            other.ticksRemaining = 0;
        }
    }
}


Mag explodeOnDeath(const unitdef::UnitDef& def, std::array<Fx, 3> at, int byArmy,
                    UnitStore& store, std::span<const Army> armies, UnitId by,
                    EventQueue* events, const UnitCatalog* catalog, FeatureStore* features,
                    std::vector<Projectile>* projectiles) {
    const unitdef::Weapon* blast = deathWeapon(def);
    // `deathWeapon` returns the first `Death`-category blast, which covers the
    // retail `DeathWeapon` label and the air-crash `DeathImpact` label
    // (`Blueprint_Weapon.md:320`: "DeathWeapon, or DeathImpact for air units
    // crashing") — corpus air units (e.g. `DAA0206_unit.bp:318`) carry only
    // `DeathImpact`, and it must detonate where the unit died.
    if (blast == nullptr || !blast->harmful()) {
        return Mag{};
    }
    // `Air_Crash.md:14`: "crashing units pass through shields (changed in
    // FAF)" — a `DeathImpact` crash blast admits no bubble: hulls beneath
    // take it, the domes pay nothing. Threaded as the existing
    // `shieldPenetrating` refusal (C-397's path), not a new gate.
    const bool crashBlast = blast->label == "DeathImpact";

    // TWO RINGS when the weapon states them — the four commanders do — applied outer first
    // and inner second. The order matters: `damageArea` falls off to nothing at its rim, so
    // running the wide weak ring first and the narrow strong one after means anything close
    // takes both, which is what a nested blast should do. Reversed, the outer ring would be
    // finishing off things the inner one had already flattened.
    // The death weapon's own damage table, RESOLVED HERE rather than read from `weaponRates`.
    // A death blast happens a few times a match, so recomputing the transpose costs nothing and
    // saves threading a weapon index through the death report; firing is the hot path and reads
    // the profile computed once at load. `profileFor` falls back to a flat table when there is
    // no catalog, which is the pre-P10.1 behaviour.
    const auto profile = [&](Mag amount) {
        return catalog != nullptr ? catalog->profileFor(*blast, amount)
                                  : unitdef::flatDamage(amount);
    };

    if (blast->hasRings()) {
        Mag dealt{};
        dealt += damageTargets(at, blast->outerRingRadius, profile(blast->outerRingDamage), byArmy,
                               store, armies, catalog, by, events, blast->targetLayers,
                               blast->damageFriendly, std::nullopt, std::nullopt, features,
                               false, Fx{}, crashBlast);
        dealt += damageTargets(at, blast->innerRingRadius, profile(blast->innerRingDamage), byArmy,
                               store, armies, catalog, by, events, blast->targetLayers,
                               blast->damageFriendly, std::nullopt, std::nullopt, features,
                               false, Fx{}, crashBlast);
        chipOverheadShots(at, blast->outerRingDamage, blast->outerRingRadius, byArmy, armies,
                          projectiles);
        chipOverheadShots(at, blast->innerRingDamage, blast->innerRingRadius, byArmy, armies,
                          projectiles);
        return dealt;
    }

    Mag dealt = damageTargets(at, blast->damageRadius, profile(blast->damage), byArmy, store,
                              armies, catalog, by, events, blast->targetLayers,
                              blast->damageFriendly, std::nullopt, std::nullopt, features, false,
                              Fx{}, crashBlast);
    chipOverheadShots(at, blast->damage, blast->damageRadius, byArmy, armies, projectiles);
    return dealt;
}

std::vector<UnitId> deadUnits(const UnitStore& store) {
    const std::span<const Health> healths = store.health();
    std::vector<UnitId> dead;
    for (UnitIndex slot = 0; slot < healths.size(); ++slot) {
        if (healths[slot].maximum > Mag{} && !healths[slot].alive()) {
            dead.push_back(store.idAt(slot));
        }
    }
    return dead;
}

} // namespace rm::sim
