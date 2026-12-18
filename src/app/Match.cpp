#include "app/Match.hpp"
#include "app/AircraftEffects.hpp"
#include "core/scene/CombatEffects.hpp"
#include "core/scene/ProjectileFx.hpp"

#include "app/FafAi.hpp"
#include "app/FafOpponent.hpp"
#include "app/MotionTrace.hpp"
#include "app/Interface.hpp"  // shotClassOf — a WeaponFired's fallback-flash class

#include "core/sim/BuildOrder.hpp"
#include "core/sim/Assist.hpp"
#include "core/sim/Replay.hpp"
#include "core/sim/SlowUpdate.hpp"
#include "core/sim/StateHash.hpp"
#include "core/sim/Transport.hpp"
#include "core/unit/FaDuration.hpp"
#include "core/log/Log.hpp"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>

namespace rm::app {

// Defined here, declared `extern` in the header.
bool gPrintEvents = false;
bool gFafOpponents = false;
std::string gFafBaseTemplate = "NormalMain";
std::vector<std::string> gFafPersonalityNames;
std::vector<rm::vfs::ActiveMod> gActiveMods;
bool gFafLog = false;

/// Sends one unit to a world position, routed around whatever is in the way.
///
/// Falls back to nothing rather than to a straight line when no route exists:
/// walking into a cliff because the search failed is worse than standing still,
/// and standing still is at least legible as "it cannot get there".
/// Issues a move order AS A COMMAND, records it, and says whether it took.
///
/// THE ONE PATH (P2.5). Every order in this file — a player's right-click, a scripted
/// opponent's attack, a tank rolling off a factory floor — goes through `applyCommand`, so
/// there is no way for the human path and the script path to drift apart. The command is
/// recorded on the way through, which is what makes `scene.commands` the match.
///
/// `player` is who is issuing it, and it is checked rather than assumed: `applyCommand` refuses
/// an order from a player who does not command the unit's army.
/// `queued` is the shift key: the order goes behind whatever the unit is already doing rather
/// than replacing it (§7 P4.1). The scripted opponents never pass it — an opponent that queued
/// its orders would still be walking a route it decided on thirty seconds ago.
[[nodiscard]] bool issueMove(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                               rm::PlayerIndex player, rm::TickIndex tick, rm::sim::Fx toX,
                               rm::sim::Fx toZ, bool queued, rm::sim::CommandKind kind,
                               rm::sim::CommandPhase phase) {
    return submitCommand(scene, rm::sim::CommandIssue{
        .tick = tick,
        .phase = phase,
        .source = static_cast<rm::CommandSource>(player),
        .player = player,
        .kind = kind,
        .queued = queued,
        .units = {units.begin(), units.end()},
        .targetX = toX,
        .targetZ = toZ,
        .buildType = 0,
    }).has_value();
}

[[nodiscard]] bool issueMove(UnitScene& scene, rm::sim::UnitId unit, rm::PlayerIndex player,
                              rm::TickIndex tick, rm::sim::Fx toX, rm::sim::Fx toZ, bool queued,
                              rm::sim::CommandKind kind, rm::sim::CommandPhase phase) {
    return issueMove(scene, std::span<const rm::sim::UnitId>{&unit, 1}, player, tick, toX, toZ,
                     queued, kind, phase);
}

[[nodiscard]] bool issueSpreadMove(UnitScene& scene,
                                   std::span<const rm::sim::UnitId> units,
                                   rm::PlayerIndex player, rm::TickIndex tick,
                                   rm::sim::Fx toX, rm::sim::Fx toZ, bool queued) {
    // The click is the CENTROID'S destination, not everyone's: every member keeps its
    // bearing from the group's middle and lands the scaled distance out, so the order
    // loosens the formation around the click instead of collapsing it onto it.
    std::vector<rm::sim::UnitId> alive;
    alive.reserve(units.size());
    float centroidX = 0.0f, centroidZ = 0.0f;
    for (const rm::sim::UnitId id : units) {
        if (!scene.store.alive(id)) {
            continue;
        }
        const rm::sim::Transform& at = scene.store.transforms()[id.index];
        centroidX += rm::sim::fxToFloat(at.x);
        centroidZ += rm::sim::fxToFloat(at.z);
        alive.push_back(id);
    }
    if (alive.size() <= 1) {
        return issueMove(scene, alive, player, tick, toX, toZ, queued);
    }
    centroidX /= static_cast<float>(alive.size());
    centroidZ /= static_cast<float>(alive.size());
    const float clickX = rm::sim::fxToFloat(toX);
    const float clickZ = rm::sim::fxToFloat(toZ);
    bool submitted = false;
    for (const rm::sim::UnitId id : alive) {
        const rm::sim::Transform& at = scene.store.transforms()[id.index];
        const float offsetX = rm::sim::fxToFloat(at.x) - centroidX;
        const float offsetZ = rm::sim::fxToFloat(at.z) - centroidZ;
        submitted |= issueMove(scene, id, player, tick,
                               rm::sim::fxFromFloat(clickX + offsetX * kSpreadMoveFactor),
                               rm::sim::fxFromFloat(clickZ + offsetZ * kSpreadMoveFactor),
                               queued);
    }
    return submitted;
}

[[nodiscard]] bool issueAttack(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                rm::PlayerIndex player, rm::TickIndex tick,
                                rm::sim::UnitId target, rm::sim::Fx toX, rm::sim::Fx toZ,
                                bool queued) {
    // issueMove's sibling, and deliberately its shape: one command, one path through
    // applyCommand, recorded only when it took. The target handle is what turns the order
    // into a pursuit (`advanceOrders`' chase); toX/toZ are where the target IS right now,
    // which routes the first leg and seeds the chase's memory.
    return submitCommand(scene, rm::sim::CommandIssue{
        .tick = tick,
        .phase = rm::sim::CommandPhase::PreTick,
        .source = static_cast<rm::CommandSource>(player),
        .player = player,
        .kind = rm::sim::CommandKind::Attack,
        .queued = queued,
        .units = {units.begin(), units.end()},
        .targetX = toX,
        .targetZ = toZ,
        .target = target,
        .buildType = 0,
    }).has_value();
}

[[nodiscard]] bool issueOvercharge(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                    rm::PlayerIndex player, rm::TickIndex tick,
                                    rm::sim::UnitId target, rm::sim::Fx toX, rm::sim::Fx toZ,
                                    bool queued) {
    // issueAttack with a different kind: same pursuit, but the shot is the MANUAL
    // weapon's, gated on energy, and one per order (`fireOvercharge`).
    return submitCommand(scene, rm::sim::CommandIssue{
        .tick = tick,
        .phase = rm::sim::CommandPhase::PreTick,
        .source = static_cast<rm::CommandSource>(player),
        .player = player,
        .kind = rm::sim::CommandKind::Overcharge,
        .queued = queued,
        .units = {units.begin(), units.end()},
        .targetX = toX,
        .targetZ = toZ,
        .target = target,
        .buildType = 0,
    }).has_value();
}

[[nodiscard]] bool issueMissileLaunch(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                      rm::PlayerIndex player, rm::TickIndex tick,
                                      rm::sim::UnitId target, rm::sim::Fx toX, rm::sim::Fx toZ,
                                      bool queued) {
    // issueOvercharge's shape with the silo's kind: an invalid target handle reads as a
    // position launch — the ground zero rides in toX/toZ.
    return submitCommand(scene, rm::sim::CommandIssue{
        .tick = tick,
        .phase = rm::sim::CommandPhase::PreTick,
        .source = static_cast<rm::CommandSource>(player),
        .player = player,
        .kind = rm::sim::CommandKind::MissileLaunch,
        .queued = queued,
        .units = {units.begin(), units.end()},
        .targetX = toX,
        .targetZ = toZ,
        .target = target,
        .buildType = 0,
    }).has_value();
}

[[nodiscard]] bool issueAssist(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                rm::PlayerIndex player, rm::TickIndex tick,
                                rm::sim::UnitId target, bool queued) {
    // issueAttack's shape with the guard order's kind: the target's position seeds the route.
    // Field builders lend rate; immobile factories mirror compatible queued production.
    if (!scene.store.alive(target)) {
        return false;
    }
    const rm::sim::Transform& at = scene.store.transforms()[target.index];
    return submitCommand(scene, rm::sim::CommandIssue{
        .tick = tick,
        .phase = rm::sim::CommandPhase::PreTick,
        .source = static_cast<rm::CommandSource>(player),
        .player = player,
        .kind = rm::sim::CommandKind::Assist,
        .queued = queued,
        .units = {units.begin(), units.end()},
        .targetX = at.x,
        .targetZ = at.z,
        .target = target,
        .buildType = 0,
    }).has_value();
}

bool issueGuard(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                rm::PlayerIndex player, rm::TickIndex tick, rm::sim::UnitId target, bool queued) {
    if (!scene.store.alive(target)) return false;
    const auto& at = scene.store.transforms()[target.index];
    return submitCommand(scene, rm::sim::CommandIssue{
        .tick = tick, .phase = rm::sim::CommandPhase::PreTick,
        .source = static_cast<rm::CommandSource>(player), .player = player,
        .kind = rm::sim::CommandKind::Guard, .queued = queued,
        .units = {units.begin(), units.end()}, .targetX = at.x, .targetZ = at.z, .target = target,
    }).has_value();
}

bool issueLoadTransport(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                        rm::PlayerIndex player, rm::TickIndex tick, rm::sim::UnitId target,
                        bool queued) {
    if (!scene.store.alive(target)) return false;
    const auto& at = scene.store.transforms()[target.index];
    return submitCommand(scene, rm::sim::CommandIssue{
        .tick = tick, .phase = rm::sim::CommandPhase::PreTick,
        .source = static_cast<rm::CommandSource>(player), .player = player,
        .kind = rm::sim::CommandKind::LoadTransport, .queued = queued,
        .units = {units.begin(), units.end()}, .targetX = at.x, .targetZ = at.z, .target = target,
    }).has_value();
}

[[nodiscard]] bool cycleBuildPriority(UnitScene& scene,
                                      std::span<const rm::sim::UnitId> units,
                                      rm::PlayerIndex player, rm::TickIndex tick) {
    // The toggle's own shape: an immediate action on the producers in the selection,
    // no queue and no target — the command intake walks Normal → High → Low.
    return submitCommand(scene, rm::sim::CommandIssue{
        .tick = tick,
        .phase = rm::sim::CommandPhase::PreTick,
        .source = static_cast<rm::CommandSource>(player),
        .player = player,
        .kind = rm::sim::CommandKind::CycleBuildPriority,
        .units = {units.begin(), units.end()},
    }).has_value();
}

[[nodiscard]] bool cycleRetreatThreshold(UnitScene& scene,
                                         std::span<const rm::sim::UnitId> units,
                                         rm::PlayerIndex player, rm::TickIndex tick) {
    // Same immediate-action shape as the build-priority toggle — the intake walks
    // Off → Low → Medium → High, refusing anything that cannot walk home.
    return submitCommand(scene, rm::sim::CommandIssue{
        .tick = tick,
        .phase = rm::sim::CommandPhase::PreTick,
        .source = static_cast<rm::CommandSource>(player),
        .player = player,
        .kind = rm::sim::CommandKind::CycleRetreatThreshold,
        .units = {units.begin(), units.end()},
    }).has_value();
}

[[nodiscard]] bool cycleTargetFocus(UnitScene& scene,
                                    std::span<const rm::sim::UnitId> units,
                                    rm::PlayerIndex player, rm::TickIndex tick) {
    // Same immediate-action shape as the retreat toggle — the intake walks
    // Default → Snipe → AirOnly → EconomyOnly, refusing anything with no
    // acquiring weapon.
    return submitCommand(scene, rm::sim::CommandIssue{
        .tick = tick,
        .phase = rm::sim::CommandPhase::PreTick,
        .source = static_cast<rm::CommandSource>(player),
        .player = player,
        .kind = rm::sim::CommandKind::CycleTargetFocus,
        .units = {units.begin(), units.end()},
    }).has_value();
}

bool issueCancelFactoryBuild(UnitScene& scene, rm::sim::UnitId factory,
    rm::PlayerIndex player, rm::TickIndex tick, rm::CommandId commandId) {
    if (commandId == rm::kInvalidCommandId) return false;
    return submitCommand(scene, rm::sim::CommandIssue{
        .tick = tick, .phase = rm::sim::CommandPhase::PreTick,
        .source = static_cast<rm::CommandSource>(player), .player = player,
        .kind = rm::sim::CommandKind::CancelFactoryBuild, .units = {factory},
        .cancelCommandId = commandId,
    }).has_value();
}

[[nodiscard]] bool issueRepair(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                rm::PlayerIndex player, rm::TickIndex tick,
                                rm::sim::UnitId target, bool queued) {
    if (!scene.store.alive(target)) {
        return false;
    }
    const rm::sim::Transform& at = scene.store.transforms()[target.index];
    return submitCommand(scene, rm::sim::CommandIssue{
        .tick = tick,
        .phase = rm::sim::CommandPhase::PreTick,
        .source = static_cast<rm::CommandSource>(player),
        .player = player,
        .kind = rm::sim::CommandKind::Repair,
        .queued = queued,
        .units = {units.begin(), units.end()},
        .targetX = at.x,
        .targetZ = at.z,
        .target = target,
        .buildType = 0,
    }).has_value();
}

[[nodiscard]] bool issueReclaimUnit(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                     rm::PlayerIndex player, rm::TickIndex tick,
                                     rm::sim::UnitId target, bool queued) {
    if (!scene.store.alive(target)) {
        return false;
    }
    const rm::sim::Transform& at = scene.store.transforms()[target.index];
    return submitCommand(scene, rm::sim::CommandIssue{
        .tick = tick,
        .phase = rm::sim::CommandPhase::PreTick,
        .source = static_cast<rm::CommandSource>(player),
        .player = player,
        .kind = rm::sim::CommandKind::ReclaimUnit,
        .queued = queued,
        .units = {units.begin(), units.end()},
        .targetX = at.x,
        .targetZ = at.z,
        .target = target,
        .buildType = 0,
    }).has_value();
}

[[nodiscard]] bool issueReclaim(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                 rm::PlayerIndex player, rm::TickIndex tick,
                                 rm::sim::FeatureId wreck, bool queued) {
    // issueAttack's sibling for the ground's own treasure: the feature handle rides in
    // `target`, the wreck's position seeds the route, and the one path applies it.
    const rm::sim::Feature* found = scene.features.find(wreck);
    if (found == nullptr) {
        return false;  // clicked a wreck that was reclaimed this very tick
    }
    return submitCommand(scene, rm::sim::CommandIssue{
        .tick = tick,
        .phase = rm::sim::CommandPhase::PreTick,
        .source = static_cast<rm::CommandSource>(player),
        .player = player,
        .kind = rm::sim::CommandKind::Reclaim,
        .queued = queued,
        .units = {units.begin(), units.end()},
        .targetX = found->at[0],
        .targetZ = found->at[2],
        .target = wreck,
        .buildType = 0,
    }).has_value();
}

// One loose end survives the routing, deliberate and small: a blueprint registered by
// `resolveBuildable` and later built gets a SECOND type from `spawnUnit`, because that path
// creates a type and a batch together. Both are real type indices resolving through the catalog,
// so nothing is ambiguous — it costs one catalog entry per buildable blueprint. Collapsing them
// means teaching `spawnUnit` to add a batch to an existing type.

/// The definition a `Construction::blueprintIndex` names.
///
/// ONE INDEX SPACE (`#3090`). That field used to index a private `scene.buildable` list while
/// `sim::applyCommand` read `catalog.def()` — the same type name meaning two different numbers,
/// which is why builds could not go through the one order path. It is a real `UnitTypeIndex`
/// now, so this is a catalog lookup like every other.
///
/// A missing definition is not reachable through the build path — a construction only exists
/// because `resolveBuildable` registered its type — but the catalog returns a pointer, so the
/// empty definition is what a caller gets rather than a dereferenced null.
[[nodiscard]] const rm::unitdef::UnitDef& buildableDef(const UnitScene& scene,
                                                       std::size_t blueprintIndex) {
    static const rm::unitdef::UnitDef kNone{};
    const rm::unitdef::UnitDef* def =
        scene.catalog.def(static_cast<rm::UnitTypeIndex>(blueprintIndex));
    return def != nullptr ? *def : kNone;
}

/// "/units/XSL0402/XSL0402_unit.bp" from "xsl0402" — the id in the corpus's own
/// case. `UnitDef::deathSpawn` and `UnitDef::economyBuildUnit` carry blueprint
/// ids (C-265, C-261), not paths, so the one place the corpus's
/// `/units/<ID>/<ID>_unit.bp` layout is needed gets it spelled out here.
[[nodiscard]] std::string unitBlueprintPath(std::string id) {
    std::transform(id.begin(), id.end(), id.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return "/units/" + id + "/" + id + "_unit.bp";
}

/// The display personality of one seat: the raw `--ai-personalities` name, cycled like
/// `--factions`, or the shared template when only `--ai-personality` was given, or
/// "scripted" when no FAF opponent plays the seat at all.
[[nodiscard]] std::string matrixPersonalityFor(std::size_t army) {
    if (!gFafPersonalityNames.empty()) {
        return gFafPersonalityNames[army % gFafPersonalityNames.size()];
    }
    if (gFafOpponents) {
        return gFafBaseTemplate;
    }
    return "scripted";
}

/// Alive units of one army, counted from the store: the per-faction "alive" behind the
/// progress line and the final table. `liveCount` is match-wide, so per-army needs the
/// walk; progress prints every dozen wall seconds, so the scan costs nothing.
[[nodiscard]] std::size_t matrixAliveForArmy(const UnitScene& scene, int army) {
    std::size_t alive = 0;
    const std::span<const rm::sim::MoveState> motion = scene.store.motion();
    for (rm::UnitIndex slot = 0; slot < scene.store.slotCount(); ++slot) {
        if (scene.store.slotAlive(slot) && motion[slot].armyIndex == army) {
            ++alive;
        }
    }
    return alive;
}

/// A type as a reader recognises it: "T2 Point Defense", falling back to the blueprint
/// path when the content states no description, so a row is never nameless.
[[nodiscard]] std::string matrixTypeLabel(const MatrixTypeInfo& info) {
    const std::string& name = info.description.empty() ? info.blueprint : info.description;
    return info.tech > 0 ? "T" + std::to_string(info.tech) + " " + name : name;
}

/// What one army has STANDING, counted per type from the store — the roster table the
/// progress block and the final card show. `matrixAliveForArmy` is this same walk's
/// total; keeping the types is what lets a report say which units the count is made of.
/// Buildings are in it: a store slot is a store slot, and a power farm is most of what
/// an economy's mass is standing in.
[[nodiscard]] std::vector<MatrixTypeRow>
matrixStandingForArmy(const UnitScene& scene, int army, const MatrixTypeResolver& resolve) {
    std::vector<std::pair<rm::UnitTypeIndex, std::size_t>> counts;
    const std::span<const rm::sim::MoveState> motion = scene.store.motion();
    for (rm::UnitIndex slot = 0; slot < scene.store.slotCount(); ++slot) {
        if (!scene.store.slotAlive(slot) || motion[slot].armyIndex != army) {
            continue;
        }
        const rm::UnitTypeIndex type = scene.store.typeAt(slot);
        bool found = false;
        for (auto& [known, count] : counts) {
            if (known == type) {
                ++count;
                found = true;
                break;
            }
        }
        if (!found) {
            counts.emplace_back(type, 1);
        }
    }
    return summarizeMatrixTypes(counts, resolve);
}

/// Enemy kills credited to one army so far — the count behind the progress line, without
/// the worth tally the final report adds. Same enemy-only rule as `tallyMatrixKills`.
[[nodiscard]] std::size_t matrixKillsForArmy(const MatchRunner& runner, int army) {
    std::size_t kills = 0;
    for (const MatrixKill& kill : runner.matrixKills) {
        if (kill.killerArmy == army && kill.victimArmy != army) {
            ++kills;
        }
    }
    return kills;
}

/// Catalog to report facts, the single fixed-point-to-decimal crossing: costs and the
/// build-time work units as doubles, tech via `unitdef::techOf`, blueprint path for
/// the rows. A type the catalog has never seen resolves empty rather than throwing —
/// one bad index must not abort a run's whole report.
[[nodiscard]] MatrixTypeResolver matrixResolver(const UnitScene& scene) {
    return [&scene](rm::UnitTypeIndex type) {
        const rm::unitdef::UnitDef& def = buildableDef(scene, static_cast<std::size_t>(type));
        return MatrixTypeInfo{
            .blueprint = std::string{scene.pathOf(type)},
            .tech = rm::unitdef::techOf(def),
            .mass = static_cast<double>(rm::sim::magToFloat(def.buildCostMass)),
            .energy = static_cast<double>(rm::sim::magToFloat(def.buildCostEnergy)),
            .buildTime = static_cast<double>(rm::sim::magToFloat(def.buildTime)),
            .description = def.description,
            .mobile = def.isMobile(),
            .commander = rm::sim::isCommanderId(def.name),
        };
    };
}

/// One progress line per faction, on the caller's wall clock: sim tick, wall seconds,
/// alive count, income per second, kills so far. Returns the snapshot rows so the
/// matrix run can append them to the JSON without recomputing.
[[nodiscard]] std::vector<MatrixSnapshotArmy>
printMatrixProgress(const UnitScene& scene, const MatchRunner& runner,
                     unsigned long long tick, double wallSeconds) {
    std::vector<MatrixSnapshotArmy> rows;
    rows.reserve(scene.armies.size());
    const double ticksPerSecond = gAppTickRate.ticksPerSecond();
    const MatrixTypeResolver resolve = matrixResolver(scene);
    for (std::size_t army = 0; army < scene.armies.size(); ++army) {
        const rm::sim::Economy& economy = scene.economies[army];
        const std::size_t alive = matrixAliveForArmy(scene, static_cast<int>(army));
        // The roster the alive count is made of, one line per type. Machine-first field
        // order (the console reads these back) with the name last, since it is the only
        // field that can hold spaces — or be empty.
        for (const MatrixTypeRow& row : matrixStandingForArmy(scene, static_cast<int>(army),
                                                              resolve)) {
            std::printf("matrix: standing [tick %llu] army %zu tech %d count %zu mass %.0f"
                        " energy %.0f mobile %d commander %d bp %s name %s\n",
                        tick, army, row.info.tech, row.count, row.info.mass, row.info.energy,
                        row.info.mobile ? 1 : 0, row.info.commander ? 1 : 0,
                        row.info.blueprint.c_str(), row.info.description.c_str());
        }
        const std::size_t kills = matrixKillsForArmy(runner, static_cast<int>(army));
        const double incomeMass =
            static_cast<double>(rm::sim::magToFloat(economy.incomePerTick.mass)) * ticksPerSecond;
        const double incomeEnergy =
            static_cast<double>(rm::sim::magToFloat(economy.incomePerTick.energy)) * ticksPerSecond;
        std::printf("matrix: [tick %llu, %.0fs wall] army %zu (%s/%s): %zu alive,"
                    " +%.1f/+%.1f per s, %zu kills\n",
                    tick, wallSeconds, army,
                    std::string{rm::sim::factionName(scene.armies[army].faction)}.c_str(),
                    matrixPersonalityFor(army).c_str(), alive, incomeMass, incomeEnergy, kills);
        rows.push_back(MatrixSnapshotArmy{.alive = alive,
                                          .incomeMassPerSecond = incomeMass,
                                          .incomeEnergyPerSecond = incomeEnergy,
                                          .kills = kills});
    }
    return rows;
}

// `playerDriving` moved to `SceneBuild.cpp`, beside `issueBuild`, which needs it too.

// `orderRouted` used to live here, and every order in this file went through it.
//
// It is gone: `issueMove` above does the same job and records the order on the way through, so
// there is one path into the sim rather than two similar ones (P2.5). That is what makes
// "a human log and a script log replay through the same path" a structural fact rather than
// an aspiration — there is no other path to take.


/// Gathers what `army` has standing, by walking the store once.
///
/// A scan, still: `UnitCensus` (P1.3) answers this in O(1) and wiring it in is P3's, where
/// the roles it keys on stop being hardcoded blueprint ids. One pass a second over a few
/// hundred units is not what this costs.
[[nodiscard]] Standing standingFor(const UnitScene& scene, int army) {
    Standing standing;
    const std::span<const rm::sim::Transform> transforms = scene.store.transforms();
    const std::span<const rm::sim::MoveState> motion = scene.store.motion();
    const std::span<const rm::sim::Health> health = scene.store.health();

    for (rm::UnitIndex slot = 0; slot < scene.store.slotCount(); ++slot) {
        const rm::unitdef::UnitDef* def = scene.catalog.def(scene.store.typeAt(slot));
        if (def == nullptr) {
            continue;
        }
        if (motion[slot].armyIndex != army || !health[slot].alive()) {
            continue;
        }
        if (rm::sim::isCommanderId(def->name)) {
            standing.commanderAlive = true;
            standing.commanderPosition = rm::sim::positionOf(transforms[slot]);
            standing.commanderBuildRate = def->buildRate;
            standing.commander = scene.store.idAt(slot);
        } else {
            // BY ROLE, not by blueprint id (P3.3). These were four `def->name == "UEB1103"`
            // comparisons, which is why the census only recognised UEF structures: a Cybran
            // mass extractor is a mass extractor and was counted as nothing.
            switch (rm::unitdef::roleOf(*def)) {
            case rm::unitdef::Role::Extractor:
                ++standing.extractors;
                break;
            case rm::unitdef::Role::Energy:
                ++standing.powerGenerators;
                break;
            case rm::unitdef::Role::Factory:
                ++standing.factories;
                standing.factoryPosition = rm::sim::positionOf(transforms[slot]);
                standing.factoryBuildRate = def->buildRate;
                standing.factory = scene.store.idAt(slot);
                break;
            case rm::unitdef::Role::Raider:
            case rm::unitdef::Role::Assault:
                standing.tanks.push_back(scene.store.idAt(slot));
                break;
            default:
                break;
            }
        }
    }
    return standing;
}

/// The nearest living enemy commander to `from`, or nothing when the war is over.
/// Where the attack wave walks: kill it and its army is defeated, which is the
/// whole win condition.
[[nodiscard]] std::optional<std::array<rm::sim::Fx, 3>> nearestEnemyCommander(
    const UnitScene& scene, int army, const std::array<rm::sim::Fx, 3>& from) {
    if (army < 0 || static_cast<std::size_t>(army) >= scene.armies.size()) {
        return std::nullopt;
    }
    std::optional<std::array<rm::sim::Fx, 3>> best;
    rm::sim::Fx bestDistance{};
    const std::span<const rm::sim::Transform> transforms = scene.store.transforms();
    const std::span<const rm::sim::MoveState> motion = scene.store.motion();
    const std::span<const rm::sim::Health> health = scene.store.health();

    for (rm::UnitIndex slot = 0; slot < scene.store.slotCount(); ++slot) {
        const rm::unitdef::UnitDef* def = scene.catalog.def(scene.store.typeAt(slot));
        if (def == nullptr || !rm::sim::isCommanderId(def->name)) {
            continue;
        }
        const int theirs = motion[slot].armyIndex;
        if (theirs < 0 || static_cast<std::size_t>(theirs) >= scene.armies.size()
            || !health[slot].alive()
            || !rm::sim::hostile(scene.armies[static_cast<std::size_t>(army)],
                                 scene.armies[static_cast<std::size_t>(theirs)])) {
            continue;
        }
        const rm::sim::Fx distance =
            rm::sim::groundDistanceElmos(from, rm::sim::positionOf(transforms[slot]));
        if (!best || distance < bestDistance) {
            best = rm::sim::positionOf(transforms[slot]);
            bestDistance = distance;
        }
    }
    return best;
}

/// A deposit within this of a build site is the SAME deposit — half an extractor footprint.
/// The old comment said "generous against float drift"; there is no float drift here any more,
/// and the generosity is now purely about the deposit being a point and the extractor a
/// footprint. Shared by the scripted opponent's pick and auto-expand's, so the two cannot
/// disagree about what "taken" means.
constexpr rm::sim::Fx kDepositClaimRadius = rm::sim::Fx::fromInt(8);

/// The nearest Mass deposit to `from` that nothing has claimed — no construction
/// (finished ones stay in the list, so a standing extractor counts) within a
/// footprint of it.
[[nodiscard]] const rm::scenario::Marker* nearestFreeDeposit(
    const UnitScene& scene, std::span<const rm::scenario::Marker> markers,
    const std::array<rm::sim::Fx, 3>& from) {
    const rm::scenario::Marker* nearest = nullptr;
    rm::sim::Fx nearestDistance{};
    for (const rm::scenario::Marker& marker : markers) {
        if (!marker.isType("Mass")) {
            continue;
        }
        bool claimed = false;
        for (const rm::sim::Construction& work : scene.building) {
            // `work.position` is already fixed point (§7 P10.0); only the MARKER still
            // needs converting, because it comes out of a map file as floats.
            if (rm::sim::groundDistanceElmos(work.position, fxPoint(marker.position))
                < kDepositClaimRadius) {
                claimed = true;
                break;
            }
        }
        if (claimed) {
            continue;
        }
        const rm::sim::Fx distance =
            rm::sim::groundDistanceElmos(from, fxPoint(marker.position));
        if (nearest == nullptr || distance < nearestDistance) {
            nearest = &marker;
            nearestDistance = distance;
        }
    }
    return nearest;
}

rm::unitdef::BuildRestriction depositKind(const rm::scenario::Marker& marker) noexcept {
    if (marker.isType("Mass")) return rm::unitdef::BuildRestriction::MassDeposit;
    if (marker.isType("Hydrocarbon")) return rm::unitdef::BuildRestriction::HydrocarbonDeposit;
    return rm::unitdef::BuildRestriction::None;
}

namespace {

/// How long auto-expand leaves a refused site alone before offering it to the same engineer
/// again. Thirty seconds is a T1 engineer's walk across a base at ~1.8 elmos a tick: long
/// enough that whatever blocked the footprint has usually moved on, short enough that a site
/// wrongly written off (the player interrupted the walk) is not lost for the match.
constexpr float kRefusalGraceSeconds = 30.0f;

[[nodiscard]] bool within(const std::array<rm::sim::Fx, 3>& a, const std::array<rm::sim::Fx, 3>& b,
                          rm::sim::Fx radius) noexcept {
    return rm::sim::groundDistanceElmos(a, b) < radius;
}

/// Whether a command submitted and not yet dispatched names this unit: a player's click lands
/// in the intake first, and a pass at the head of the tick that read only the unit's queue
/// would take the engineer for idle and override the click a beat later.
[[nodiscard]] bool hasStagedOrder(const UnitScene& scene, rm::sim::UnitId unit) {
    return std::ranges::any_of(scene.commandInput.pending(), [&](const rm::sim::CommandIssue& issue) {
        return std::ranges::find(issue.units, unit) != issue.units.end();
    });
}

/// Whether anything already stands, grows or is ordered on a deposit.
[[nodiscard]] bool depositClaimed(const UnitScene& scene, int army,
                                  rm::unitdef::BuildRestriction kind,
                                  const std::array<rm::sim::Fx, 3>& site,
                                  std::span<const std::array<rm::sim::Fx, 3>> alsoClaimed) {
    for (const std::array<rm::sim::Fx, 3>& taken : alsoClaimed) {
        if (within(taken, site, kDepositClaimRadius)) return true;
    }
    // Ordered and not yet dispatched, by anyone: a player's own extractor click, still staged.
    for (const rm::sim::CommandIssue& issue : scene.commandInput.pending()) {
        if (issue.kind != rm::sim::CommandKind::Build) continue;
        const rm::unitdef::UnitDef* product = scene.catalog.def(issue.buildType);
        if (product != nullptr && product->buildRestriction == kind
            && within({issue.targetX, rm::sim::Fx{}, issue.targetZ}, site, kDepositClaimRadius)) {
            return true;
        }
    }
    // Growing: a construction still under way, anyone's. A FINISHED construction is not a
    // claim — its record stays in the list for the match's history, but the structure it made
    // may since have been destroyed, and a deposit whose extractor died is free again.
    for (const rm::sim::Construction& work : scene.building) {
        if (!work.finished() && within(work.position, site, kDepositClaimRadius)) return true;
    }
    const std::span<const rm::sim::Transform> transforms = scene.store.transforms();
    const std::span<const rm::sim::CommandQueue> orders = scene.store.orders();
    for (rm::UnitIndex slot = 0; slot < transforms.size(); ++slot) {
        if (!scene.store.slotAlive(slot)) continue;
        const rm::unitdef::UnitDef* def = scene.catalog.def(scene.store.typeAt(slot));
        // Standing: a living structure on the spot, anyone's — an extractor, or anything else
        // that would make the site unplaceable.
        if (def != nullptr && !def->isMobile()
            && within(rm::sim::positionOf(transforms[slot]), site, kDepositClaimRadius)) {
            return true;
        }
        // Ordered: a Build this army has already issued for the site, still on its way. Two
        // idle engineers must not race for one deposit.
        if (scene.armyOf(slot) != army) continue;
        for (const rm::sim::QueuedCommand& entry : orders[slot].entries()) {
            if (entry.kind() != rm::sim::CommandKind::Build) continue;
            const rm::unitdef::UnitDef* product = scene.catalog.def(entry.buildType());
            if (product != nullptr && product->buildRestriction == kind
                && within({entry.targetX(), rm::sim::Fx{}, entry.targetZ()}, site,
                          kDepositClaimRadius)) {
                return true;
            }
        }
    }
    return false;
}

/// The blueprint an army's builder puts on a deposit of `kind`: the cheapest of the faction's
/// extractors, or of its hydrocarbon plants (`ENERGYPRODUCTION` role with the `HYDROCARBON`
/// category), provided the builder's own build tree names it. Registered on first use.
[[nodiscard]] std::optional<rm::UnitTypeIndex> expansionBlueprint(
    UnitScene& scene, const rm::vfs::Vfs& content, const rm::sim::Army& army,
    const rm::unitdef::UnitDef& builder, rm::unitdef::BuildRestriction kind) {
    static const std::array<std::string, 1> kHydrocarbon{"HYDROCARBON"};
    const std::optional<rm::data::RosterEntry> entry =
        kind == rm::unitdef::BuildRestriction::MassDeposit
            ? scene.roster.pickCheapest(army.faction, rm::unitdef::Role::Extractor)
            : scene.roster.pickCheapest(army.faction, rm::unitdef::Role::Energy, kHydrocarbon);
    if (!entry || !entry->matches(builder.buildableCategory)) {
        return std::nullopt;
    }
    return resolveBuildable(scene, content, entry->path());
}

} // namespace

const rm::scenario::Marker* pickExpansionDeposit(
    const UnitScene& scene, std::span<const rm::scenario::Marker> markers,
    std::span<const rm::mapinfo::StartPosition> starts, int army,
    const std::array<rm::sim::Fx, 3>& from,
    std::span<const std::array<rm::sim::Fx, 3>> alsoClaimed) {
    if (army < 0 || static_cast<std::size_t>(army) >= scene.armies.size()) {
        return nullptr;
    }
    const rm::sim::Army& mine = scene.armies[static_cast<std::size_t>(army)];

    // The army's own start and every hostile army's, as far as the map states them. The AI
    // reads its start the same way (`world_->starts[army]`): starts are seated by army index.
    const auto startOf = [&](int index) -> std::optional<std::array<rm::sim::Fx, 3>> {
        if (index < 0 || static_cast<std::size_t>(index) >= starts.size()) return std::nullopt;
        const rm::mapinfo::StartPosition& start = starts[static_cast<std::size_t>(index)];
        return std::array<rm::sim::Fx, 3>{rm::sim::fxFromFloat(start.x), rm::sim::Fx{},
                                          rm::sim::fxFromFloat(start.z)};
    };
    const std::optional<std::array<rm::sim::Fx, 3>> home = startOf(army);
    std::vector<std::array<rm::sim::Fx, 3>> enemyStarts;
    for (const rm::sim::Army& other : scene.armies) {
        if (!rm::sim::hostile(mine, other)) continue;
        if (const auto start = startOf(other.index)) enemyStarts.push_back(*start);
    }
    // A deposit is on the enemy's side when some hostile start is nearer to it than our own.
    const auto enemySide = [&](const std::array<rm::sim::Fx, 3>& site) {
        if (!home) return false;
        const rm::sim::Fx ours = rm::sim::groundDistanceElmos(site, *home);
        return std::ranges::any_of(enemyStarts, [&](const std::array<rm::sim::Fx, 3>& theirs) {
            return rm::sim::groundDistanceElmos(site, theirs) < ours;
        });
    };

    const rm::scenario::Marker* ownSide = nullptr;
    const rm::scenario::Marker* anywhere = nullptr;
    rm::sim::Fx ownSideDistance{};
    rm::sim::Fx anywhereDistance{};
    for (const rm::scenario::Marker& marker : markers) {
        const rm::unitdef::BuildRestriction kind = depositKind(marker);
        if (kind == rm::unitdef::BuildRestriction::None) continue;
        const std::array<rm::sim::Fx, 3> site = fxPoint(marker.position);
        if (depositClaimed(scene, army, kind, site, alsoClaimed)) continue;
        const rm::sim::Fx distance = rm::sim::groundDistanceElmos(from, site);
        if (anywhere == nullptr || distance < anywhereDistance) {
            anywhere = &marker;
            anywhereDistance = distance;
        }
        if (!enemySide(site) && (ownSide == nullptr || distance < ownSideDistance)) {
            ownSide = &marker;
            ownSideDistance = distance;
        }
    }
    return ownSide != nullptr ? ownSide : anywhere;
}

bool toggleAutoExpand(MatchRunner& runner, std::span<const rm::sim::UnitId> builders) {
    const UnitScene& scene = runner.scene;
    std::vector<rm::sim::UnitId> eligible;
    for (const rm::sim::UnitId id : builders) {
        if (!scene.store.alive(id)) continue;
        const rm::unitdef::UnitDef* def = scene.catalog.def(scene.store.typeAt(id.index));
        if (def != nullptr && def->isBuilder() && def->isMobile()) eligible.push_back(id);
    }
    if (eligible.empty()) {
        return false;
    }
    const bool allOn = std::ranges::all_of(eligible, [&](rm::sim::UnitId id) {
        return autoExpanding(runner, id);
    });
    if (allOn) {
        std::erase_if(runner.autoExpanders, [&](const AutoExpander& e) {
            return std::ranges::find(eligible, e.unit) != eligible.end();
        });
        return false;
    }
    for (const rm::sim::UnitId id : eligible) {
        if (!autoExpanding(runner, id)) runner.autoExpanders.push_back(AutoExpander{.unit = id});
    }
    return true;
}

bool autoExpanding(const MatchRunner& runner, rm::sim::UnitId unit) noexcept {
    return std::ranges::any_of(runner.autoExpanders,
                               [&](const AutoExpander& e) { return e.unit == unit; });
}

rm::sim::SaveState::StandingOrders captureStandingOrders(const MatchRunner& runner) {
    rm::sim::SaveState::StandingOrders out;
    out.rally.reserve(runner.scene.rallyPoints.size());
    for (const auto& [slot, point] : runner.scene.rallyPoints) {
        out.rally.push_back({.slot = slot, .x = rm::sim::fxFromFloat(point[0]),
                             .z = rm::sim::fxFromFloat(point[1])});
    }
    std::ranges::sort(out.rally, {}, &rm::sim::SaveState::RallyPoint::slot);
    out.expand.reserve(runner.autoExpanders.size());
    for (const AutoExpander& expander : runner.autoExpanders) {
        rm::sim::SaveState::AutoExpandOrder order;
        order.unit = expander.unit;
        order.retryAt = expander.retryAt;
        order.refused.reserve(expander.refused.size());
        for (const RefusedSite& site : expander.refused) {
            order.refused.push_back(
                {.x = site.site[0], .y = site.site[1], .z = site.site[2], .until = site.until});
        }
        order.hasLastSite = expander.lastSite.has_value();
        if (expander.lastSite) {
            order.lastSite = *expander.lastSite;
        }
        out.expand.push_back(std::move(order));
    }
    return out;
}

void restoreStandingOrders(MatchRunner& runner,
                           const rm::sim::SaveState::StandingOrders& orders) {
    runner.scene.rallyPoints.clear();
    for (const rm::sim::SaveState::RallyPoint& point : orders.rally) {
        if (point.slot >= runner.scene.store.slotCount()) {
            continue;
        }
        const rm::sim::UnitId current = runner.scene.store.idAt(point.slot);
        if (!runner.scene.store.alive(current)) {
            continue;  // the factory is gone; drop its rally, don't resurrect it
        }
        runner.scene.rallyPoints.emplace(point.slot,
                                         std::array<float, 2>{rm::sim::fxToFloat(point.x),
                                                              rm::sim::fxToFloat(point.z)});
    }
    runner.autoExpanders.clear();
    for (const rm::sim::SaveState::AutoExpandOrder& saved : orders.expand) {
        if (saved.unit.index >= runner.scene.store.slotCount()
            || !runner.scene.store.alive(saved.unit)) {
            continue;  // the engineer died; drop the flag, don't resurrect it
        }
        AutoExpander expander{.unit = saved.unit, .retryAt = saved.retryAt};
        expander.refused.reserve(saved.refused.size());
        for (const rm::sim::SaveState::RefusedOrderSite& site : saved.refused) {
            expander.refused.push_back(
                {.site = {site.x, site.y, site.z}, .until = site.until});
        }
        if (saved.hasLastSite) {
            expander.lastSite = saved.lastSite;
        }
        runner.autoExpanders.push_back(std::move(expander));
    }
}

std::vector<std::uint8_t> captureOpponentWaves(const MatchRunner& runner) {
    std::vector<std::uint8_t> out;
    out.reserve(runner.scripts.size());
    for (const auto& script : runner.scripts) {
        out.push_back(script && script->attackLaunched() ? std::uint8_t{1} : std::uint8_t{0});
    }
    return out;
}

void restoreOpponentWaves(MatchRunner& runner, std::span<const std::uint8_t> waves) {
    for (std::size_t i = 0; i < runner.scripts.size() && i < waves.size(); ++i) {
        if (waves[i] == 0) {
            continue;
        }
        if (auto* scripted = dynamic_cast<rm::ai::ScriptedOpponent*>(runner.scripts[i].get())) {
            scripted->setAttackLaunched();
        }
    }
}
std::vector<rm::sim::CommandIssue> capturePendingInput(const MatchRunner& runner) {
    const std::span<const rm::sim::CommandIssue> pending = runner.scene.commandInput.pending();
    return {pending.begin(), pending.end()};
}

void restorePendingInput(MatchRunner& runner, std::vector<rm::sim::CommandIssue> pending) {
    runner.scene.commandInput.restorePending(std::move(pending));
}
int capturePlayerSeat(const MatchRunner& runner) {
    return runner.scene.playerArmy;
}

void restorePlayerSeat(MatchRunner& runner, int seat) {
    const int armies = static_cast<int>(runner.scene.armies.size());
    const int human = (seat >= 0 && seat < armies) ? seat : rm::sim::kNoArmy;
    runner.scene.playerArmy = human;
    runner.scene.players = rm::sim::onePlayerPerArmy(runner.scene.armies.size(), human);
}


std::size_t runAutoExpansion(MatchRunner& runner, rm::TickIndex tick) {
    UnitScene& scene = runner.scene;
    std::erase_if(runner.autoExpanders, [&](const AutoExpander& e) {
        return !scene.store.alive(e.unit);
    });
    if (runner.autoExpanders.empty()) {
        return 0;
    }
    const rm::TickIndex second = gAppTickRate.ticksPerSecond();
    std::size_t issued = 0;
    std::vector<std::array<rm::sim::Fx, 3>> takenThisPass;
    for (AutoExpander& expander : runner.autoExpanders) {
        if (tick < expander.retryAt || !scene.store.orders()[expander.unit.index].empty()
            || hasStagedOrder(scene, expander.unit)) {
            continue;  // busy with something, about to be, or told to wait
        }
        const int army = scene.armyOf(expander.unit.index);
        const rm::TickIndex grace = tick + static_cast<rm::TickIndex>(kRefusalGraceSeconds * static_cast<float>(second));
        const auto refuse = [&](const std::array<rm::sim::Fx, 3>& site) {
            expander.refused.push_back(RefusedSite{.site = site, .until = grace});
        };
        // Idle again. If the last site handed out never got a construction, the sim refused
        // the order after accepting it (an unplaceable footprint is found at dispatch) — or the
        // player pulled the engineer off it. Either way, not this site again for a while, or
        // the pass would spin on it every tick.
        if (expander.lastSite) {
            const bool built = std::ranges::any_of(scene.building, [&](const rm::sim::Construction& work) {
                return work.armyIndex == army && within(work.position, *expander.lastSite, kDepositClaimRadius);
            });
            if (!built) refuse(*expander.lastSite);
            expander.lastSite.reset();
        }
        std::erase_if(expander.refused, [tick](const RefusedSite& r) { return tick >= r.until; });
        const rm::unitdef::UnitDef* def = scene.catalog.def(scene.store.typeAt(expander.unit.index));
        if (army == rm::sim::kNoArmy || def == nullptr) {
            continue;
        }
        std::vector<std::array<rm::sim::Fx, 3>> claimed = takenThisPass;
        for (const RefusedSite& r : expander.refused) claimed.push_back(r.site);
        const std::array<rm::sim::Fx, 3> from =
            rm::sim::positionOf(scene.store.transforms()[expander.unit.index]);
        const rm::scenario::Marker* deposit =
            pickExpansionDeposit(scene, runner.markers, runner.starts, army, from, claimed);
        if (deposit == nullptr) {
            expander.retryAt = tick + second;  // the map is full: look again in a second
            continue;
        }
        const rm::unitdef::BuildRestriction kind = depositKind(*deposit);
        const std::optional<rm::UnitTypeIndex> type = expansionBlueprint(
            scene, runner.content, scene.armies[static_cast<std::size_t>(army)], *def, kind);
        const std::array<rm::sim::Fx, 3> site = fxPoint(deposit->position);
        if (!type) {
            // This builder's tree has nothing for that kind of deposit (a faction without a
            // hydrocarbon plant this engine can read): skip the site, keep the others.
            refuse(site);
            continue;
        }
        if (issueBuild(scene, expander.unit, playerDriving(scene, army), tick, *type, site[0],
                       site[2], /*queued=*/false)) {
            ++issued;
            takenThisPass.push_back(site);
            expander.lastSite = site;
            const rm::unitdef::UnitDef* product = scene.catalog.def(*type);
            std::printf("auto-expand: %s ordered at (%.0f, %.0f) for unit %u:%u\n",
                        product != nullptr ? product->name.c_str() : "structure",
                        static_cast<double>(rm::sim::fxToFloat(site[0])),
                        static_cast<double>(rm::sim::fxToFloat(site[2])),
                        expander.unit.index, expander.unit.generation);
            std::fflush(stdout);
        } else {
            refuse(site);  // the intake itself said no: not for this engineer, not for a while
        }
    }
    return issued;
}

} // namespace rm::app

namespace rm::ai {

void ScriptedOpponent::observe(const World& world, std::span<const rm::sim::Event> events) {
    // The events are ignored, and that is the script rather than the port: it decides from what
    // is STANDING, re-read every pass, so a structure that dies is simply rebuilt without anyone
    // having to notice it died. An adapter hosting a real AI is the consumer these exist for.
    (void)events;
    world_ = &world;
}

void ScriptedOpponent::advance(rm::TickIndex tick) {
    (void)tick;  // this script's cadence is the caller's; it has no clock of its own
    decisions_.clear();
    if (world_ == nullptr || army_ < 0) {
        return;
    }

    const rm::app::UnitScene& scene = world_->scene;
    const rm::sim::Army& army = scene.armies[static_cast<std::size_t>(army_)];
    const rm::app::Standing standing = rm::app::standingFor(scene, army_);

    // A structure can pay for its own upgrade while the commander builds
    // elsewhere. Only work on the selected builder occupies that builder.
    const auto busy = [&](rm::sim::UnitId builder) {
        return std::ranges::any_of(scene.building, [builder](const auto& work) {
            return work.builder == builder && !work.finished();
        });
    };
    const rm::sim::ArmyView view{
        .commanderAlive = standing.commanderAlive,
        .commanderBusy = busy(standing.commander),
        .factoryBusy = busy(standing.factory),
        .extractorsStanding = standing.extractors,
        .powerGeneratorsStanding = standing.powerGenerators,
        .factoriesStanding = standing.factories,
        .tanksAlive = standing.tanks.size(),
    };

    // The commander's next structure, placed around ITS OWN start position —
    // the base grows where the map put the army, not where the commander wandered.
    const rm::sim::StructureOrder structure = rm::sim::nextStructure(view);
    if (structure != rm::sim::StructureOrder::None) {
        std::string blueprint;
        std::optional<std::array<rm::sim::Fx, 3>> site;
        const std::size_t slot = standing.powerGenerators + standing.factories;
        const rm::mapinfo::StartPosition& start =
            world_->starts[static_cast<std::size_t>(army_)];
        const std::array<rm::sim::Fx, 3> home{rm::sim::fxFromFloat(start.x), rm::sim::Fx{},
                                              rm::sim::fxFromFloat(start.z)};
        switch (structure) {
        case rm::sim::StructureOrder::PowerGenerator:
            blueprint = rm::app::blueprintFor(scene, army, rm::app::energyStep(scene.opening));
            site = rm::sim::structureSite(home, world_->centreX, world_->centreZ,
                                          static_cast<int>(slot));
            break;
        case rm::sim::StructureOrder::Factory:
            blueprint = rm::app::blueprintFor(scene, army, rm::app::factoryStep(scene.opening));
            site = rm::sim::structureSite(home, world_->centreX, world_->centreZ,
                                          static_cast<int>(slot));
            break;
        case rm::sim::StructureOrder::Extractor: {
            blueprint =
                rm::app::blueprintFor(scene, army, rm::app::extractorStep(scene.opening));
            const rm::scenario::Marker* deposit =
                rm::app::nearestFreeDeposit(scene, world_->markers, standing.commanderPosition);
            if (deposit != nullptr) {
                site = rm::app::fxPoint(deposit->position);
            }
            break;
        }
        case rm::sim::StructureOrder::None:
            break;
        }
        if (site) {
            decisions_.push_back(Decision{
                .kind = Decision::Kind::StartConstruction,
                .blueprint = blueprint,
                .site = *site,
                .builder = standing.commander,
                .buildRate = standing.commanderBuildRate,
            });
        }
    }

    // The factory's next tank, built where the factory stands and rolled off it
    // once finished (the spawn handles the rolloff).
    if (rm::sim::wantsTank(view)) {
        decisions_.push_back(Decision{
            .kind = Decision::Kind::StartConstruction,
            .blueprint = rm::app::blueprintFor(scene, army, scene.opening.waveUnit),
            .site = standing.factoryPosition,
            .builder = standing.factory,
            .buildRate = standing.factoryBuildRate,
        });
    }

    // The one attack wave: at strength, every tank walks at the nearest enemy
    // commander. After this, reinforcements are sent as they roll off.
    //
    // The strength is the WAVE UNIT'S OWN (waveSizeFor): a 300 hp tank earns the plan's
    // twenty, a 29 hp bot earns its thirty-nine — one number per plan was the recorded
    // simplification, and the plan's figure now only covers the ticks before the first
    // wave unit has resolved a type (when no wave could launch anyway).
    std::size_t waveSize = scene.opening.waveSize;
    if (const auto waveType = scene.typeForBlueprint.find(
            rm::app::blueprintFor(scene, army, scene.opening.waveUnit));
        waveType != scene.typeForBlueprint.end()) {
        if (const rm::unitdef::UnitDef* waveDef = scene.catalog.def(waveType->second)) {
            waveSize = rm::unitdef::waveSizeFor(*waveDef);
        }
    }
    if (rm::sim::launchesAttack(script_, view, waveSize)) {
        const std::optional<std::array<rm::sim::Fx, 3>> target =
            rm::app::nearestEnemyCommander(scene, army_, standing.commanderPosition);
        if (target) {
            script_.attackLaunched = true;
            for (const rm::sim::UnitId tank : standing.tanks) {
                decisions_.push_back(Decision{
                    .kind = Decision::Kind::Move,
                    .unit = tank,
                    .toX = (*target)[0],
                    .toZ = (*target)[2],
                });
            }
        }
    }
}

} // namespace rm::ai

namespace rm::app {

/// One `ScriptedOpponent` per army, each told which army it plays.
///
/// A free function rather than a loop at the call site because the human player's slot is
/// filled too: `runOpponents` skips it by army index, and a hole in the vector would make
/// every later index arithmetic instead of a lookup.
std::vector<std::unique_ptr<rm::ai::Opponent>> makeScriptedOpponents(
    std::size_t armies) {
    std::vector<std::unique_ptr<rm::ai::Opponent>> scripts;
    scripts.reserve(armies);
    for (std::size_t army = 0; army < armies; ++army) {
        auto scripted = std::make_unique<rm::ai::ScriptedOpponent>();
        scripted->playFor(static_cast<int>(army));
        scripts.push_back(std::move(scripted));
    }
    return scripts;
}

/// Applies what one opponent decided, in the order it decided it.
///
/// THE OTHER HALF OF THE PORT. An opponent hands back data; everything that needs the VFS, the
/// buildable list or a passability grid happens here, which is what lets `Opponent` be an
/// interface a Lua adapter can implement without ever seeing a `UnitScene`.
///
/// Order is preserved exactly, and it has to be: a structure decided before a tank was pushed
/// before it, and the golden match is a per-tick hash of the result.
void applyDecisions(UnitScene& scene, const rm::vfs::Vfs& content, const rm::sim::Army& army,
                    std::span<const rm::ai::Decision> decisions, float elapsedSeconds,
                    rm::TickIndex tickIndex) {
    std::size_t ordered = 0;
    std::size_t marching = 0;

    for (const rm::ai::Decision& decision : decisions) {
        switch (decision.kind) {
        case rm::ai::Decision::Kind::StartConstruction: {
            const std::optional<std::size_t> blueprintIndex =
                resolveBuildable(scene, content, decision.blueprint);
            if (!blueprintIndex) {
                break;
            }
            const rm::unitdef::UnitDef& def = buildableDef(scene, *blueprintIndex);

            // THROUGH `applyCommand`, like every other order. The sim reads the cost, the build
            // time and the builder's own rate off the definitions, raises `ConstructionStarted`
            // itself, and refuses the order if the player does not command the builder's army.
            //
            if (!issueBuild(scene, decision.builder,
                            playerDriving(scene, army.index), tickIndex,
                            static_cast<rm::UnitTypeIndex>(*blueprintIndex), decision.site[0],
                            decision.site[2], decision.queued)) {
                // Refused deterministically — a dead builder, one this army lost, or a
                // factory still mid-product. Silent in the ordinary log; named under
                // --ai-log, because a refused train every pass looks like a decision made.
                if (gFafLog) {
                    std::printf("  [faf %d] refused %.*s for unit %u:%u\n", army.index,
                                static_cast<int>(decision.blueprint.size()),
                                decision.blueprint.data(), decision.builder.index,
                                decision.builder.generation);
                }
                break;
            }
            // Structures announce themselves and tanks do not, which is what the original
            // printed: the commander's build order is the story of the opening, while a
            // factory turning out its ninth tank is noise.
            if (!def.isMobile()) {
                std::printf("  [%6.1fs] army %d orders %.*s\n",
                            static_cast<double>(elapsedSeconds), army.index,
                            static_cast<int>(decision.blueprint.size()),
                            decision.blueprint.data());
            }
            break;
        }
        case rm::ai::Decision::Kind::Enhance: {
            (void)submitCommand(scene, rm::sim::CommandIssue{
                .tick=tickIndex, .source=static_cast<rm::CommandSource>(playerDriving(scene, army.index)),
                .player=playerDriving(scene, army.index), .kind=rm::sim::CommandKind::Script,
                .queued=decision.queued, .units={decision.unit}, .scriptTask="EnhanceTask",
                .scriptData={decision.enhancement.begin(),decision.enhancement.end()}});
            break;
        }
        case rm::ai::Decision::Kind::Move: {
            ++ordered;
            if (!scene.store.alive(decision.unit)) {
                break;  // died between the census and the order
            }
            // Platoon attack-move (`CPlatoon:AggressiveMoveToLocation`
            // `0x00736e20`): the same port Move issued as an AttackMove
            // command — walk-at-a-place with teeth, not a plain move.
            const rm::sim::CommandKind moveKind = decision.attackMove
                ? rm::sim::CommandKind::AttackMove : rm::sim::CommandKind::Move;
            if (issueMove(scene, decision.unit, playerDriving(scene, army.index),
                          tickIndex, decision.toX, decision.toZ, decision.queued,
                          moveKind)) {
                ++marching;
            }
            break;
        }
        case rm::ai::Decision::Kind::Stop: {
            (void)submitCommand(scene,rm::sim::CommandIssue{
                .tick=tickIndex,.source=static_cast<rm::CommandSource>(playerDriving(scene,army.index)),
                .player=playerDriving(scene,army.index),.kind=rm::sim::CommandKind::Stop,
                .units={decision.unit}});
            break;
        }
        case rm::ai::Decision::Kind::Guard: {
            (void)issueGuard(scene,std::span{&decision.unit,std::size_t{1}},
                playerDriving(scene,army.index),tickIndex,decision.target,decision.queued);
            break;
        }
        case rm::ai::Decision::Kind::Attack: {
            // `CPlatoon:AttackTarget` (`0x007365e0`): issueAttack's shape — one
            // command through applyCommand, recorded only when it took. The
            // target's current position seeds the pursuit's first leg.
            if (!scene.store.alive(decision.unit) || !scene.store.alive(decision.target)) {
                break;  // died between the census and the order
            }
            const auto& at = scene.store.transforms()[decision.target.index];
            (void)issueAttack(scene, std::span{&decision.unit, std::size_t{1}},
                playerDriving(scene, army.index), tickIndex, decision.target, at.x, at.z,
                false);
            break;
        }
        case rm::ai::Decision::Kind::Patrol: {
            // `CPlatoon:Patrol` (`0x00737d70`): issueMove's shape with the
            // patrol kind — always queued behind existing orders.
            if (!scene.store.alive(decision.unit)) {
                break;  // died between the census and the order
            }
            (void)issueMove(scene, decision.unit, playerDriving(scene, army.index),
                tickIndex, decision.toX, decision.toZ, true,
                rm::sim::CommandKind::Patrol);
            break;
        }
        case rm::ai::Decision::Kind::Reclaim: {
            if (!scene.store.alive(decision.unit)) {
                break;
            }
            // The most valuable wreck inside the named cell, by mass left. The AI reads the
            // cell totals from the same feature pool, so a cell it calls rich has one.
            std::optional<rm::sim::FeatureId> best;
            rm::sim::Mag bestMass{};
            const auto features = scene.features.all();
            for (rm::UnitIndex slot = 0; slot < features.size(); ++slot) {
                if (!scene.features.slotAlive(slot)) continue;
                const rm::sim::Feature& wreck = features[slot];
                if (wreck.massRemaining <= bestMass) continue;
                if (rm::sim::groundDistanceElmos(wreck.at, {decision.toX, rm::sim::Fx{}, decision.toZ})
                    > decision.radius) {
                    continue;
                }
                best = scene.features.idAt(slot);
                bestMass = wreck.massRemaining;
            }
            if (!best) {
                break;  // emptied since the snapshot
            }
            const std::array<rm::sim::UnitId, 1> reclaimer{decision.unit};
            if (issueReclaim(scene, reclaimer, playerDriving(scene, army.index), tickIndex, *best,
                             false)) {
                std::printf("  [%6.1fs] army %d RECLAIMS %.0f mass of wreckage\n",
                            static_cast<double>(elapsedSeconds), army.index,
                            static_cast<double>(rm::sim::magToFloat(bestMass)));
            }
            break;
        }
        case rm::ai::Decision::Kind::SetIntel: {
            // `C-283`: the FAF driver's `EnableUnitIntel`/`DisableUnitIntel`/
            // `EnableIntel`/`DisableIntel` unit methods land here — the port's
            // only write path, since `World` is a read view. Guarded to units
            // this army actually owns, the same ownership rule the other
            // decision kinds follow.
            if (!scene.store.alive(decision.unit)
                || decision.unit.index >= scene.store.slotCount()
                || scene.store.motion()[decision.unit.index].armyIndex != army.index) {
                break;
            }
            (void)scene.store.setIntelEnabled(decision.unit, decision.intelType,
                                              decision.intelEnabled);
            break;
        }
        }
    }

    // Moves only ever come from the one attack wave, so a batch of them IS the attack.
    if (ordered > 0) {
        std::printf("  [%6.1fs] army %d ATTACKS with %zu of %zu tanks\n",
                    static_cast<double>(elapsedSeconds), army.index, marching, ordered);
    }
}

/// One decision pass, for every army but the player's.
///
/// This is the port's driver (ADR-038) and it holds no opinion about what an opponent is: it
/// paces them, shows each one the world, and applies what comes back. The scripted opponent's
/// own logic lives in `rm::ai::ScriptedOpponent` above, and the pure decisions it is made of
/// stay in `core/sim/BuildOrder.hpp` where they are tested.
///
/// Run once a second rather than every tick, because nothing here changes faster than a build
/// finishes and the decisions read the whole scene.
void runOpponents(UnitScene& scene, const rm::vfs::Vfs& content, const rm::HeightField& field,
                    std::span<const rm::mapinfo::StartPosition> starts,
                    std::span<const rm::scenario::Marker> markers,
                    std::vector<std::unique_ptr<rm::ai::Opponent>>& scripts, float elapsedSeconds,
                    rm::TickIndex tickIndex,
                    const std::optional<rm::sim::PlayableRect>& playableRect) {
    // The middle of the map, in fixed point: `structureSite` and `rolloffPoint` place things
    // relative to it, and both are sim geometry now. Computed here rather than inside an
    // opponent, so no implementation of the port does map arithmetic of its own.
    const rm::sim::Fx centreX = rm::sim::Fx::fromInt(field.squaresX * rm::kSquareSize / 2);
    const rm::sim::Fx centreZ = rm::sim::Fx::fromInt(field.squaresZ * rm::kSquareSize / 2);

    // The cadence, and the STAGGER (PLAN2.md §6.7, §7 P3.6). Each opponent thinks once a
    // second, and they take their turns on different ticks of that second rather than all on
    // the same one. Each pass walks the whole scene, so eight armies used to mean eight scene
    // walks landing on one tick in ten and none on the other nine — a stutter, which is what
    // `--bench` is asked to show gone.
    //
    // This replaces `tickIndex % decisionTicks() == 0` at the call site: the same period, now
    // asked per army rather than for all of them at once.
    //
    // ONCE A SECOND, and authored in seconds: nothing an opponent reacts to changes faster
    // than a build finishes. The period kept here because it belongs to the work being paced.
    // It was `inline constexpr int kDecisionTicks = rm::sim::kTicksPerSecond` once, which is a
    // literal wearing a different hat — it names a RATE where a duration belongs, so at 20 Hz
    // the opponents thought twice a second. `check_no_tick_literals.sh` catches that shape now.
    //
    // Staggering does not create an ordering advantage, it spreads one that was already there:
    // the armies were served in array order within a single tick, so army 0 already moved
    // first. A tenth of a second between them changes when, not who.
    const rm::sim::SlowUpdate pacing{gAppTickRate, rm::sim::seconds(1.0f)};

    const rm::ai::World world{
        .scene = scene,
        .content = content,
        .field = field,
        .starts = starts,
        .markers = markers,
        .playableRect = playableRect,
        .centreX = centreX,
        .centreZ = centreZ,
    };

    for (const rm::sim::Army& army : scene.armies) {
        if (army.index == scene.playerArmy || army.defeated
            || static_cast<std::size_t>(army.index) >= scripts.size()) {
            continue;
        }
        if (!pacing.due(static_cast<std::size_t>(army.index), tickIndex)) {
            continue;
        }
        rm::ai::Opponent& opponent = *scripts[static_cast<std::size_t>(army.index)];
        opponent.observe(world, {}); // refresh the current world; events arrive before beginFrame
        opponent.advance(tickIndex);
        applyDecisions(scene, content, army, opponent.drain(),
                       elapsedSeconds, tickIndex);
    }
}

[[nodiscard]] MatchRunner makeMatchRunner(UnitScene& scene, const rm::HeightField& field,
                                           PassabilitySet& passability,
                                           const rm::vfs::Vfs& content,
                                           std::span<const rm::mapinfo::StartPosition> starts,
                                            std::span<const rm::scenario::Marker> markers,
                                            std::optional<rm::sim::PlayableRect> playableRect,
                                            const rm::scenario::ScenarioOptions& scenarioOptions) {
    if (!scene.enhancementTasks) {
        scene.enhancementTasks = std::make_unique<rm::sim::EnhancementTasks>(
            scene.store, scene.catalog, scene.enhancementWork, &scene.siloAmmo, &scene.siloQueue, &scene.events);
    }
    MatchRunner runner{
        .scene = scene,
        .field = field,
        .passability = passability,
        .content = content,
        .starts = starts,
        .markers = markers,
        .scripts = makeScriptedOpponents(scene.armies.size()),
        .match =
            rm::sim::Match{
                .armies = scene.armies,
                .economies = scene.economies,
                .projectiles = &scene.projectiles,
                .building = &scene.building,
                .captures = &scene.captures,
                .siloAmmo = &scene.siloAmmo,
                .siloQueue = &scene.siloQueue,
                .enhancements = &scene.enhancementWork,
                .redirects = &scene.redirects,
                .productionOverrides = &scene.productionOverrides,
                .features = &scene.features,
                .events = &scene.events,
                .scriptTasks = scene.enhancementTasks.get(),
                .commandersEver = scene.commandersEver,
                // The map's own victory selector, when it declares one. Retail
                // reads `ScenarioInfo.Options.Victory` in `victory.lua`'s chain:
                // 'demoralization'/'domination'/'eradication' name modes and
                // everything else — 'sandbox' included — never ends. Absent is
                // NOT that else: it is every stock skirmish map, where the lobby
                // would have written 'demoralization', so Assassination stays.
                .victoryMode = scenarioOptions.get("Victory").has_value()
                    ? rm::sim::victoryModeFromScenarioKey(
                          *scenarioOptions.get("Victory"))
                    : rm::sim::VictoryMode::Assassination,
                // No flat capacity floor: retail's ceiling is the sum of standing
                // units' `Economy.Storage*` (`CEconStorage::Apply`), so the ACU's
                // own 650/4000 is the whole of a fresh army's storage — and dies
                // with it.
                .baseStorage = {},
                .resourceFlows = &scene.resourceFlows,
                .assistLinks = &scene.assistLinks,
                .intel = &scene.intel,
                .playableRect = playableRect,
                // Seeded from the scene rather than defaulted to false, using the same
                // predicate the sim decides on (Skirmish.cpp): a match with one side left
                // is already over. Two cases need it, and both are announcements that
                // would otherwise be wrong:
                //
                //   `--play` pre-runs the match headless and THEN opens the window. A
                //   runner built fresh over those armies would re-detect the end on its
                //   first tick and announce a winner the pre-run already announced.
                //
                //   A `--units` crowd has no armies at all, so `survivorCount` is zero,
                //   which is also `<= 1` — without this the interactive window would
                //   declare a DRAW on tick one of every decorative scene.
                .over = scene.armies.empty()
                        || rm::sim::survivorCount(scene.armies) <= 1,
                .selfDestructs = &scene.selfDestructs,
                // The sim-owned emitter pool (`C-296`): the scene keeps the
                // storage, the effect beat authors the records.
                .effects = &scene.effects,
                /// The terrain-type grid's runtime writes (`C-289`): the scene
                .terrainTypes = &scene.terrainTypeGrid,
                // `aibrain.lua:786`'s `OnDefeat` flush (`SimPing.OnArmyDefeat`):
                // the sim tick erases the fallen army's markers through this
                // pointer, so it must be the scene's own marker store.
                .simCallbacks = &scene.simCallbacks,
            },
    };

    // `ScenarioInfo.Options.TeamLock == 'locked'` (`simInit.lua:162`): locked
    // teams refuse `BreakAlliance` and `RequestAlliedVictory` outright.
    scene.teamLock = scenarioOptions.is("TeamLock", "locked");

    // `ScenarioInfo.Options.UnitCap`, the lobby's per-army ceiling. Retail's
    // session-create writes 500 when the option is absent (`0x008e8035`), which
    // is `Army::unitCap`'s own default — so only a stated value is applied, and
    // a non-numeric one falls back to the same default rather than refusing.
    if (const std::optional<std::string_view> cap = scenarioOptions.get("UnitCap")) {
        const float stated = std::strtof(std::string{*cap}.c_str(), nullptr);
        const rm::sim::Fx ceiling =
            stated > 0.0f ? rm::sim::fxFromFloat(stated) : rm::sim::Fx::fromInt(500);
        for (rm::sim::Army& army : runner.match.armies) {
            army.unitCap = ceiling;
        }
    }

    scene.grewThisTick = false;

    // `--ai-faf`: FAF opponents for every army, sharing one sandbox the runner owns. The
    // entry points and data sweeps load HERE, once — the builder registries are what the
    // opponents' brains walk. Anything short of a working sandbox falls back to the scripted
    // opponents already seated above, saying why: a match that silently plays a different
    // AI than asked is worse than one that says it could not.
    if (gFafOpponents) {
        auto sandbox = std::make_unique<rm::ai::FafAi>(rm::ai::defaultCorpus());
        if (!gActiveMods.empty()) {
            sandbox->setActiveMods(gActiveMods);
        }
        if (sandbox->ready()) {
            sandbox->setLogPassthrough(gFafLog);
            // Driver BEFORE the corpus: the condition files capture engine functions out of
            // `moho.aibrain_methods` at import, so what sits there when they load is what
            // they call for the rest of the match.
            const bool driverUp = rm::ai::installFafDriver(*sandbox);
            rm::ai::importAiEntryPoints(*sandbox);
            if (driverUp) {
                for (std::size_t army = 0; army < scene.armies.size(); ++army) {
                    // Per-seat personalities cycle like `--factions`; without the flag every
                    // seat keeps the single `--ai-personality` template. Names were validated
                    // at startup, so the mapping cannot throw here.
                    const std::string_view personality =
                        gFafPersonalityNames.empty()
                            ? std::string_view{}
                            : std::string_view{gFafPersonalityNames[army
                                                                    % gFafPersonalityNames.size()]};
                    const std::string seated = personality.empty()
                        ? gFafBaseTemplate
                        : fafBaseTemplateFor(personality);
                    auto opponent = std::make_unique<rm::ai::FafOpponent>(
                        *sandbox, static_cast<int>(army), seated,
                        std::string{personality});
                    // C-360: `aibrain.lua:374`'s 'cheat' personality — the sim-side
                    // half of `SetupCheat` is this flag; the brain's own
                    // `CheatEnabled` is set in the Lua bootstrap from the same name.
                    if (opponent->cheats()) {
                        runner.match.armies[army].cheatEnabled = true;
                    }
                    runner.scripts[army] = std::move(opponent);
                }
                runner.fafSandbox = std::move(sandbox);
                std::printf("faf: %zu armies seated with FAF opponents (%s)\n",
                            scene.armies.size(),
                            gFafPersonalityNames.empty()
                                ? gFafBaseTemplate.c_str()
                                : "per-army personalities");
            } else {
                std::printf("faf: driver failed (%s) — scripted opponents play instead\n",
                            sandbox->lastError().c_str());
            }
        } else {
            std::printf("faf: sandbox failed (%s) — scripted opponents play instead\n",
                        sandbox->lastError().c_str());
        }
    }
    return runner;
}



void printEvents(const rm::sim::EventQueue& events, float now) {
    for (const rm::sim::Event& event : events.all()) {
        std::printf("  [%6.1fs] %-21s unit %u.%u by %u.%u army %d amount %.0f at %.0f,%.0f\n",
                    static_cast<double>(now),
                    std::string{rm::sim::eventKindName(event.kind)}.c_str(),
                    event.unit.index, event.unit.generation, event.instigator.index,
                    event.instigator.generation, event.army,
                    static_cast<double>(rm::sim::magToFloat(event.amount)),
                    static_cast<double>(rm::sim::fxToFloat(event.at[0])),
                    static_cast<double>(rm::sim::fxToFloat(event.at[2])));
    }
}

namespace {

void noteWeaponFired(UnitScene& scene, const sim::Event& event, TickIndex tick) {
    if (!scene.store.alive(event.unit)) return;
    const auto slot = event.unit.index;
    const auto type = scene.store.typeAt(slot);
    const auto* def = scene.catalog.def(type);
    if (!def) return;
    // Several racks can share one Lua effect label. Only use the label
    // to identify the rack for events that do not name a weapon index.
    auto index = static_cast<std::size_t>(event.visualWeaponIndex);
    if (event.visualWeaponIndex < 0) {
        const std::string_view key = event.visualId;
        if (!key.starts_with(def->name) || key.size() <= def->name.size()
            || key[def->name.size()] != ':') return;
        const auto label = key.substr(def->name.size() + 1);
        const auto found = std::ranges::find(def->weapons, label, &unitdef::Weapon::label);
        index = static_cast<std::size_t>(found - def->weapons.begin());
    }
    if (index >= def->weapons.size()) return;
    const auto gun = def->weapons.begin() + static_cast<std::ptrdiff_t>(index);
    const auto& health = scene.store.health()[slot];
    const int left = index < health.burstRemaining.size() ? health.burstRemaining[index] : 0;

    const auto batch = scene.batchOf(type);
    if (batch < scene.batches.size()) {
        const auto& rig = scene.batches[batch];
        const auto& turrets = rig.secondaryTurrets;
        if (index < turrets.recoil.size() && !turrets.recoil[index].empty()) {
            const auto& exits = turrets.recoil[index];
            auto& motion = scene.rackMotion[slot];
            if (motion.id != event.unit) motion = {.id = event.unit};
            std::size_t fired = event.visualMuzzleIndex;
            // A plain trigger pull carries ordinal zero each time. Cycle its
            // physical exits here; dual phases and burst ordinals come from sim.
            const auto& mount = scene.catalog.turretMount(type);
            if (exits.size() > 1 && !gun->rackFireTogether && gun->burstSize == 1
                && !(mount.present && mount.weapon == index && mount.dual)) {
                if (motion.lastExit.size() <= index) motion.lastExit.resize(index + 1, -1);
                auto& previous = motion.lastExit[index];
                if (!fired) fired = static_cast<std::size_t>(previous + 1) % exits.size();
                previous = static_cast<int>(fired);
            }
            for (std::size_t i = 0; i < exits.size(); ++i) {
                if (!turrets.firedExit(*gun, index, fired, i)) continue;
                const auto& exit = exits[i];
                motion.kick(exit.rack, exit.spec.rackDistanceElmos, exit.spec.rackReturnPerTick);
                motion.kick(exit.telescope, exit.spec.telescopeDistanceElmos,
                            exit.spec.telescopeReturnPerTick);
            }
        } else if (index == rig.turretWeapon && rig.recoilDistanceElmos != 0.0f) {
            auto& slide = scene.recoilShown[slot];
            slide.rack = 1.0f;
            if (rig.telescopeDistanceElmos != 0.0f) slide.telescope = 1.0f;
        }
        // The batch loads the first named clip. A different rack must not
        // restart it, nor may a gap between shots start the reload.
        if (left == 0 && rig.reloadAnimation && !gun->animationReload.empty()
            && std::none_of(def->weapons.begin(), gun, [](const auto& earlier) {
                   return !earlier.animationReload.empty();
               })) {
            const float seconds = gun->rackSalvoReload.value > 0.0f
                ? gun->rackSalvoReload.value : rig.reloadAnimation->duration;
            scene.rackReloads[slot] = {tick, seconds};
        }
    }

    if (scene.weaponVisuals.definitions.empty()) return;
    const bool muzzle = !scene.weaponVisuals.find(event.visualId + "#FxChargeMuzzleFlash").empty();
    const bool rack = !scene.weaponVisuals.find(event.visualId + "#FxChargeEffects").empty();
    if (!muzzle && !rack) return;
    const auto id = std::pair{slot, index};
    const auto prior = scene.pendingCharges.find(id);
    const bool tracked = prior != scene.pendingCharges.end() && prior->second.owner == event.unit;
    const bool first = !gun->bursts() || left == gun->burstSize - 1;
    const bool startRack = rack && first && !(tracked && prior->second.rackShown);
    const bool startMuzzle = muzzle && !(tracked && prior->second.muzzleShown);
    // Cold start, untimed effect, or a shot with no predictable lead-in.
    if (startRack || startMuzzle) {
        const auto shot = scene.combatVisualEvent(event);
        scene.combatEffectState.charges->push_back({
            event.unit, event.visualId,
            {sim::fxToFloat(shot.at2[0]), sim::fxToFloat(shot.at2[1]), sim::fxToFloat(shot.at2[2])},
            {sim::fxToFloat(event.visualDirection[0]), sim::fxToFloat(event.visualDirection[1]),
             sim::fxToFloat(event.visualDirection[2])},
            shot.visualMuzzleIndex, startMuzzle, startRack, static_cast<int>(index)});
    }

    const TickCount muzzleDelay = gun->muzzleChargeDelaySeconds > 0.0f
        ? gAppTickRate.ticks(unitdef::faWaitSeconds(sim::seconds(gun->muzzleChargeDelaySeconds))) : 0;
    const TickCount rackDelay = left == 0 ? gAppTickRate.ticks(gun->rackSalvoCharge) : 0;
    // Rack charge precedes the muzzle wait. A single authored wait can
    // drive either list, but the rack only charges once per salvo.
    const TickCount muzzleLead = muzzle ? (muzzleDelay ? muzzleDelay : rackDelay) : 0;
    const TickCount rackLead = rack && left == 0 ? rackDelay + muzzleDelay : 0;
    if ((muzzleLead || rackLead) && !gun->manualFire && scene.store.alive(event.instigator)) {
        scene.pendingCharges[id] = {event.unit, event.instigator, tick, muzzleLead, rackLead};
    } else if (prior != scene.pendingCharges.end()) {
        scene.pendingCharges.erase(prior);
    }
}

void advanceCharges(UnitScene& scene, TickIndex tick) {
    auto& charges = *scene.combatEffectState.charges;
    for (auto it = scene.pendingCharges.begin(); it != scene.pendingCharges.end();) {
        auto& pending = it->second;
        if (!scene.store.alive(pending.owner) || !scene.store.alive(pending.target)) {
            it = scene.pendingCharges.erase(it);
            continue;
        }
        const auto [slot, index] = it->first;
        ++it;
        if (pending.fired == tick) continue;
        const auto& health = scene.store.health()[slot];
        const int remaining = health.reloadRemaining[index];
        if (remaining <= 0) continue;
        const auto lead = static_cast<TickCount>(remaining);
        const bool muzzle = !pending.muzzleShown && lead <= pending.muzzleLead;
        const bool rack = !pending.rackShown && lead <= pending.rackLead;
        if (!muzzle && !rack) continue;

        const auto type = scene.store.typeAt(slot);
        const auto& def = *scene.catalog.def(type);
        const auto& gun = def.weapons[index];
        const auto& mount = scene.catalog.turretMount(type);
        const std::uint8_t barrel = mount.present && mount.weapon == index && mount.dual
            ? scene.store.motion()[slot].turretMuzzlePhase
            : gun.salvoExit(health.burstRemaining[index], 0);
        const auto key = def.name + ":" + gun.label;
        const auto& from = scene.store.transforms()[slot];
        const auto* order = scene.store.orders()[slot].active();
        const bool attack = order && order->kind() == sim::CommandKind::Attack;
        const auto target = attack ? order->target() : pending.target;
        if (!scene.store.alive(target)) continue;
        const auto to = sim::automaticTrackPosition(target, scene.store.motion()[slot].armyIndex,
            scene.store, scene.catalog, scene.armies, attack ? nullptr : &scene.intel, tick, gAppTickRate);
        const auto height = gun.muzzleHeight > sim::Fx{} ? gun.muzzleHeight : sim::kMuzzleHeight;
        const auto position = scene.weaponMuzzle(pending.owner, key, barrel, nullptr,
                                                 static_cast<int>(index)).value_or(
            std::array{sim::fxToFloat(from.x), sim::fxToFloat(from.y + height), sim::fxToFloat(from.z)});
        charges.push_back({pending.owner, key, position,
            {sim::fxToFloat(to[0] - from.x), sim::fxToFloat(to[1] - from.y),
             sim::fxToFloat(to[2] - from.z)}, barrel, muzzle, rack, static_cast<int>(index)});
        pending.muzzleShown |= muzzle;
        pending.rackShown |= rack;
    }
    std::erase_if(charges, [&scene](const CombatCharge& charge) {
        return !scene.alliedWithViewer(scene.store.motion()[charge.owner.index].armyIndex)
            && !scene.visibleToViewer(charge.owner);
    });
}

} // namespace

/// A corpse this wide going up is news whatever side it was on: experimentals
/// and their kin, not tanks. Smaller deaths alarm only their own alliance.
inline constexpr float kBigExplosionRadiusElmos = 6.0f;

rm::sim::TickReport advanceMatch(MatchRunner& runner, int tickIndex, float now) {
    UnitScene& scene = runner.scene;
    runner.tick = static_cast<rm::TickIndex>(tickIndex);
    // Deliver the previous tick's complete event stream before Lua tasks can transfer
    // a builder to another manager and before beginFrame clears the notifications.
    if (runner.replay == nullptr && !runner.scripts.empty()) {
        const rm::ai::World world{
            .scene=scene,.content=runner.content,.field=runner.field,.starts=runner.starts,
            .markers=runner.markers,.playableRect=runner.match.playableRect,
            .centreX=rm::sim::Fx::fromInt(runner.field.squaresX*rm::kSquareSize/2),
            .centreZ=rm::sim::Fx::fromInt(runner.field.squaresZ*rm::kSquareSize/2)};
        for (auto& opponent : runner.scripts) {
            if (opponent) opponent->observe(world,scene.events.all());
        }
    }
    const bool tracing = rm::log::enabled(rm::log::Level::Debug);
    std::map<std::pair<rm::UnitIndex, rm::Generation>, rm::sim::Fx> fundingBefore;
    if (tracing) {
        for (const auto& work : scene.building) {
            if (!work.finished() && scene.store.alive(work.builder)) {
                fundingBefore.emplace(std::pair{work.builder.index, work.builder.generation},
                    work.fundedLastTick);
            }
        }
    }

    // THE SANDBOX'S HEARTBEAT, when FAF opponents play: `pump` resumes due corpus threads
    // AND advances the clock GetGameTimeSeconds reads. It was pumped only by the sanity
    // harness, so a plain --ai-faf match ran with the AI's watch stopped at zero — and
    // every time-gated builder in the corpus (the mex upgrade's GameTime > 480 among them)
    // stayed off for the whole match. Here rather than in a run mode, because both the
    // headless pre-run and the windowed loop go through this tick.
    if (runner.fafSandbox != nullptr) {
        (void)runner.fafSandbox->pump(tickIndex);
    }

    // The player's standing orders, before anything else thinks: an idle auto-expand
    // engineer gets its next deposit as an ordinary logged Build (ADR-109). Not in replay —
    // every order it ever issued is already in the log being played back.
    if (runner.replay == nullptr) {
        (void)runAutoExpansion(runner, static_cast<rm::TickIndex>(tickIndex));
    }

    // THE TICK'S EVENTS START HERE, not inside `tickSkirmish`. The caller raises some of them
    // itself — the opponents' build orders below, and `UnitCreated` when a finished construction
    // becomes a unit — so the boundary has to be the caller's tick, which is this function.
    //
    // `beginFrame` rather than the `clear()` this used to be: the frame now carries the tick it
    // belongs to, and advancing it is idempotent, so a second caller beginning the frame it is
    // already in destroys nothing. See `Events.hpp` — that property exists because the opposite
    // once cost two event kinds that were emitted and never observable.
    scene.events.beginFrame(static_cast<rm::TickIndex>(tickIndex));

    // The routing table the sim uses to advance queued orders, refreshed for whatever types the
    // catalog now holds. `gridFor` is memoised on the LIMITS, so this is a map lookup per type
    // per tick and builds a grid only the first time a new pair of limits appears.
    runner.gridForType.clear();
    runner.gridForType.reserve(scene.catalog.size());
    runner.gridForTypeSubmerged.clear();
    runner.gridForTypeSubmerged.reserve(scene.catalog.size());
    for (std::size_t type = 0; type < scene.catalog.size(); ++type) {
        runner.gridForType.push_back(&runner.passability.gridFor(scene, type));
        // The second layer exists only for types that dive (C-205); for
        // everything else `gridForSubmerged` hands back the same grid and the
        // layer pick below never reaches it anyway.
        const bool dives = type < scene.moveDefForType.size()
                        && scene.moveDefForType[type].submerges;
        runner.gridForTypeSubmerged.push_back(
            dives ? &runner.passability.gridForSubmerged(scene, type) : nullptr);
    }
    runner.match.passability = runner.gridForType;
    runner.match.passabilitySubmerged = runner.gridForTypeSubmerged;

    // Replay submits the exact semantic phase the original run recorded. Setup commands are
    // regenerated before the runner exists, so a matching prefix is already applied and owns
    // the same IDs; all remaining records consume their explicit source-local IDs through the
    // same intake as live producers.
    const auto submitReplayPhase = [&](rm::sim::CommandPhase phase) {
        std::vector<std::vector<rm::sim::UnitId>> expected;
        if (runner.replay == nullptr) {
            return expected;
        }
        const rm::TickIndex tick = static_cast<rm::TickIndex>(tickIndex);
        const std::span<const rm::sim::CommandIssue> due = runner.replay->at(tick, phase);
        const std::span<const rm::sim::CommandIssue> already = scene.commands.at(tick, phase);
        std::size_t matched = 0;
        for (const rm::sim::CommandIssue& recorded : due) {
            if (matched < already.size() && recorded == already[matched]) {
                ++matched;
                continue;
            }
            rm::sim::CommandIssue issue = recorded;
            if (issue.kind == rm::sim::CommandKind::Build && runner.replayPaths != nullptr) {
                const auto offset = static_cast<std::size_t>(
                    &recorded - runner.replay->all().data());
                if (offset < runner.replayPaths->size()
                    && !(*runner.replayPaths)[offset].empty()) {
                    const std::optional<std::size_t> resolved = resolveBuildable(
                        scene, runner.content, (*runner.replayPaths)[offset]);
                    if (!resolved) {
                        throw std::runtime_error{"replay build blueprint is unavailable"};
                    }
                    issue.buildType = static_cast<rm::UnitTypeIndex>(*resolved);
                }
            }
            expected.push_back(recorded.units);
            if (!submitCommand(scene, std::move(issue))) {
                throw std::runtime_error{"replay command ID diverged from live allocation"};
            }
        }
        return expected;
    };

    const auto dispatchPhase = [&](rm::sim::CommandPhase phase,
                                   const std::vector<std::vector<rm::sim::UnitId>>& expected) {
        const std::vector<DispatchedCommand> dispatched = dispatchCommands(
            scene, runner.field, runner.passability, static_cast<rm::TickIndex>(tickIndex), phase,
            &runner.pathService, runner.match.scriptTasks);
        if (runner.replay != nullptr) {
            if (dispatched.size() != expected.size()) {
                throw std::runtime_error{"replay command batch size diverged"};
            }
            for (std::size_t i = 0; i < dispatched.size(); ++i) {
                if (dispatched[i].result.accepted != expected[i]) {
                    throw std::runtime_error{"replay command accepted set diverged at tick "
                                             + std::to_string(tickIndex)};
                }
            }
        }
    };

    const auto replayPre = submitReplayPhase(rm::sim::CommandPhase::PreTick);

    // Called EVERY tick now, and the pacing lives inside — `runOpponents` asks a
    // `sim::SlowUpdate` whether each army's turn is this tick (§7 P3.6). The modulo that used
    // to be on this line was the hand-rolled version of that mechanism, and it could only ever
    // ask the question for all armies at once.
    if (!scene.armies.empty() && !runner.matchOver && !scene.allUnitsShowcase) {
        runOpponents(scene, runner.content, runner.field, runner.starts, runner.markers,
                       runner.scripts, now,
                       static_cast<rm::TickIndex>(tickIndex), runner.match.playableRect);
    }

    // `C-319`/`C-344`: the UI→sim channel. `SimCallback`/`SessionSendChatMessage`
    // calls the FAF sandbox's Lua made during this pass queue on the VM's outbox;
    // they dispatch HERE — after `beginFrame`, so their events join this tick's
    // stream — through the same whitelist `SimCallbacks.lua` is in retail. An
    // unknown `Func` is refused like retail's `error('No callback named …')`.
    if (runner.fafSandbox != nullptr) {
        rm::sim::SimCallbackContext callbacks{
            .armies = scene.armies,
            .economies = scene.economies,
            .store = &scene.store,
            .catalog = &scene.catalog,
            .intel = &scene.intel,
            .siloAmmo = &scene.siloAmmo,
            .siloQueue = &scene.siloQueue,
            .enhancements = &scene.enhancementWork,
            .events = &scene.events,
            .state = scene.simCallbacks,
            .teamLock = scene.teamLock,
            .tick = static_cast<rm::TickIndex>(tickIndex),
            .rate = gAppTickRate};
        for (const rm::ai::FafAi::SimMessage& message :
             runner.fafSandbox->drainSimMessages()) {
            if (message.chat) {
                (void)rm::sim::sendChatMessage(callbacks, message.chatFrom,
                                               message.chatTo, message.args.text,
                                               message.tauntIndex, message.templated);
            } else {
                (void)rm::sim::doSimCallback(callbacks, message.name, message.args);
            }
        }
    }

    dispatchPhase(rm::sim::CommandPhase::PreTick, replayPre);
    // C-142: commands precede the script stage, which runs before motion.
    runner.unitScripts.advance(scene, runner.content, runner.tick);

    // MatchRunner owns this state, so every tick resumes the same per-army FIFO rather than
    // constructing a service whose admissions vanish at the end of the beat.
    runner.match.pathService = &runner.pathService;

    // ONE call, and the same one both callers make. What used to be here — the order of
    // movement, collision, aiming, firing, death, defeat and economy — is a fact about
    // core/sim/Skirmish.cpp rather than about whichever loop you are reading.
    const rm::sim::TickReport report =
        rm::sim::tickSkirmish(scene.store, scene.catalog, runner.match,
                                scene.terrain(runner.field), gAppTickRate,
                                static_cast<rm::TickIndex>(tickIndex));

    runner.shotsFired += report.shotsFired;
    scene.deathBlasts += report.deathBlasts;
    scene.deathBlastDamage += report.deathBlastDamage;
    if (report.matchEnded) {
        runner.matchOver = true;
    }

    // The scorch each death leaves, sized from what died: a commander marks more ground
    // than a tank. Permanent, because a wreck IS the record of what happened here and a
    // battlefield that tidied itself up would lose it.
    //
    // The caller's work rather than the sim's: a decal buffer is a thing the renderer
    // uploads, and the sim has no business owning one.
    // FROM THE EVENTS, not from the report (§7 P6.3). The tally and the wreck marks are the
    // app's reaction to a death, and reacting to `UnitDestroyed` rather than to
    // `TickReport::died` is what the event queue is for — the caller stops needing a
    // second, differently-shaped channel for the same fact. `report.died` is still what the
    // sim hands back for the callers that need a death's radius, and both agree by
    // construction: `retireDead` fills one from the other.
    // The run home FIRST, before this tick's events set new kicks: a slide kicked
    // this tick must survive to the frame, and decaying first is what guarantees
    // it — this ordering is retail's `WaitTicks(1)` in `PlayRackRecoilReturn`
    // (defaultweapons.lua:292), the one-tick hold at full travel. Fixed ticks,
    // so a headless capture sees the same slide every run.
    // Each channel decays at its own fraction of travel — the two retail
    // sliders share a SPEED, so the longer travel takes proportionally longer.
    // Entries that arrive at rest leave, rather than riding the map as zeroes.
    for (auto it = scene.rackMotion.begin(); it != scene.rackMotion.end();) {
        auto& motion = it->second;
        if (!scene.store.alive(motion.id)) {
            it = scene.rackMotion.erase(it);
            continue;
        }
        bool moving = false;
        for (auto& slide : motion.slides) {
            if (slide.travelMesh == 0) continue;
            slide.travelMesh = std::copysign(
                rm::stepRecoil(std::abs(slide.travelMesh), slide.returnMeshPerTick), slide.travelMesh);
            moving |= slide.travelMesh != 0;
        }
        if (!moving) motion.slides.clear();
        if (!moving && motion.lastExit.empty()) it = scene.rackMotion.erase(it);
        else ++it;
    }
    for (auto it = scene.recoilShown.begin(); it != scene.recoilShown.end();) {
        const rm::UnitTypeIndex type = scene.store.typeAt(it->first);
        const std::size_t batch = scene.batchOf(type);
        const bool have = batch != rm::app::UnitScene::kNoBatch
                          && batch < scene.batches.size();
        it->second.rack = rm::stepRecoil(
            it->second.rack, have ? scene.batches[batch].recoilReturnPerTick : 1.0f);
        it->second.telescope = rm::stepRecoil(
            it->second.telescope,
            have ? scene.batches[batch].telescopeReturnPerTick : 1.0f);
        if (!it->second.kicked()) {
            it = scene.recoilShown.erase(it);
        } else {
            ++it;
        }
    }
    auto& charges = scene.combatEffectState.charges;
    if (!charges) charges.emplace();
    charges->clear();
    for (const rm::sim::Event& event : scene.events.all()) {
        if (event.kind == sim::EventKind::WeaponFired || event.kind == sim::EventKind::BeamFired) {
            noteWeaponFired(scene, event, runner.tick);
        }
        if (event.kind == rm::sim::EventKind::UnitDestroyed) {
            ++runner.unitsDestroyed;
            // A recycled slot must not inherit its predecessor's deploy time or
            // rally point.
            scene.deployedTick.erase(event.unit.index);
            scene.rackReloads.erase(event.unit.index);
            scene.recoilShown.erase(event.unit.index);
            scene.rackMotion.erase(event.unit.index);
            scene.rallyPoints.erase(event.unit.index);
            // The victim's type is still in its slot: `types_` is written only at spawn
            // and a corpse's slot is recycled by a LATER spawn, all of which happen in
            // the finished-build loop below or on later ticks — never before this loop.
            const rm::UnitTypeIndex victimType = scene.store.typeAt(event.unit.index);
            // holds the killer: a recycled slot (generation mismatch) means the killer
            // is gone past identification, and the death stays a loss but nobody's kill.
            int killerArmy = -1;
            if (event.instigator.index < scene.store.slotCount()
                && scene.store.idAt(event.instigator.index).generation
                       == event.instigator.generation) {
                killerArmy = scene.store.motion()[event.instigator.index].armyIndex;
            }
            // The corpse's transform is still in its slot, for the same reason its type
            // is: nothing recycles a slot before the finished-build loop below.
            const rm::sim::Transform& fell = scene.store.transforms()[event.unit.index];
            runner.matrixKills.push_back(MatrixKill{
                .victimType = victimType,
                .victimArmy = event.army,
                .killerArmy = killerArmy,
                .tick = static_cast<unsigned long long>(tickIndex),
                .x = static_cast<double>(rm::sim::fxToFloat(fell.x)),
                .z = static_cast<double>(rm::sim::fxToFloat(fell.z))});
            // Alarms for the player: own-alliance deaths, and anything big going
            // up regardless of side.
            const int viewer = scene.viewingAlliance();
            const int victimAlliance = event.army >= 0
                    && static_cast<std::size_t>(event.army) < scene.armies.size()
                ? scene.armies[static_cast<std::size_t>(event.army)].alliance
                : UnitScene::kNoAlliance;
            // From the DEFINITION, not the corpse's slot: retireDead zeroes the
            // motion radius on retirement ("stops shoving the living"), so by
            // the time events are read every corpse measures zero.
            const rm::unitdef::UnitDef& victimDef =
                buildableDef(scene, static_cast<std::size_t>(victimType));
            const float corpseRadius = victimDef.collisionRadiusElmos;
            // A commander's death blast scorches its own crater (C-484): retail's
            // death weapons detonate through scripted controllers
            // (`UEFNukeEffectController01_script.lua:50-52` at 50 elmos,
            // `SCUDeath01_script.lua` crater pair at 20) that lay their own
            // crater decals beside the blast. The victim's type names the
            // controller, so the drain tags the death-site mark from its
            // `DeathWeapon` projectile id — the same tag table the impact
            // drain reads, with the same sim-thread firing gate the damage
            // uses (`DeathWeapon` + `FireOnDeath` + harmful, no dummy). Gated
            // on the C-292 water plane; hash-neutral, presentation only.
            {
                const rm::unitdef::Weapon* deathBlast = nullptr;
                for (const rm::unitdef::Weapon& weapon : victimDef.weapons) {
                    if (weapon.role == rm::unitdef::WeaponRole::Death
                        && weapon.label == "DeathWeapon" && !weapon.dummyWeapon
                        && weapon.fireOnDeath && weapon.harmful()) {
                        deathBlast = &weapon;
                        break;
                    }
                }
                if (deathBlast != nullptr) {
                    const float waterLevelElmos = rm::sim::fxToFloat(
                        scene.terrain(runner.field).waterLevel());
                    const float deathYElmos = rm::sim::fxToFloat(event.at[1]);
                    if (!(waterLevelElmos > 0.0f
                          && deathYElmos <= waterLevelElmos)) {
                        noteImpactMark(
                            scene, rm::sim::fxToFloat(event.at[0]),
                            rm::sim::fxToFloat(event.at[2]), 0.0f,
                            static_cast<TickIndex>(tickIndex),
                            scriptTagForProjectile(deathBlast->projectileId));
                    }
                }
            }
            UnitScene::AlertKind kind = UnitScene::AlertKind::UnderAttack;
            bool alarm = false;
            if (viewer != UnitScene::kNoAlliance && victimAlliance == viewer) {
                kind = UnitScene::AlertKind::UnderAttack;
                alarm = true;
            } else if (corpseRadius > kBigExplosionRadiusElmos) {
                kind = UnitScene::AlertKind::BigExplosion;
                alarm = true;
            }
            if (alarm) {
                if (scene.alerts.size() >= UnitScene::kMaxAlerts) {
                    scene.alerts.erase(scene.alerts.begin());
                }
                scene.alerts.push_back(UnitScene::Alert{
                    .tick = static_cast<TickIndex>(tickIndex),
                    .x = rm::sim::fxToFloat(fell.x),
                    .z = rm::sim::fxToFloat(fell.z),
                    .kind = kind,
                    .viewer = viewer,
                });
            }
        } else if (event.kind == rm::sim::EventKind::ProjectileImpact
                   && (event.impactType == rm::sim::ImpactType::Terrain
                       || event.impactType == rm::sim::ImpactType::Prop
                       || (event.impactType == rm::sim::ImpactType::Unit
                           && scriptTagMarksHull(
                               scriptTagForProjectile(event.visualId))))) {
            // Non-lethal ground hits scorch too: a battle that only marks its kills
            // forgets most of what happened there. Water and shields leave no mark.
            // Sized from the shot's blast radius (`defaultexplosions.lua` C-290):
            // the event carries the base damage profile's blast, zero when the
            // shot is a direct hit with no area damage. A hull-struck ground
            // unit still lays the per-weapon `OnImpact` decal beneath it
            // (C-484): sonance/suthanus lay their crater pair, napalm its
            // scorch, frag its scorch — all gated wider than Terrain/Prop in
            // the corpus scripts.
            noteImpactMark(scene, rm::sim::fxToFloat(event.at[0]),
                           rm::sim::fxToFloat(event.at[2]),
                           rm::sim::fxToFloat(event.blastRadiusElmos),
                           static_cast<rm::TickIndex>(tickIndex),
                           scriptTagForProjectile(event.visualId));
        } else if (event.kind == rm::sim::EventKind::BeamFired
                   && !scene.store.alive(event.instigator)) {
            // A beam's scorch: hitscan, no projectile, so no `ProjectileImpact`
            // — the strike point rides `BeamFired.at` (C-290 `ScorchThread`
            // half). Retail forks the thread on `impactType == 'Terrain'`
            // (`defaultcollisionbeams.lua`): a strike that landed on a hull is
            // a unit impact, not terrain, so it scorches nothing. The event
            // names the struck unit as instigator (`Combat.cpp`), so a live
            // instigator means a hull strike. Here the water gate decides, from
            // the sim terrain the tick ran on. Blast-less: beams carry no
            // damage radius on the event, so the mark rides the base splat path.
            const rm::sim::Terrain terrain = scene.terrain(runner.field);
            (void)noteBeamScorch(scene, event,
                                 rm::sim::fxToFloat(event.at[1]),
                                 rm::sim::fxToFloat(terrain.waterLevel()),
                                 static_cast<rm::TickIndex>(tickIndex));
        }
    }

    // `C-265`'s death-spawn, retail's `XSL0401_Script.lua:124-135`: the
    // Ythotha's `DeathThread` `CreateUnitHPR`s an XSL0402 Othuy at its own
    // position under the same army. From `report.died` rather than the events:
    // the corpse's slot still holds its type and transform (the tombstone
    // rule), and `Death::at` carries the position the spawn needs. The spawn is
    // the caller's work for the same reason a finished construction's is — it
    // needs a model out of the VFS. `UnitCreated` fires inside `spawnUnit`;
    // `UnitFinished` does not, because `CreateUnitHPR` is a spawn, not a build.
    for (const rm::sim::Death& death : report.died) {
        const rm::unitdef::UnitDef& victim =
            buildableDef(scene, static_cast<std::size_t>(
                                    scene.store.typeAt(death.ref.index)));
        if (victim.deathSpawn.empty()
            || death.ref.index >= scene.store.motion().size()) {
            continue;
        }
        const int owner = scene.store.motion()[death.ref.index].armyIndex;
        if (owner < 0 || static_cast<std::size_t>(owner) >= scene.armies.size()) {
            continue;
        }
        (void)spawnUnit(scene, runner.content, runner.field,
                        unitBlueprintPath(victim.deathSpawn),
                        {rm::sim::fxToFloat(death.at[0]), rm::sim::fxToFloat(death.at[1]),
                         rm::sim::fxToFloat(death.at[2])},
                        scene.armies[static_cast<std::size_t>(owner)],
                        scene.store.transforms()[death.ref.index].heading);
    }
    refreshWreckDecals(scene, runner.field, static_cast<rm::TickIndex>(tickIndex));
    // What finished this tick BECOMES A UNIT: an extractor that is done stands on its
    // deposit, a factory stands by the base, and a tank rolls off the factory floor.
    //
    // The caller's work, and it has to be: a finished construction turns into a model out
    // of the VFS, which is the one thing the sim cannot do for itself.
    for (const rm::sim::Construction& work : report.finished) {
        const auto army = static_cast<std::size_t>(work.armyIndex);
        if (army >= scene.armies.size()) {
            continue;
        }
        ++runner.completedBuilds;
        // AN UPGRADE REPLACES: the old unit leaves before the new one stands, and it
        // leaves without a wreck — a factory becoming its T2 self did not die. Straight
        // through the store: no death report means no debris and no defeat accounting,
        // both of which are for units the war removed.
        std::vector<rm::sim::QueuedCommand> pending;
        bool repeatProduction = false;
        if (work.isUpgrade() && scene.store.alive(work.upgradeOf)) {
            const auto& entries = scene.store.orders()[work.upgradeOf.index].entries();
            pending.assign(entries.begin(), entries.end()); // Keeps shared command IDs alive.
            repeatProduction = scene.store.factoryRepeat(work.upgradeOf);
            scene.store.kill(work.upgradeOf);
        }
        // OUT of fixed point, here at the edge (§7 P10.0). Putting a unit on the map needs
        // a model and a float transform, so this is the legitimate direction — the sim
        // holds the authority and the renderer gets a copy, never the other way round.
        const std::array<float, 3> site{rm::sim::fxToFloat(work.position[0]),
                                        rm::sim::fxToFloat(work.position[1]),
                                        rm::sim::fxToFloat(work.position[2])};
        // The shared authority (`structureFacing`) rather than a local bearing: the
        // in-progress site and the placement ghost draw with the same call, which is what
        // keeps a finished building from snapping away from its own construction model.
        const rm::Brad yaw = structureFacing(runner.field, work.position[0], work.position[2]);
        const auto spawned = spawnUnit(scene, runner.content, runner.field,
                                       std::string{scene.pathOf(static_cast<rm::UnitTypeIndex>(work.blueprintIndex))},
                                       site, scene.armies[army], yaw);
        // `UnitFinished` after `UnitCreated`, which `spawnUnit` raised: the pair is Recoil's
        // (`04 §4.2` — `UnitCreated` then `UnitFinished` when the build completes) and the
        // distinction matters to anything that treats a built unit differently from one placed
        // at match start. Both come from the caller, because both need the model to exist.
        if (spawned) {
            // Only what materialised: a completion whose spawn failed built nothing.
            runner.matrixBuilt.push_back(
                MatrixBuilt{.type = static_cast<rm::UnitTypeIndex>(work.blueprintIndex),
                            .army = work.armyIndex});
            // Deploy animations start now: one-shot folds play from completion.
            // Recorded only for types whose batch holds one — ordinary units
            // would only grow the map.
            const std::size_t batch =
                scene.batchOf(static_cast<rm::UnitTypeIndex>(work.blueprintIndex));
            if (batch != rm::app::UnitScene::kNoBatch && batch < scene.batches.size()
                && scene.batches[batch].unpackOneshot) {
                scene.deployedTick[spawned->index] =
                    static_cast<rm::TickIndex>(tickIndex);
            }
            for (const auto& entry : pending) {
                auto state = entry.snapshot();
                state.unit = *spawned;
                auto payload = scene.store.liveCommand(entry.payload().id);
                assert(payload != nullptr); // Retained by pending until transferred.
                std::replace(payload->units.begin(), payload->units.end(), work.upgradeOf, *spawned);
                std::ranges::sort(payload->units, {}, [](rm::sim::UnitId id) {
                    return std::pair{id.index, id.generation};
                });
                (void)scene.store.orders()[spawned->index].give(
                    rm::sim::QueuedCommand{std::move(state), payload}, true);
            }
            if (work.isUpgrade()) (void)scene.store.setFactoryRepeat(*spawned, repeatProduction);
            // PRODUCTION QUEUED ON THE RISING FACTORY. A player may queue units on a factory
            // that has not finished construction (retail does); the sim parks those orders on
            // the founder's queue because the factory unit does not exist until this moment.
            // Hand them over now, through the same payload-rewrite machinery the upgrade
            // transfer above uses. Deterministic in replay: both runs hold identical builder
            // queues at the identical completion tick.
            if (!work.isUpgrade() && scene.store.alive(work.builder)) {
                const rm::unitdef::UnitDef* risen =
                    &buildableDef(scene, work.blueprintIndex);
                if (risen->hasCategory("FACTORY") && !risen->isMobile()
                    && risen->economyBuildUnit.empty()) {
                    std::vector<rm::sim::QueuedCommand> handover;
                    for (const auto& entry : scene.store.orders()[work.builder.index].entries()) {
                        if (entry.kind() != rm::sim::CommandKind::Build) continue;
                        const auto* product = scene.catalog.def(entry.buildType());
                        if (product == nullptr || !product->isMobile()) continue;
                        handover.push_back(entry); // Keeps shared command IDs alive.
                    }
                    for (const auto& entry : handover) {
                        auto& queue = scene.store.orders()[work.builder.index];
                        (void)queue.removeExact(&entry.payload());
                        auto state = entry.snapshot();
                        state.unit = *spawned;
                        auto payload = scene.store.liveCommand(entry.payload().id);
                        assert(payload != nullptr); // Retained by handover until transferred.
                        std::replace(payload->units.begin(), payload->units.end(),
                                     work.builder, *spawned);
                        std::ranges::sort(payload->units, {}, [](rm::sim::UnitId id) {
                            return std::pair{id.index, id.generation};
                        });
                        (void)scene.store.orders()[spawned->index].give(
                            rm::sim::QueuedCommand{std::move(state), payload}, true);
                    }
                }
            }
            scene.events.emit(rm::sim::Event{
                .kind = rm::sim::EventKind::UnitFinished,
                .unit = *spawned,
                .instigator = work.isUpgrade() ? work.upgradeOf : rm::sim::UnitId{},
                .builder = work.builder,
                .army = work.armyIndex,
                .amount = work.cost.mass,
                .at = work.position,
            });
        }
        // `C-261`'s crab-egg hatch, retail's `cybranunits.lua:355-400`: a
        // `CConstructionEggUnit` — the Megalith's FACTORY+STRUCTURE product —
        // runs its `OnStopBeingBuilt` the moment it stands, which
        // `CreateUnitHPR`s `bp.Economy.BuildUnit` at the egg's position under
        // the same army and then `Destroy()`s the egg. Here rather than in the
        // sim for the same reason the egg itself spawned here: the hatch needs
        // a model out of the VFS. `Destroy()`, not a death — the egg leaves no
        // wreck, no report and no kill credit, and its `UnitFinished` above is
        // the last word it ever gets. The product gets `UnitCreated` inside
        // `spawnUnit` and nothing more: it was never under construction.
        if (spawned) {
            const rm::unitdef::UnitDef& eggDef =
                buildableDef(scene, work.blueprintIndex);
            if (!eggDef.economyBuildUnit.empty()) {
                (void)spawnUnit(scene, runner.content, runner.field,
                                unitBlueprintPath(eggDef.economyBuildUnit), site,
                                scene.armies[army], yaw);
                scene.store.destroy(*spawned);
                continue;
            }
        }
        // `C-225` + `C-264`: a CARRIER stores its air product in internal
        // storage instead of rolling it off — retail's `AddUnitToStorage`
        // gated by `TransportHasAvailableStorage`, i.e. `(stored + reserved)
        // < StorageSlots`. "Reserved" is the carrier's other air products
        // still rising on the pad. This is the `FinishedBuildingState` half
        // of C-264's shared carrier/mobile-factory pattern: the product was
        // attached to `BuildAttachBone` for the whole build (the sim's
        // stand-in is the pad-anchored `Construction` row — see the C-264
        // re-anchor in `advanceOrders`), so on completion it detaches and
        // either stores here or takes the `IssueMoveOffFactory` roll-off
        // below. This is state, not a command, so it runs identically under
        // replay.
        bool storedOnCarrier = false;
        if (spawned && scene.store.alive(work.builder)) {
            const rm::unitdef::UnitDef* builderDef =
                scene.catalog.def(scene.store.typeAt(work.builder.index));
            const rm::unitdef::UnitDef& productDef =
                buildableDef(scene, work.blueprintIndex);
            if (builderDef != nullptr && builderDef->isCarrier()
                && productDef.motion == rm::unitdef::MotionType::Air) {
                int reserved = 0;
                for (const rm::sim::Construction& rising : scene.building) {
                    if (rising.builder == work.builder && !rising.finished()
                        && buildableDef(scene, rising.blueprintIndex).motion
                               == rm::unitdef::MotionType::Air) {
                        ++reserved;
                    }
                }
                const int stored =
                    static_cast<int>(scene.store.childrenOf(work.builder).size());
                if (stored + reserved < builderDef->transport.storageSlots) {
                    storedOnCarrier = rm::sim::attachCargo(
                        scene.store, scene.catalog, *builderDef, work.builder,
                        *spawned);
                }
            }
        }
        // The roll-off STANDS DOWN in a replay: its move was recorded by the original
        // run and replays from the log — issuing it here as well would order it twice.
        if (storedOnCarrier) {
            continue;  // a stored aircraft does not roll off the pad
        }
        if (spawned && runner.replay == nullptr
            && buildableDef(scene, work.blueprintIndex).isMobile()) {
            // Off the factory floor: straight to the fight once the wave has gone, to the
            // rally point outside the base while it forms.
            const auto target = army < runner.scripts.size()
                                        && runner.scripts[army]->attackLaunched()
                                    ? nearestEnemyCommander(scene, work.armyIndex,
                                                            work.position)
                                    : std::nullopt;
            // The player's rally point outranks the default roll-off and the
            // attack wave alike: an explicit order beats both. Stored in world
            // elmos as floats; fixed point only where the sim computes.
            // `C-189`: the lookup walks the guard chain transitively
            // (`Unit+0x4e0`) — an assisting factory's product rolls to the
            // rally of the unit at the chain's end, not its own.
            const rm::sim::UnitId rallyOwner =
                rm::sim::terminalGuardTarget(work.builder, scene.store);
            const auto rally = scene.rallyPoints.find(rallyOwner.index);
            std::array<rm::sim::Fx, 2> to =
                rally != scene.rallyPoints.end()
                    ? std::array<rm::sim::Fx, 2>{rm::sim::fxFromFloat(rally->second[0]),
                                                rm::sim::fxFromFloat(rally->second[1])}
                    : target ? std::array<rm::sim::Fx, 2>{(*target)[0], (*target)[2]}
                             : rm::sim::rolloffPoint(
                                   work.position,
                                   rm::sim::Fx::fromInt(runner.field.squaresX *
                                                       rm::kSquareSize / 2),
                                   rm::sim::Fx::fromInt(runner.field.squaresZ *
                                                       rm::kSquareSize / 2));
            if (scene.store.motion()[spawned->index].surfaceWater) {
                const auto type = static_cast<std::size_t>(scene.store.typeAt(spawned->index));
                // A factory-built sub leaves the pad already submerged: clamp
                // its roll-off on the layer it actually occupies, not the
                // surfaced hull's draft.
                const rm::sim::PassabilityGrid& grid =
                    scene.store.motion()[spawned->index].submersible
                        && scene.store.motion()[spawned->index].submerged
                        ? runner.passability.gridForSubmerged(scene, type)
                        : runner.passability.gridFor(scene, type);
                if (const auto waterTarget = rm::sim::reachablePointToward(
                        grid, work.position[0], work.position[2], to[0], to[1])) {
                    to = *waterTarget;
                }
            }
            (void)issueMove(scene, *spawned, playerDriving(scene, work.armyIndex),
                            static_cast<rm::TickIndex>(tickIndex), to[0], to[1], false,
                            rm::sim::CommandKind::Move, rm::sim::CommandPhase::PostSpawn);
        }
    }

    const auto replayPost = submitReplayPhase(rm::sim::CommandPhase::PostSpawn);
    dispatchPhase(rm::sim::CommandPhase::PostSpawn, replayPost);

    // Nothing to rebuild any more. This used to re-point a vector of per-batch spans,
    // because a spawn into an existing batch reallocated the vector it landed in and left
    // every span into it dangling — a segfault for the first reader that looked straight
    // after the call. The store hands out spans on demand instead, so a grown array is
    // simply a longer span next time somebody asks.
    scene.grewThisTick = false;

    // THE SNAPSHOT (§7 P7.1), last thing in the tick — after the spawns, so a unit that
    // appeared this tick is in it. `publish` rotates: what was current becomes previous, and
    // the frame loop draws between the two.
    scene.publish(static_cast<rm::TickIndex>(tickIndex) + 1);
    scene.advanceSecondaryTurrets(static_cast<rm::TickIndex>(tickIndex));
    if (scene.trialAlignmentDebug) scene.logTrialAlignment();
    advanceCharges(scene, runner.tick);
    scene.advanceShieldEffects();

    // Five seconds of simulation time: useful attribution without a per-frame log flood.
    if (tracing && tickIndex % static_cast<int>(5 * gAppTickRate.ticksPerSecond()) == 0) {
        const auto perSecond = [](rm::sim::Mag value) {
            return static_cast<double>(rm::sim::magToFloat(value))
                * gAppTickRate.ticksPerSecond();
        };
        for (std::size_t army = 0; army < scene.economies.size(); ++army) {
            const auto& economy = scene.economies[army];
            rm::log::writef(rm::log::Level::Debug, "economy",
                "tick=%d army=%zu stored=M:%.1f,E:%.1f income/s=M:%.2f,E:%.2f use/s=M:%.2f,E:%.2f requested/s=M:%.2f,E:%.2f",
                tickIndex, army, static_cast<double>(rm::sim::magToFloat(economy.stored.mass)),
                static_cast<double>(rm::sim::magToFloat(economy.stored.energy)),
                perSecond(economy.incomePerTick.mass), perSecond(economy.incomePerTick.energy),
                perSecond(economy.usageLastTick.mass), perSecond(economy.usageLastTick.energy),
                perSecond(economy.requestedLastTick.mass), perSecond(economy.requestedLastTick.energy));
        }
        for (const auto& flow : scene.resourceFlows) {
            if (flow.incomePerTick.mass == rm::sim::Mag{} && flow.incomePerTick.energy == rm::sim::Mag{}
                && flow.usageLastTick.mass == rm::sim::Mag{} && flow.usageLastTick.energy == rm::sim::Mag{}) continue;
            const auto* def = scene.store.alive(flow.unit)
                ? scene.catalog.def(scene.store.typeAt(flow.unit.index)) : nullptr;
            rm::log::writef(rm::log::Level::Debug, "economy",
                "tick=%d army=%d unit=%u:%u type=%s income/s=M:%.2f,E:%.2f use/s=M:%.2f,E:%.2f",
                tickIndex, flow.armyIndex, flow.unit.index, flow.unit.generation,
                def ? def->name.c_str() : "unknown", perSecond(flow.incomePerTick.mass),
                perSecond(flow.incomePerTick.energy), perSecond(flow.usageLastTick.mass),
                perSecond(flow.usageLastTick.energy));
        }
    }

    if (tracing) {
        for (const auto& event : scene.events.all()) {
            if (event.kind == rm::sim::EventKind::ConstructionStarted) {
                rm::log::writef(rm::log::Level::Debug, "construction",
                    "tick=%d unit=%u:%u stage=started army=%d", tickIndex,
                    event.instigator.index, event.instigator.generation, event.army);
            }
        }
        for (const auto& work : report.finished) {
            rm::log::writef(rm::log::Level::Debug, "construction",
                "tick=%d unit=%u:%u stage=completed product=%zu", tickIndex,
                work.builder.index, work.builder.generation, work.blueprintIndex);
            fundingBefore.erase({work.builder.index, work.builder.generation});
        }
        for (const auto& work : scene.building) {
            const auto before = fundingBefore.find({work.builder.index, work.builder.generation});
            if (work.finished() || before == fundingBefore.end()) continue;
            const auto fundingState = [](rm::sim::Fx funded) {
                return funded == rm::sim::Fx{} ? 0 : funded < rm::sim::kFxOne ? 1 : 2;
            };
            if (fundingState(before->second) == fundingState(work.fundedLastTick)) continue;
            const char* stage = work.fundedLastTick == rm::sim::Fx{} ? "stalled"
                : before->second == rm::sim::Fx{} ? "resumed"
                : work.fundedLastTick < rm::sim::kFxOne ? "throttled" : "fully-funded";
            rm::log::writef(rm::log::Level::Debug, "construction",
                "tick=%d unit=%u:%u stage=%s product=%zu funded=%.4f", tickIndex,
                work.builder.index, work.builder.generation, stage, work.blueprintIndex,
                static_cast<double>(rm::sim::fxToFloat(work.fundedLastTick)));
        }
    }

    // LAST, so the dump is the whole tick: the sim's own events and then the caller's
    // `UnitCreated`/`UnitFinished`, in the order they happened. Printed before the caller-side
    // work at first, which meant the two kinds only the caller can raise were emitted after the
    // print and cleared by the next tick — declared, emitted, and never once observable.
    if (gPrintEvents) {
        printEvents(scene.events, now);
    }

    return report;
}

void UnitScene::poseCombatParticles(std::span<rm::Particle> frame) const {
    static const bool traceMotion = std::getenv("RM_MOTION_TRACE") != nullptr;
    std::optional<MotionTrace> trace;
    if (traceMotion) trace.emplace(*this, frame);
    using Kind = rm::CombatAttachment::Kind;
    for (const auto& binding : combatEffectState.attachments) {
        if (binding.kind == Kind::Exhaust || binding.kind == Kind::Contrail) {
            if (const auto where = drawnAt(binding.owner)) {
                const auto& pose = drawScratch[where->batch][where->instance];
                poseAircraftStrip(frame[binding.first], binding,
                                  {pose.position, pose.rotationX, pose.rotationY, pose.rotationZ});
            }
            continue;
        }
        auto from = binding.from;
        auto to = binding.to;
        if (binding.kind != Kind::Strike) {
            if (const auto where = drawnAt(binding.owner)) {
                const auto& pose = drawScratch[where->batch][where->instance];
                from = weaponMuzzle(binding.owner, binding.weapon, binding.muzzleIndex, &pose,
                                    binding.weaponIndex)
                           .value_or(from);
            }
        }
        if (const auto where = drawnAt(binding.target)) {
            const auto& position = drawScratch[where->batch][where->instance].position;
            if (binding.kind == Kind::Strike) from = position;
            else to = position;
        }

        auto group = frame.subspan(binding.first, binding.count);
        if (binding.kind == Kind::Beam) {
            // Same start + unit axis * length convention as appendWeaponVisual.
            std::array<float,3> axis{to[0]-from[0], to[1]-from[1], to[2]-from[2]};
            const float length = std::hypot(axis[0], axis[1], axis[2]);
            if (length > 0) for (float& component : axis) component /= length;
            for (auto& strip : group) {
                strip.origin = from;
                strip.axis = axis;
                strip.length = length;
            }
        } else if (binding.kind == Kind::BeamNodes) {
            // The procedural beam has one core and one halo at each sample.
            constexpr std::size_t perNode = 2;
            const auto steps = group.size() / perNode - 1;
            for (std::size_t i = 0; i < group.size(); ++i) {
                const float t = static_cast<float>(i / perNode) / static_cast<float>(steps);
                for (std::size_t j = 0; j < from.size(); ++j)
                    group[i].origin[j] = std::lerp(from[j], to[j], t);
            }
        } else {
            // Keep each particle's authored random displacement from its emitter.
            for (auto& particle : group) {
                const bool onWater = particle.material < weaponVisuals.materials.size()
                                     && weaponVisuals.materials[particle.material].snapToWaterline;
                for (std::size_t j = 0; j < from.size(); ++j) {
                    if (onWater && hasWater && j == 1) continue;
                    particle.origin[j] += from[j] - binding.from[j];
                }
            }
        }
    }
    if (trace) trace->write(*this, frame);
}

void march(UnitScene& scene, const rm::HeightField& field, PassabilitySet& passability,
           const MarchOptions& options, std::span<const rm::AmbientEmitter> ambient,
           std::vector<rm::Particle>& dust, const rm::vfs::Vfs& content,
           std::span<const rm::mapinfo::StartPosition> starts,
           std::span<const rm::scenario::Marker> markers,
           const rm::scenario::ScenarioOptions& scenarioOptions) {
    std::size_t routed = 0;
    std::size_t total = 0;
    std::vector<bool> announced(scene.armies.size(), false);
    // `--march` sends everything at one point; `--play` lets the match decide.
    if (options.orderAll) {
        for (rm::UnitIndex slot = 0; slot < scene.store.slotCount(); ++slot) {
            {
                ++total;
                if (issueMove(scene, scene.store.idAt(slot),
                              playerDriving(scene, scene.store.motion()[slot].armyIndex), 0,
                              rm::sim::fxFromFloat(options.x),
                              rm::sim::fxFromFloat(options.z))) {
                    ++routed;
                }
            }
        }
        (void)dispatchCommands(scene, field, passability, 0, rm::sim::CommandPhase::PreTick);
    }

    // Whole ticks from a duration, rather than feeding a wall clock: this has
    // to land on exactly the same state every run.
    // Through the RUN'S rate, not the default one. This read `kTicksPerSecond` and so ran a
    // 520-second `--play` for 5200 ticks whatever `--tick-rate` said — at 20 Hz that is 260
    // seconds of match, which is why nothing was built and nobody fired. Exactly the bug
    // §5.1 exists to prevent, found by running the four rates rather than by reading.

    const auto ticks =
        static_cast<int>(gAppTickRate.ticks(rm::sim::seconds(options.seconds)));

    // The caller-side tick, shared with the windowed frame loop. See MatchRunner.
    MatchRunner runner =
        makeMatchRunner(scene, field, passability, content, starts, markers,
                        rm::sim::PlayableRect{
                            .minX = {},
                            .maxX = rm::sim::fxFromFloat(field.widthElmos()),
                            .minZ = {},
                            .maxZ = rm::sim::fxFromFloat(field.depthElmos()),
                        },
                        scenarioOptions);

    // Per-tick state hashes, kept when this run has been asked to record or check them.
    // Reserved up front so the recording cannot itself perturb what it measures by
    // reallocating mid-match.
    std::optional<rm::sim::ReplayLog> recorded;
    if (!options.checkHashLogPath.empty()) {
        auto log = rm::sim::readHashLog(options.checkHashLogPath);
        if (!log) {
            std::printf("determinism: cannot read %s — %s\n", options.checkHashLogPath.c_str(),
                        log.error().message.c_str());
        } else {
            recorded = std::move(*log);
        }
    }
    const bool hashing = !options.hashLogPath.empty() || recorded.has_value();
    const bool detailed = (!options.hashLogPath.empty() && options.hashSubsystems)
                          || (recorded && !recorded->subsystems.empty());
    std::vector<rm::StateHash> hashes;
    std::vector<rm::sim::SubsystemHashes> subsystems;
    if (hashing) {
        hashes.reserve(static_cast<std::size_t>(ticks));
    }
    if (detailed) {
        subsystems.reserve(static_cast<std::size_t>(ticks));
    }

    const float kTickSeconds = gAppTickRate.secondsPerTick();
    float dustDebt = 0.0f;
    float ambientDebt = 0.0f;
    std::uint32_t dustSeed = 0x51ED27u;
    std::vector<rm::DustEmitter> emitters;

    // `--ai-sanity`: profile the sandbox the FAF opponents actually use. When no live sandbox
    // exists — either none was requested or its boot failed — a standalone one is pumped on the
    // match clock instead; either way, what got built is tallied for the report.
    // `--replay-commands`: the log drives, nothing thinks. Loaded before the loop so a
    // bad path aborts the run instead of replaying half a match; scripts emptied so the
    // opponents' slot in the tick belongs to the log's own commands.
    std::optional<rm::sim::CommandLog> replayLog;
    std::vector<std::string> replayPaths;
    if (!options.replayCommandsPath.empty()) {
        replayLog = rm::sim::readCommandLog(options.replayCommandsPath, &replayPaths);
        if (!replayLog) {
            std::printf("replay: cannot read %s — refusing to run half a match\n",
                        options.replayCommandsPath.c_str());
            return;
        }
        runner.scripts.clear();
        runner.replay = &*replayLog;
        runner.replayPaths = &replayPaths;
        std::printf("replay: %zu command(s) from %s, driving to tick %llu\n",
                    replayLog->size(), options.replayCommandsPath.c_str(),
                    replayLog->lastTick());
    }

    rm::ai::FafAi* sanity = nullptr;
    std::unique_ptr<rm::ai::FafAi> ownSanity;
    std::map<rm::UnitTypeIndex, std::size_t> builtByType;
    if (options.aiSanity) {
        if (runner.fafSandbox != nullptr) {
            // `--ai-faf` already booted the sandbox the opponents play in — measure THAT
            // one. Its corpus loaded before this line, so the profile starts at the first
            // decision pass: with a live opponent the runtime code IS the report.
            sanity = runner.fafSandbox.get();
            sanity->setProfiling(true);
        } else {
            ownSanity = std::make_unique<rm::ai::FafAi>(rm::ai::defaultCorpus());
            if (ownSanity->ready()) {
                // Profiler BEFORE the entry points: with nothing driving an army, all the
                // corpus runs is load-time code, and a profile that starts after the load
                // reports ninety-five modules of running code as silence.
                ownSanity->setProfiling(true);
                rm::ai::importAiEntryPoints(*ownSanity);
                sanity = ownSanity.get();
            } else {
                std::printf("ai-sanity: %s\n", ownSanity->lastError().c_str());
                ownSanity.reset();
            }
        }
    }
    // --- Offline matrix state --------------------------------------------------
    //
    // Wall-clock progress and the early exit live here rather than in `advanceMatch`:
    // they are a reporting cadence over the run, not part of a tick, and the windowed
    // loop must never stop on victory or print progress lines.
    const bool matrixOut = !options.matrixOutPath.empty();
    const auto matrixWallStart = std::chrono::steady_clock::now();
    double matrixLastProgressSeconds = 0.0;
    std::vector<MatrixSnapshot> matrixSnapshots;
    bool matrixFinished = false;
    std::optional<int> matrixWinner;
    unsigned long long matrixTicksPlayed = 0;

    for (int i = 0; i < ticks; ++i) {
        const float now = static_cast<float>(i) * kTickSeconds;

        // ONE call, and the same one the windowed frame loop makes: the opponents'
        // decisions, the sim's tick, the wrecks, and the finished builds that become
        // units. See MatchRunner for what is deliberately left to each caller.
        const rm::sim::TickReport report = advanceMatch(runner, i, now);

        // Fingerprinted after the WHOLE caller-side tick, which deliberately includes the
        // units a finished construction spawned: what got built is part of what the match
        // did, and a hash that stopped at the sim's own passes would agree about two runs
        // that built different things. The renderer's side stays out on its own — the decal
        // buffer is not reachable from a group or a match, so `hashMatch` cannot see it.
        if (hashing) {
            hashes.push_back(rm::sim::hashMatch(scene.store, runner.match,
                                                detailed ? &subsystems.emplace_back() : nullptr));
        }

        if (!scene.armies.empty()) {

            // What the tick decided, announced. The decisions themselves are the sim's;
            // saying them out loud is this run's, which is why only the printing is left.
            for (const rm::sim::Army& army : scene.armies) {
                if (army.defeated && !announced[static_cast<std::size_t>(army.index)]) {
                    announced[static_cast<std::size_t>(army.index)] = true;
                    std::printf("  [%6.1fs] army %d (%s) has lost its commander\n",
                                static_cast<double>(now), army.index,
                                std::string{rm::sim::factionName(army.faction)}.c_str());
                }
            }
            if (report.matchEnded) {
                if (report.winner) {
                    std::printf("  [%6.1fs] team %d WINS\n", static_cast<double>(now),
                                *report.winner);
                } else {
                    std::printf("  [%6.1fs] a DRAW: every army lost its commander\n",
                                static_cast<double>(now));
                }
            }
        }
        // Matrix bookkeeping, after the announcements so the victory line still prints.
        matrixTicksPlayed = static_cast<unsigned long long>(i) + 1;
        if (report.matchEnded) {
            matrixFinished = true;
            matrixWinner = report.winner;
        }
        if (options.reportIntervalSeconds > 0.0) {
            const double wallSeconds =
                std::chrono::duration<double>(std::chrono::steady_clock::now()
                                              - matrixWallStart)
                    .count();
            if (wallSeconds - matrixLastProgressSeconds >= options.reportIntervalSeconds) {
                matrixLastProgressSeconds = wallSeconds;
                std::vector<MatrixSnapshotArmy> rows = printMatrixProgress(
                    scene, runner, matrixTicksPlayed, wallSeconds);
                if (matrixOut) {
                    matrixSnapshots.push_back(MatrixSnapshot{.tick = matrixTicksPlayed,
                                                             .wallSeconds = wallSeconds,
                                                             .armies = std::move(rows)});
                }
            }
        }
        // A matrix run ends on victory: `--play` is the time CAP, not the required length.
        // Gated on the report flag so plain `--play` keeps simulating the full duration.
        if (matrixOut && report.matchEnded) {
            break;
        }

        // What finished this tick, narrated. The spawning itself is `advanceMatch`'s, so
        // that the windowed loop gets the buildings too; only saying so is this run's.
        for (const rm::sim::Construction& work : report.finished) {
            const auto army = static_cast<std::size_t>(work.armyIndex);
            if (army >= scene.armies.size()) {
                continue;
            }
            std::printf("  [%6.1fs] army %zu completes %s\n", static_cast<double>(now), army,
                        buildableDef(scene, work.blueprintIndex).name.c_str());
            if (sanity != nullptr) {
                ++builtByType[static_cast<rm::UnitTypeIndex>(work.blueprintIndex)];
            }
        }

        // Only the harness's OWN sandbox pumps here — the opponents' shared one beats
        // inside advanceMatch, and a second pump per tick would be a second heart.
        if (ownSanity != nullptr) {
            (void)ownSanity->pump(i);
        }

        // Dust as the walk happens, aged as the walk continues, so what a capture
        // shows is a trail rather than a puff at everyone's feet.
        emitters.clear();
        for (rm::UnitIndex slot = 0; slot < scene.store.slotCount(); ++slot) {
            const rm::sim::MoveState& motion = scene.store.motion()[slot];
            if (motion.surfaceWater || motion.belowWater || motion.airborne) continue;
            emitters.push_back(rm::DustEmitter{
                .position = {rm::sim::fxToFloat(scene.store.transforms()[slot].x),
                             rm::sim::fxToFloat(scene.store.transforms()[slot].y),
                             rm::sim::fxToFloat(scene.store.transforms()[slot].z)},
                .moving = motion.moving,
                .topSpeedElmosPerSecond = rm::sim::fxToFloat(motion.speedPerTick)
                                          * static_cast<float>(
                                              gAppTickRate.ticksPerSecond()),
                .radiusElmos = rm::sim::fxToFloat(motion.radiusElmos),
            });
        }
        rm::advanceParticles(dust, kTickSeconds);
        scene.updateCombatAttachments();
        std::vector<rm::sim::Event> visualEvents;
        for (const auto& event : scene.events.all()) visualEvents.push_back(scene.combatVisualEvent(event));
        scene.appendLinkedFlashes(visualEvents);
        // The corpse's size for death bursts, read from its slot: motion persists
        // past death the way the kill ledger's type does, trusted only while the
        // slot still holds the corpse (generation match — a recycled slot belongs
        // to someone else's unit now).
        const auto corpseRadius = [&scene](rm::sim::UnitId id) {
            if (id.index < scene.store.slotCount()
                && scene.store.idAt(id.index).generation == id.generation) {
                return rm::sim::fxToFloat(scene.store.motion()[id.index].radiusElmos);
            }
            return 2.0f;
        };
        rm::emitCombatEffects(dust, visualEvents, &scene.weaponVisuals,
            &scene.combatEffectState, kTickSeconds, corpseRadius,
            [&scene](rm::sim::UnitId id, std::string_view key) {
                return rm::app::shotClassOf(scene, id, key);
            },
            [&scene](rm::sim::Fx x, rm::sim::Fx z) {
                return scene.terrainTypeGrid.at(x, z);
            },
            nullptr, scene.waterLevelForEffects());
        rm::emitProjectileTrails(dust, scene.projectiles, &scene.weaponVisuals, kTickSeconds);
        scene.projectileTrails.update(scene.projectiles, scene.weaponVisuals, kTickSeconds,
            [&](const rm::sim::Projectile& shot) {
                return scene.trailOrigin(shot.firedBy, shot.visualId, shot.visualWeaponIndex,
                                         shot.visualMuzzleIndex);
            });
        rm::emitDust(dust, emitters, field, kTickSeconds, dustDebt, dustSeed);
        rm::emitAmbient(dust, ambient, kTickSeconds, ambientDebt, dustSeed);
    }

    // A marched scene has been walked, so its walk cycles are paced by the
    // ground covered — the same rule the windowed path follows. This is also
    // what makes such a screenshot independent of `--time`: the sim decided
    // where the legs are, not the clock.
    // The walk cycles, paced from the snapshot, then gathered for drawing. Per TYPE because the
    // animation belongs to the model: every unit of one type shares its clock length, and the
    // pass writes each unit's own phase from the ground it has covered.
    //
    // Alpha 1 explicitly: a marched scene is a capture of one tick, and a blend of two would
    // make the screenshot depend on where the pre-run happened to stop.
    scene.publish(scene.snapshotCurrent.tick);
    scene.gatherForDrawing(1.0f, nullptr, {}, 0.0f, &field);
    scene.poseCombatParticles(dust);
    scene.combatEffectState.attachments.clear();

    // --- The sanity report ---------------------------------------------------
    //
    // Three answers, one block: what the match BUILT (the tech question — a T1-only tally
    // means the opponent has no tech-up, whoever is driving), what the AI corpus asked the
    // ENGINE for (the bindings work queue), and which of the corpus's OWN functions ran
    // (proof the AI's code executes, not merely loads).
    if (sanity != nullptr) {
        std::printf("\n=== AI SANITY ========================================================\n");

        std::size_t totalBuilt = 0;
        for (const auto& [type, count] : builtByType) {
            totalBuilt += count;
        }
        std::printf("  BUILT  %zu unit(s) across %zu type(s):\n", totalBuilt,
                    builtByType.size());
        std::vector<std::pair<rm::UnitTypeIndex, std::size_t>> ranked{builtByType.begin(),
                                                                      builtByType.end()};
        std::sort(ranked.begin(), ranked.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        for (const auto& [type, count] : ranked) {
            std::printf("    %6zu  %s\n", count, buildableDef(scene, type).name.c_str());
        }

        // DISTINCT FILES, not load events. `modules()` records every attempt: a missing file
        // is recorded again on every import (nothing to cache), and a cyclic import records —
        // and re-runs — a file that is still mid-load. Counting events reported "95 executed"
        // for what turned out to be far fewer files, and a sanity report that disagrees with
        // its own coverage line is worse than no report. Executed wins over Failed over
        // Missing when one path saw several outcomes.
        const auto foldedPath = [](std::string s) {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        };
        const auto outcomeRank = [](rm::ai::LoadOutcome outcome) {
            switch (outcome) {
            case rm::ai::LoadOutcome::Executed: return 2;
            case rm::ai::LoadOutcome::Failed: return 1;
            case rm::ai::LoadOutcome::Missing: return 0;
            }
            return 0;
        };
        std::map<std::string, rm::ai::LoadOutcome> outcomes;
        for (const rm::ai::ModuleLoad& module : sanity->modules()) {
            auto [it, fresh] = outcomes.try_emplace(foldedPath(module.path), module.outcome);
            if (!fresh && outcomeRank(module.outcome) > outcomeRank(it->second)) {
                it->second = module.outcome;
            }
        }
        std::size_t executed = 0;
        std::size_t missing = 0;
        std::size_t failed = 0;
        for (const auto& [path, outcome] : outcomes) {
            switch (outcome) {
            case rm::ai::LoadOutcome::Executed: ++executed; break;
            case rm::ai::LoadOutcome::Missing: ++missing; break;
            case rm::ai::LoadOutcome::Failed: ++failed; break;
            }
        }
        std::printf("  SANDBOX  %zu distinct modules executed, %zu missing (not vendored),"
                    " %zu failed; %zu thread(s) alive, %zu thread error(s)\n",
                    executed, missing, failed, sanity->threadsAlive(),
                    sanity->threadErrors().size());
        std::size_t shown = 0;
        for (const std::string& error : sanity->threadErrors()) {
            std::printf("    thread died: %s\n", error.c_str());
            if (++shown == 5) {
                break;
            }
        }
        // Name what failed, not just how many — a count nobody can act on is the silent
        // failure ADR-039 exists to avoid. Distinct paths only; a file that failed once is
        // re-imported by half the corpus.
        std::set<std::string> failedNamed;
        for (const rm::ai::ModuleLoad& module : sanity->modules()) {
            if (module.outcome == rm::ai::LoadOutcome::Failed
                && failedNamed.insert(foldedPath(module.path)).second
                && failedNamed.size() <= 5) {
                std::printf("    failed: %-40s %s\n", module.path.c_str(),
                            module.error.c_str());
            }
        }

        std::printf("  ENGINE BINDINGS CALLED (top 10 of the AI's asks):\n");
        shown = 0;
        for (const rm::ai::Binding& binding : sanity->report()) {
            if (binding.calls == 0) {
                break;  // the report is calls-first; zeroes are the tail
            }
            std::printf("    %8zu  %-28s %s\n", binding.calls, binding.name.c_str(),
                        std::string{rm::ai::fidelityName(binding.fidelity)}.c_str());
            if (++shown == 10) {
                break;
            }
        }

        std::printf("  AI CODE EXECUTED (top 15 corpus functions):\n");
        shown = 0;
        for (const auto& [where, count] : sanity->callProfile()) {
            std::printf("    %8zu  %s\n", count, where.c_str());
            if (++shown == 15) {
                break;
            }
        }
        if (sanity->callProfile().empty()) {
            std::printf("    (none ran — nothing forks threads at load, and no opponent"
                        " bridge drives a brain yet)\n");
        }

        // The opponent bridge's own ledgers: brain methods conditions wanted and did not
        // find (fail-closed, so each line is a builder family silently switched off), and
        // errors raised INSIDE condition code. Empty when no FAF opponent played.
        const std::vector<std::string> missingMethods =
            rm::ai::fafMissingBrainMethods(*sanity);
        if (!missingMethods.empty()) {
            std::printf("  BRAIN METHODS MISSING (conditions fail closed without them):\n");
            shown = 0;
            for (const std::string& line : missingMethods) {
                std::printf("    %s\n", line.c_str());
                if (++shown == 10) {
                    break;
                }
            }
        }
        const std::vector<std::string> conditionErrors = rm::ai::fafConditionErrors(*sanity);
        const std::string conditionErrorReport =
            rm::ai::formatFafConditionErrorReport(conditionErrors);
        std::printf("%s", conditionErrorReport.c_str());
        const auto builderConditions = rm::ai::fafBuilderConditions(*sanity);
        if (!builderConditions.empty()) {
            std::printf("  BUILDER CONDITION OBSERVATIONS (last check, not final-state reevaluation):\n");
            for (const auto& line : builderConditions) {
                std::printf("    %s\n", line.c_str());
            }
        }

        // Coverage from the other side: not "what did the imports miss" but "what sits in
        // the vendored tree that NOTHING imported". Missing modules above are files we chose
        // not to fetch; these are files we DID fetch that no import path reaches — either
        // dead vendoring or an entry point the sanity run does not load yet. FAF paths are
        // case-insensitive, so the comparison is too.
        const auto lowered = [](std::string s) {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        };
        std::set<std::string> loaded;
        for (const rm::ai::ModuleLoad& module : sanity->modules()) {
            if (module.outcome == rm::ai::LoadOutcome::Executed) {
                loaded.insert(lowered(module.path));
            }
        }
        std::vector<std::string> neverLoaded;
        std::size_t vendored = 0;
        const std::filesystem::path corpus = rm::ai::defaultCorpus();
        std::error_code ec;
        for (const auto& entry :
             std::filesystem::recursive_directory_iterator(corpus, ec)) {
            if (!entry.is_regular_file(ec) || entry.path().extension() != ".lua") {
                continue;
            }
            const std::string rel =
                "/" + entry.path().lexically_relative(corpus).generic_string();
            // `/engine/` is the annotation stubs the binding generator reads — documentation
            // of Moho's surface, not code the corpus ever imports. Counting them as "unused
            // AI code" would bury the real answer under seventy-eight files that were never
            // going to load.
            if (rel.starts_with("/engine/")) {
                continue;
            }
            ++vendored;
            if (!loaded.contains(lowered(rel))) {
                neverLoaded.push_back(rel);
            }
        }
        std::sort(neverLoaded.begin(), neverLoaded.end());
        std::printf("  COVERAGE  %zu of %zu vendored files executed", vendored - neverLoaded.size(),
                    vendored);
        if (neverLoaded.empty()) {
            std::printf(" — the whole vendored corpus is in use\n");
        } else {
            std::printf("; never loaded:\n");
            shown = 0;
            for (const std::string& path : neverLoaded) {
                std::printf("    %s\n", path.c_str());
                if (++shown == 12 && neverLoaded.size() > 12) {
                    std::printf("    ... and %zu more\n", neverLoaded.size() - shown);
                    break;
                }
            }
        }
        std::printf("======================================================================\n\n");
    }

    // --- Determinism ---------------------------------------------------------
    //
    // Written before the summaries below, so that a run whose whole purpose was the
    // artifact says whether it got one before saying anything else.
    if (!options.commandLogPath.empty()) {
        const auto blueprintOf = [&scene](std::uint32_t type) {
            return std::string{scene.pathOf(static_cast<rm::UnitTypeIndex>(type))};
        };
        if (rm::sim::writeCommandLog(scene.commands, options.commandLogPath, blueprintOf)) {
            std::printf("commands: %zu order(s) over %llu tick(s) written to %s\n",
                        scene.commands.size(),
                        static_cast<unsigned long long>(scene.commands.lastTick()),
                        options.commandLogPath.c_str());
        } else {
            std::printf("commands: cannot write %s\n", options.commandLogPath.c_str());
        }
    }

    if (hashing) {
        rm::sim::ReplayHeader header;
        header.ticksPerSecond = static_cast<int>(gAppTickRate.ticksPerSecond());
        header.widthsFingerprint = rm::sim::widthsFingerprint();
        header.tickCount = hashes.size();

        if (recorded) {
            auto d = rm::sim::compareHeaders(recorded->header, header);
            if (!d.incomparable) {
                d = rm::sim::compareHashes(recorded->hashes, hashes, recorded->subsystems,
                                           subsystems);
            }
            if (d.incomparable) {
                std::printf("determinism: NOT COMPARABLE — %s\n", d.why.c_str());
            } else if (!d.diverged) {
                std::printf("determinism: MATCH — %zu ticks identical to %s\n",
                            hashes.size(), options.checkHashLogPath.c_str());
            } else {
                std::printf("determinism: DIVERGED at tick %llu —"
                            " recorded %016llx, this run %016llx\n",
                            static_cast<unsigned long long>(d.tick),
                            static_cast<unsigned long long>(d.recorded),
                            static_cast<unsigned long long>(d.replayed));
                for (const auto& diff : d.subsystems) {
                    std::printf("            subsystem %s: recorded %016llx, this run %016llx\n",
                                diff.name, static_cast<unsigned long long>(diff.recorded),
                                static_cast<unsigned long long>(diff.replayed));
                }
                if (!d.why.empty()) {
                    std::printf("            %s\n", d.why.c_str());
                } else if (recorded->subsystems.empty()) {
                    std::printf("            record the reference with --hash-log PATH"
                                " --hash-subsystems to identify differing subsystems\n");
                }
            }
        }

        if (!options.hashLogPath.empty()) {
            std::span<const rm::sim::SubsystemHashes> columns;
            if (options.hashSubsystems) {
                columns = subsystems;
            }
            const auto written = rm::sim::writeHashLog(options.hashLogPath, header, hashes, columns);
            if (written) {
                std::printf("determinism: %zu tick hashes written to %s\n", hashes.size(),
                            options.hashLogPath.c_str());
            } else {
                std::printf("determinism: cannot write %s — %s\n",
                            options.hashLogPath.c_str(), written.error().message.c_str());
            }
        }
    }

    // Saying how many found a route matters on a map like aw04, where most
    // units are on islands: a unit that cannot walk there stays put, and
    // without this line that reads as the sim being broken.
    if (options.orderAll) {
        std::printf("march: %zu of %zu units routed to (%.0f, %.0f), %d ticks simulated,"
                    " %zu dust particles still in the air\n",
                    routed, total, static_cast<double>(options.x),
                    static_cast<double>(options.z), ticks, dust.size());
    } else {
        std::printf("play: %d ticks simulated, %zu dust particles still in the air\n", ticks,
                    dust.size());
    }

    if (!scene.armies.empty()) {
        // What the fight came to. Reported rather than inferred from a screenshot,
        // because a unit that died is a unit that is no longer in the frame and its
        // absence looks the same as its never having been there.
        rm::sim::Mag remaining{};
        rm::sim::Mag maximum{};
        for (const rm::sim::Health& one : scene.store.health()) {
            remaining += one.current;
            maximum += one.maximum;
        }

        std::printf("combat: %zu shots fired, %zu in flight, %zu unit(s) destroyed,"
                    " %.0f of %.0f hp left\n",
                    runner.shotsFired, scene.projectiles.size(), runner.unitsDestroyed,
                    static_cast<double>(rm::sim::magToFloat(remaining)),
                    static_cast<double>(rm::sim::magToFloat(maximum)));

        // Each commander's state, because the match hangs on exactly these numbers
        // and "the fight is still on" and "the fight never reached anyone" read the
        // same from the aggregate.
        for (rm::UnitIndex slot = 0; slot < scene.store.slotCount(); ++slot) {
            const rm::unitdef::UnitDef* def = scene.catalog.def(scene.store.typeAt(slot));
            if (def == nullptr || !rm::sim::isCommanderId(def->name)) {
                continue;
            }
            std::printf("  army %d commander: %.0f of %.0f hp\n",
                        scene.store.motion()[slot].armyIndex,
                        static_cast<double>(
                            rm::sim::magToFloat(scene.store.health()[slot].current)),
                        static_cast<double>(
                            rm::sim::magToFloat(scene.store.health()[slot].maximum)));
        }
        if (scene.deathBlasts > 0 || scene.features.size() > 0) {
            // Counted from the FEATURES now, not by dividing a vertex buffer by the vertices
            // per mark (§7 P6.2). The old form was the tell that the decal buffer was the only
            // record: to say how many things had died you had to do arithmetic on triangles.
            std::printf("wreckage: %zu wreck(s), %zu death explosion(s) dealing %.0f damage\n",
                        scene.features.size(), scene.deathBlasts,
                        static_cast<double>(rm::sim::magToFloat(scene.deathBlastDamage)));
        }
    }

    if (!scene.economies.empty()) {
        const rm::sim::Economy& first = scene.economies.front();
        std::printf("economy: %zu of %zu build(s) complete; army 0 holds %.0f mass /"
                    " %.0f energy, earning %.1f / %.1f a second against %.1f energy of"
                    " upkeep, %.0f%% funded\n",
                    runner.completedBuilds, scene.building.size(),
                    static_cast<double>(rm::sim::magToFloat(first.stored.mass)),
                    static_cast<double>(rm::sim::magToFloat(first.stored.energy)),
                    // Reported PER SECOND, which is what a reader wants, converted back from
                    // the per-tick figure the sim keeps.
                    static_cast<double>(rm::sim::magToFloat(first.incomePerTick.mass))
                        * gAppTickRate.ticksPerSecond(),
                    static_cast<double>(rm::sim::magToFloat(first.incomePerTick.energy))
                        * gAppTickRate.ticksPerSecond(),
                    static_cast<double>(rm::sim::magToFloat(first.upkeepPerTick.energy))
                        * gAppTickRate.ticksPerSecond(),
                    static_cast<double>(rm::sim::fxToFloat(first.fundedFraction)) * 100.0);
    }

    // --- Offline matrix report -------------------------------------------------
    //
    // One console table plus one JSON doc, printed and written only for `--matrix-out`.
    // The ledgers behind it accumulated all run, so this block is pure reporting: no sim
    // state is read except the lifetime counters and the alive counts.
    if (matrixOut && !scene.armies.empty()) {
        const double matrixWallSeconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - matrixWallStart)
                .count();
        const MatrixTypeResolver resolve = matrixResolver(scene);
        MatrixDoc doc;
        doc.commit = options.matrixCommit.empty() ? "unknown" : options.matrixCommit;
        doc.map = options.matrixMap;
        doc.tickCap = static_cast<unsigned long long>(ticks);
        doc.ticksPlayed = matrixTicksPlayed;
        doc.wallSeconds = matrixWallSeconds;
        doc.finished = matrixFinished;
        doc.hasWinner = matrixWinner.has_value();
        doc.winner = matrixWinner.value_or(0);
        std::printf("\n=== AI MATRIX ========================================================\n");
        if (matrixFinished) {
            if (matrixWinner) {
                std::printf("  outcome: team %d wins at tick %llu (%.0fs wall)\n", *matrixWinner,
                            matrixTicksPlayed, matrixWallSeconds);
            } else {
                std::printf("  outcome: DRAW at tick %llu (%.0fs wall)\n", matrixTicksPlayed,
                            matrixWallSeconds);
            }
        } else {
            std::printf("  outcome: tick cap (%d ticks) reached, no winner (%.0fs wall)\n", ticks,
                        matrixWallSeconds);
        }
        for (std::size_t army = 0; army < scene.armies.size(); ++army) {
            const int side = static_cast<int>(army);
            const rm::sim::Economy& economy = scene.economies[army];
            MatrixArmyOutcome outcome;
            outcome.army = side;
            outcome.personality = matrixPersonalityFor(army);
            outcome.faction =
                std::string{rm::sim::factionName(scene.armies[army].faction)};
            outcome.generatedMass =
                static_cast<double>(rm::sim::magToFloat(economy.generatedLifetime.mass));
            outcome.generatedEnergy =
                static_cast<double>(rm::sim::magToFloat(economy.generatedLifetime.energy));
            outcome.alive = matrixAliveForArmy(scene, side);
            outcome.built = summarizeMatrixBuilt(runner.matrixBuilt, side, resolve);
            outcome.standing = matrixStandingForArmy(scene, side, resolve);
            outcome.kills = tallyMatrixKills(runner.matrixKills, side, resolve);
            std::printf("  army %zu (%s/%s): %zu alive, generated %.0f mass / %.0f energy,"
                        " %zu enemy kills worth %.0f mass / %.0f energy / %.0f build-time\n",
                        army, outcome.faction.c_str(), outcome.personality.c_str(),
                        outcome.alive, outcome.generatedMass, outcome.generatedEnergy,
                        outcome.kills.kills, outcome.kills.massWorth,
                        outcome.kills.energyWorth, outcome.kills.buildTimeWorth);
            for (const MatrixTypeRow& row : outcome.standing) {
                std::printf("    standing %6zu  %s\n", row.count,
                            matrixTypeLabel(row.info).c_str());
            }
            for (const MatrixTypeRow& row : outcome.built) {
                std::printf("    built %6zu  T%d  %s\n", row.count, row.info.tech,
                            row.info.blueprint.c_str());
            }
            doc.armies.push_back(std::move(outcome));
        }
        doc.snapshots = std::move(matrixSnapshots);
        doc.deaths = summarizeMatrixDeaths(runner.matrixKills);
        std::printf("======================================================================\n");
        std::ofstream json(options.matrixOutPath);
        if (!json) {
            std::printf("matrix: cannot write %s\n", options.matrixOutPath.c_str());
        } else {
            writeMatrixJson(json, doc);
            std::printf("matrix: %llu tick(s) over %.0fs wall written to %s\n",
                        matrixTicksPlayed, matrixWallSeconds, options.matrixOutPath.c_str());
        }
    }
}

} // namespace rm::app
