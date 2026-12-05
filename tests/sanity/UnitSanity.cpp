// The per-unit sanity contract, compiled once — every generated
// `tests/sanity/<ID>.cpp` instantiates `runUnit` for one shipped blueprint.
//
// The harness mirrors `tests/test_unit_behaviors.cpp` (the Battle fixture, the
// synthetic prey, the flat heightfield, the same three sim passes per tick),
// because the same fixed-point sim answers both. What differs is the SCOPE and
// the budgets: one unit per test case, tick budgets DERIVED from the weapon's
// own damage/rate/range numbers instead of one flat 400 for the whole corpus,
// and death — not merely damage — as the assertion.
#include "sanity/UnitSanity.hpp"

#include "core/map/HeightField.hpp"
#include "core/sim/Combat.hpp"
#include "core/unit/BuildTree.hpp"
#include "core/unit/UnitBlueprint.hpp"
#include "core/unit/UnitDef.hpp"

#include "support/FxMatchers.hpp"
#include "support/TestRoster.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <numbers>
#include <optional>
#include <string>
#include <vector>

namespace rm::sanity {
namespace {

using rm::sim::Army;
using rm::sim::Event;
using rm::sim::EventKind;
using rm::sim::Fx;
using rm::sim::Mag;
using rm::sim::Projectile;
using rm::sim::UnitId;
using rm::unitdef::UnitDef;
using rm::unitdef::Weapon;

[[nodiscard]] std::filesystem::path unitRoot() {
    if (const char* env = std::getenv("RM_UNIT_CORPUS")) {
        return std::filesystem::path{env};
    }
    if (const char* home = std::getenv("HOME")) {
        return std::filesystem::path{home} / "projects/llm/input/faf/units";
    }
    return {};
}

/// Big enough that a long-range weapon placed at its centre still sees a target
/// at mid-range. 384 squares at 8 elmos is 3072 elmos across.
[[nodiscard]] rm::HeightField flatField(float height = 0.0f, int squares = 384) {
    rm::HeightField field;
    field.squaresX = squares;
    field.squaresZ = squares;
    field.baseHeight = height;
    field.heightScale = 1.0f;
    field.raw.assign(field.sampleCount(), std::uint16_t{0});
    return field;
}

constexpr float kCentre = 1536.0f;
/// Where the sim parks its aircraft (Movement.hpp). An air target sits at the
/// same clearance so an anti-air weapon is tested at the altitude it was
/// authored for.
constexpr float kAirHeight = 80.0f;
/// A seabed for submerged targets: deep enough that a descending torpedo never
/// meets the ground on the way down.
constexpr float kSeabed = -60.0f;
constexpr float kSubDepth = -12.0f;

enum class TargetLayer { Surface, Air, Submerged };

constexpr std::array kLayers{TargetLayer::Surface, TargetLayer::Air,
                             TargetLayer::Submerged};

[[nodiscard]] bool layerNeedsDeepField(TargetLayer layer) {
    return layer == TargetLayer::Submerged;
}

/// Whether the weapon can be aimed — by automatic acquisition — at a target on
/// `layer`. An empty priority list acquires NOTHING (`C-156`), whatever its
/// reach.
[[nodiscard]] bool canEngage(const Weapon& weapon, TargetLayer layer) {
    if (!weapon.fires() || weapon.targetPriorities.empty()) {
        return false;
    }
    switch (layer) {
    case TargetLayer::Surface:
        return weapon.canTarget(false, false);
    case TargetLayer::Air:
        return weapon.canTarget(true, false);
    case TargetLayer::Submerged:
        return weapon.canTarget(false, true);
    }
    return false;
}

/// The Combat.cpp rule, restated at the test boundary: `OnlyAllow` must match,
/// `OnlyDisallow` must not. Each optional holds ONE category term (its strings
/// ANDed).
[[nodiscard]] bool passesRestrictions(const Weapon& weapon, const UnitDef& candidate) {
    if (weapon.targetRestrictOnlyAllow
        && !rm::unitdef::matchesExpression(
            rm::unitdef::CategoryExpression{*weapon.targetRestrictOnlyAllow}, candidate)) {
        return false;
    }
    return !weapon.targetRestrictOnlyDisallow
           || !rm::unitdef::matchesExpression(
               rm::unitdef::CategoryExpression{*weapon.targetRestrictOnlyDisallow},
               candidate);
}

/// A hostile the weapon will acquire: categories satisfying at least one
/// priority row plus every `OnlyAllow` tag, without tripping `OnlyDisallow`.
/// The union of all rows is tried first — it matches every row by construction
/// — then each row alone, for blueprints whose rows are individually
/// admissible but mutually disallowed.
[[nodiscard]] std::optional<UnitDef> targetDefFor(const Weapon& weapon) {
    std::vector<std::string> allow;
    if (weapon.targetRestrictOnlyAllow) {
        allow = *weapon.targetRestrictOnlyAllow;
    }
    const auto probe = [&](const std::vector<std::string>& tags)
        -> std::optional<UnitDef> {
        UnitDef def;
        def.name = "matrix_target";
        def.categories = tags;
        def.categories.insert(def.categories.end(), allow.begin(), allow.end());
        std::ranges::sort(def.categories);
        const auto last = std::ranges::unique(def.categories).begin();
        def.categories.erase(last, def.categories.end());
        return passesRestrictions(weapon, def) ? std::optional{def} : std::nullopt;
    };
    std::vector<std::string> all;
    for (const std::vector<std::string>& row : weapon.targetPriorities) {
        all.insert(all.end(), row.begin(), row.end());
    }
    if (auto def = probe(all)) {
        return def;
    }
    for (const std::vector<std::string>& row : weapon.targetPriorities) {
        if (auto def = probe(row)) {
            return def;
        }
    }
    return std::nullopt;
}

/// One engagement, owned end to end: a roster, two free-for-all armies, the
/// shots in flight, the firing events and the ground they fly over. Same
/// fixture shape as `test_unit_behaviors.cpp`'s Battle.
struct Battle {
    rm::test::Roster roster;
    std::vector<Army> armies = rm::sim::freeForAll(2);
    std::vector<Projectile> shots;
    rm::sim::EventQueue events;
    rm::HeightField field;
    rm::sim::Terrain terrain;

    explicit Battle(rm::HeightField ground) : field(std::move(ground)), terrain(field) {}

    UnitId add(const UnitDef& def, float x, float z, int army, float hp) {
        return roster.add(roster.addType(def), x, z, army, hp);
    }

    // Terrain samples `field` by reference, so this type is deliberately neither
    // moved nor copied.
    Battle(const Battle&) = delete;
    Battle& operator=(const Battle&) = delete;
    Battle(Battle&&) = delete;
    Battle& operator=(Battle&&) = delete;

    /// One tick of the combat passes: aim, fire, fly. `tickSkirmish` does NOT
    /// call `aimAtTargets` — an ordered unit aims through movement — so the
    /// harness invokes the sim's own idle-unit aim pass explicitly: a bare unit
    /// has no orders to bring its hull round, and without it an unturreted gun
    /// could never be tested.
    void tick(rm::TickIndex t) {
        rm::sim::aimAtTargets(roster.store, roster.catalog, armies, nullptr, &shots,
                              nullptr, t, roster.rate);
        rm::sim::fireWeapons(roster.store, roster.catalog, armies, shots, roster.rate,
                             &events, nullptr, nullptr, t);
        rm::sim::advanceProjectiles(shots, roster.store, armies, terrain, roster.rate,
                                    nullptr, &roster.catalog);
    }

    /// Whether ANY firing event was emitted — used for the silence half of the
    /// unreachable-layer contract.
    [[nodiscard]] bool anyFired() const {
        for (const Event& event : events.all()) {
            if (event.kind == EventKind::WeaponFired
                || event.kind == EventKind::BeamFired) {
                return true;
            }
        }
        return false;
    }

    /// Whether a firing event was emitted for the weapon whose blueprint
    /// `Label` is `label` — events carry `def->name + ":" + weapon.label`, so a
    /// suffix check names one weapon on a unit that may carry several.
    [[nodiscard]] bool firedFor(std::string_view label) const {
        const std::string suffix = ":" + std::string{label};
        for (const Event& event : events.all()) {
            if (event.kind != EventKind::WeaponFired
                && event.kind != EventKind::BeamFired) {
                continue;
            }
            if (label.empty() || event.visualId.ends_with(suffix)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool damaged(UnitId id) {
        const rm::sim::Health& health = roster.health(id);
        return health.current < health.maximum;
    }

    [[nodiscard]] bool dead(UnitId id) {
        return roster.health(id).current == Mag{};
    }
};

/// Spawn `prey` at `range` elmos due north of the shooter — bearing zero, the
/// direction a default hull already faces — on `layer`, with `hp` hit points.
[[nodiscard]] UnitId addPrey(Battle& battle, const UnitDef& prey, float range,
                             TargetLayer layer, float hp) {
    const UnitId id = battle.add(prey, kCentre, kCentre + range, 1, hp);
    if (layer == TargetLayer::Air) {
        battle.roster.motion(id).airborne = true;
        battle.roster.transform(id).y = rm::test::fx(kAirHeight);
    } else if (layer == TargetLayer::Submerged) {
        battle.roster.transform(id).y = rm::test::fx(kSubDepth);
        battle.roster.motion(id).submersible = true;
        battle.roster.motion(id).submerged = true;
    }
    battle.roster.reindex();
    return id;
}

/// The first weapon — highest damage first, so a slow gun does not set the
/// pace — able to acquire a synthetic target on `layer`, with the target it
/// would aim at.
struct Engager {
    std::size_t weapon;
    UnitDef target;
};
[[nodiscard]] std::optional<Engager> engagerFor(const UnitDef& def, TargetLayer layer) {
    std::optional<Engager> best;
    for (std::size_t w = 0; w < def.weapons.size(); ++w) {
        const Weapon& weapon = def.weapons[w];
        if (!canEngage(weapon, layer)) {
            continue;
        }
        auto target = targetDefFor(weapon);
        if (!target) {
            continue;
        }
        if (!best || weapon.damage > def.weapons[best->weapon].damage) {
            best = Engager{.weapon = w, .target = std::move(*target)};
        }
    }
    return best;
}

[[nodiscard]] float midRange(const Weapon& weapon) {
    return (rm::test::asFloat(weapon.minRange) + rm::test::asFloat(weapon.maxRange))
           * 0.5f;
}

/// The blast a point hit delivers at the impact point ON TOP of `damage`: the
/// prey stands exactly there, so the inner ring is the one that lands when it
/// exists, else the outer. Zero for the 222-of-494 weapons that state no radius
/// at all.
[[nodiscard]] float ringBonus(const Weapon& weapon) {
    if (rm::test::asFloat(weapon.innerRingRadius) > 0.0f) {
        return rm::test::asFloat(weapon.innerRingDamage);
    }
    if (rm::test::asFloat(weapon.outerRingRadius) > 0.0f) {
        return rm::test::asFloat(weapon.outerRingDamage);
    }
    return 0.0f;
}

/// SHOOT — the kill half. Every layer a gun reaches must KILL its synthetic
/// prey within a budget derived from that gun's own numbers; every layer no gun
/// reaches must stay silent and undamaged.
void contractShoot(const UnitDef& def) {
    for (const TargetLayer layer : kLayers) {
        const auto engage = engagerFor(def, layer);
        const bool anyLayerWeapon =
            std::ranges::any_of(def.weapons,
                                [&](const Weapon& w) { return canEngage(w, layer); });
        if (!engage && !anyLayerWeapon) {
            // No gun reaches this layer at all: the hostile stands untouched
            // and the unit stays silent.
            Battle battle(flatField(layerNeedsDeepField(layer) ? kSeabed : 0.0f));
            UnitDef prey;
            prey.name = "matrix_target";
            prey.categories = {"MOBILE", "ALLUNITS", "STRUCTURE"};
            const UnitId preyId = addPrey(battle, prey, 200.0f, layer, 100000.0f);
            for (rm::TickIndex t = 0; t < 200; ++t) {
                battle.tick(t);
            }
            INFO(def.name << " vs unreachable layer " << static_cast<int>(layer));
            CHECK_FALSE(battle.damaged(preyId));
            CHECK_FALSE(battle.anyFired());
            continue;
        }
        if (!engage) {
            // A weapon reaches this layer but no synthetic target satisfies its
            // acquisition contract — the layer is untestable here, skipped
            // rather than scored either way (same convention as the corpus
            // behaviours file).
            continue;
        }
        const Weapon& reach = def.weapons[engage->weapon];

        Battle battle(flatField(layerNeedsDeepField(layer) ? kSeabed : 0.0f));
        const UnitId shooter = battle.add(def, kCentre, kCentre, 0, 100000.0f);
        // Two reloads' worth of this weapon's own kill potential as the prey's
        // health: one successful trigger-pull must NOT be enough — the check is
        // that the gun keeps firing and reloading, not that it fires once.
        const float kill = rm::test::asFloat(reach.damage) + ringBonus(reach);
        const UnitId preyId =
            addPrey(battle, engage->target, midRange(reach), layer, 2.0f * kill);

        // Four reloads of headroom plus the shot's flight time plus a margin:
        // every term derived from the blueprint under test, no hand-maintained
        // table. `reloadTicks` already spans a whole burst — the salvo fires
        // inside one reload cycle — so the multiplier covers misses (arc edges,
        // lead) and reload quantisation, not the burst itself.
        const int reload = reach.reloadTicks(battle.roster.rate);
        float flight = 0.0f;
        if (reach.muzzleVelocityElmosPerSecond > 0.0f) {
            flight = midRange(reach) / reach.muzzleVelocityElmosPerSecond
                     * static_cast<float>(rm::sim::TickRate{}.ticksPerSecond());
        }
        const rm::TickIndex budget =
            static_cast<rm::TickIndex>(4.0f * static_cast<float>(reload) + flight)
            + 180;

        for (rm::TickIndex t = 0; t < budget; ++t) {
            if (reach.needToComputeBombDrop) {
                // A bomb only leaves inside `BombDropThreshold` of the release
                // point (`C-224`), and this harness has no orders to fly the
                // approach — so it puts the bomber where the run would: half
                // the threshold short of the led point, close enough to
                // release and far enough for the round to fly.
                const rm::TickCount lead = battle.roster.rate.ticks(
                    rm::sim::seconds(def.airPredictAheadForBombDropSec));
                const rm::sim::Transform& preyAt = battle.roster.transform(preyId);
                const rm::sim::MoveState& preyMotion = battle.roster.motion(preyId);
                rm::sim::Transform& at = battle.roster.transform(shooter);
                const Fx leadFx = Fx::fromInt(static_cast<std::int32_t>(lead));
                at.x = preyAt.x + preyMotion.stepX * leadFx
                       - reach.bombDropThreshold * Fx::fromRatio(1, 2);
                at.z = preyAt.z + preyMotion.stepZ * leadFx;
                battle.roster.reindex();
            }
            battle.tick(t);
            if (battle.dead(preyId)) {
                break;  // the contract is the kill; the rest of the budget is headroom
            }
        }
        INFO(def.name << " kills on layer " << static_cast<int>(layer) << " via "
                      << reach.label << " (budget " << budget << " ticks)");
        CHECK(battle.dead(preyId));
    }
}

/// A synthetic mount for the unit's first slewable turreted weapon: ring at the
/// hull origin, trunnion four ahead, muzzle four past it — the geometry is
/// arbitrary but consistent, because the checks are about the authored
/// traverse, not the mesh.
constexpr float kTurretRingHeight = 4.0f;
constexpr float kTurretArm = 4.0f;

/// TURRET — the slew half. The ring must genuinely travel before the shot may
/// leave (in-arc), and must park at its traverse stop, silent, at a bearing the
/// traverse cannot reach (out-of-arc). The hull is pinned via `moving` so the
/// ring's motion cannot be excused by the unit turning to face the target.
void contractTurret(const UnitDef& def) {
    std::optional<std::size_t> index;
    for (std::size_t w = 0; w < def.weapons.size(); ++w) {
        const Weapon& weapon = def.weapons[w];
        if (weapon.turreted && weapon.turretYawSpeedRadPerSecond > 0.0f
            && canEngage(weapon, TargetLayer::Surface) && targetDefFor(weapon)) {
            index = w;
            break;
        }
    }
    if (!index) {
        return;  // no slewable turret to move — a fixed gun or an unstated speed
    }
    const Weapon& weapon = def.weapons[*index];
    const UnitDef prey = *targetDefFor(weapon);

    const float deg = std::numbers::pi_v<float> / 180.0f;
    const float turretCentre = weapon.turretYawDegrees * deg;
    const float turretRange = weapon.turretYawRangeDegrees > 0.0f
                                ? weapon.turretYawRangeDegrees * deg
                                : std::numbers::pi_v<float>;
    const float weaponCentre = weapon.arcCentreDegrees * deg;
    const float weaponRange = weapon.arcRangeDegrees * deg;

    const auto mountFor = [&](Battle& battle, rm::UnitTypeIndex type) {
        rm::sim::UnitCatalog::TurretMountSpec spec;
        spec.weapon = *index;
        spec.muzzle = {0.0f, kTurretRingHeight, 2.0f * kTurretArm};
        spec.yawPivot = {0.0f, kTurretRingHeight, 0.0f};
        spec.pitchPivot = {0.0f, kTurretRingHeight, kTurretArm};
        spec.restDir = {0.0f, 0.0f, 1.0f};
        spec.yawMinRadians = turretCentre - turretRange;
        spec.yawMaxRadians = turretCentre + turretRange;
        spec.pitchMinRadians = -std::numbers::pi_v<float> / 2.0f;
        spec.pitchMaxRadians = std::numbers::pi_v<float> / 2.0f;
        battle.roster.catalog.setTurretMount(type, spec);
    };

    const float range = midRange(weapon);
    const float ticksPerSecond =
        static_cast<float>(rm::sim::TickRate{}.ticksPerSecond());
    const float slewTicksPerRadian = ticksPerSecond / weapon.turretYawSpeedRadPerSecond;

    // IN ARC: the sector both the hull arc and the ring arc admit. The aim
    // point is near the far edge of it, so the ring genuinely travels before
    // the shot may leave.
    const float inLo = std::max(weaponCentre - weaponRange, turretCentre - turretRange);
    const float inHi = std::min(weaponCentre + weaponRange, turretCentre + turretRange);
    const float farEdge = std::abs(inHi) >= std::abs(inLo) ? inHi : inLo;
    const float theta = farEdge - std::copysign((inHi - inLo) * 0.15f, farEdge);
    if (inHi - inLo > 0.05f && std::abs(theta) > 0.15f) {
        Battle battle(flatField());
        const auto type = battle.roster.addType(def);
        mountFor(battle, type);
        const UnitId shooter = battle.roster.add(type, kCentre, kCentre, 0, 100000.0f);
        battle.roster.motion(shooter).moving = true;
        (void)battle.add(prey, kCentre + range * std::sin(theta),
                         kCentre + range * std::cos(theta), 1, 100000.0f);
        const rm::TickIndex deadline = static_cast<rm::TickIndex>(
            std::abs(theta) * slewTicksPerRadian
            + static_cast<float>(weapon.reloadTicks()) + 60.0f);
        for (rm::TickIndex t = 0; t < deadline && !battle.firedFor(weapon.label); ++t) {
            battle.tick(t);
        }
        INFO(def.name << " turret in arc, theta " << theta);
        CHECK(battle.firedFor(weapon.label));
        const float yaw = rm::test::signedRadians(battle.roster.motion(shooter).turretYaw);
        // Wrap-aware: a target dead astern asks ±π of the ring, and -π and +π
        // are the same stop — comparing signs there would fail a correct slew.
        CHECK(std::abs(std::remainder(theta - yaw, 2.0f * std::numbers::pi_v<float>))
              < 0.35f);
        CHECK(std::abs(yaw) > 0.01f);
    }

    // OUT OF ARC: a bearing the hull arc admits but the ring's traverse does
    // not. The barrel slews to its stop and the weapon stays silent — the
    // firing gate, not the acquisition, is what is being proven here.
    const float step = 0.35f;
    float outTheta = 0.0f;
    if (turretCentre + turretRange + step < weaponCentre + weaponRange) {
        outTheta = turretCentre + turretRange + step;
    } else if (turretCentre - turretRange - step > weaponCentre - weaponRange) {
        outTheta = turretCentre - turretRange - step;
    }
    if (outTheta != 0.0f) {
        Battle battle(flatField());
        const auto type = battle.roster.addType(def);
        mountFor(battle, type);
        const UnitId shooter = battle.roster.add(type, kCentre, kCentre, 0, 100000.0f);
        battle.roster.motion(shooter).moving = true;
        (void)battle.add(prey, kCentre + range * std::sin(outTheta),
                         kCentre + range * std::cos(outTheta), 1, 100000.0f);
        const rm::TickIndex deadline = static_cast<rm::TickIndex>(
            std::abs(outTheta) * slewTicksPerRadian
            + static_cast<float>(weapon.reloadTicks()) + 60.0f);
        for (rm::TickIndex t = 0; t < deadline; ++t) {
            battle.tick(t);
        }
        INFO(def.name << " turret out of arc, theta " << outTheta);
        CHECK_FALSE(battle.firedFor(weapon.label));
        const float yaw = rm::test::signedRadians(battle.roster.motion(shooter).turretYaw);
        // The barrel parked at its traverse stop — the bearing it could reach,
        // not the one it wanted. A sign test alone would pass a turret that
        // never moved.
        const float stop = outTheta > 0.0f ? turretCentre + turretRange
                                           : turretCentre - turretRange;
        CHECK(std::abs(std::remainder(yaw - stop, 2.0f * std::numbers::pi_v<float>))
              < 0.1f);
    }
}

} // namespace

void runUnit(const char* unitId) {
    const std::string_view id{unitId};
    const auto root = unitRoot();
    if (!std::filesystem::is_directory(root)) {
        SKIP("no Supreme Commander unit blueprints at " + root.string());
    }
    // No blueprint states its own id (UnitBlueprint.hpp: the id IS the file
    // name), so the path is the only place it comes from.
    const auto path = root / std::string{id} / (std::string{id} + "_unit.bp");
    auto loaded = rm::unitbp::loadFile(path);
    if (!loaded) {
        // The generator picked this file out of the corpus itself; a parse
        // error here is a real failure, not a missing drive.
        FAIL("cannot parse " + path.string() + ": " + loaded.error().message);
    }
    const UnitDef& def = *loaded;
    contractShoot(def);
    contractTurret(def);
}

} // namespace rm::sanity