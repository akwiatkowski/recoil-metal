// Orders as data, and the single path they take into the sim.
//
// PLAN2.md §7 P2.5's stated test: "a recorded human log and a synthetic script log replay
// through the same path." What makes that checkable is that there IS one path — `applyCommand`
// — so the test builds two logs from two sources and requires them to produce the same match.
//
// Also here, because it only became possible with this file: testing the human order path at
// all. A click used to go through AppKit, so "does an order route around water" could only be
// answered by clicking. A command is a struct.
#include <catch2/catch_test_macros.hpp>

#include "core/sim/Command.hpp"
#include "core/sim/Intel.hpp"
#include "core/sim/StateHash.hpp"
#include "core/sim/Skirmish.hpp"
#include "core/sim/UnitStore.hpp"

#include "support/FxMatchers.hpp"
#include "support/TestRoster.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <vector>

using rm::sim::Command;
using rm::sim::CommandIssue;
using rm::sim::CommandKind;
using rm::sim::CommandLog;
using rm::sim::CommandPhase;
using rm::sim::Player;
using rm::sim::UnitId;

namespace {

[[nodiscard]] rm::HeightField flatField() {
    rm::HeightField field;
    field.squaresX = 128;
    field.squaresZ = 128;
    field.baseHeight = 0.0f;
    field.heightScale = 1.0f;
    field.raw.assign(field.sampleCount(), std::uint16_t{0});
    return field;
}

/// A match with two armies, one unit each, and one player driving each.
struct Fixture {
    rm::HeightField field = flatField();
    // Free placement: these cases reason about exact order coordinates; the grid rule has
    // its own tests ([placement]).
    rm::sim::Terrain terrain{field, false, 0.0f, nullptr, {}, rm::sim::PlacementMode::Free};
    rm::sim::PassabilityGrid grid = rm::sim::buildPassability(field, 0.0f);
    rm::test::Roster roster;
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    std::vector<Player> players = rm::sim::onePlayerPerArmy(2, /*humanArmy=*/0);
    rm::sim::PathService paths;
    rm::TickIndex nextTick = 0;

    UnitId mine;
    UnitId theirs;

    Fixture() {
        rm::unitdef::UnitDef def;
        def.name = "test_tank";
        def.categories = {"LAND"};
        const rm::UnitTypeIndex type = roster.addType(def);
        mine = roster.add(type, 200.0f, 200.0f, 0, 500.0f);
        theirs = roster.add(type, 600.0f, 600.0f, 1, 500.0f);
    }

    /// The construction list a `Build` command lands in. A member so a case can inspect it.
    std::vector<rm::sim::Construction> building;

    [[nodiscard]] bool apply(const Command& command) {
        return rm::sim::applyCommand(command, roster.store, roster.catalog, players, armies,
                                     terrain, grid, roster.rate, &building, nullptr, nullptr,
                                     &paths);
    }

    [[nodiscard]] bool apply(const CommandIssue& issue) {
        return static_cast<bool>(rm::sim::applyCommand(
            issue, roster.store, roster.catalog, players, armies, terrain,
            [this](UnitId) { return &grid; }, roster.rate, &building, nullptr, nullptr,
            &paths));
    }

    /// Runs the match forward, applying whatever the log says on each tick — which is the
    /// replay loop, and the only loop either a live match or a replay needs.
    void run(const CommandLog& log, rm::TickIndex ticks, rm::sim::Intel* intel = nullptr) {
        std::vector<rm::sim::Projectile> shots;
        std::vector<rm::sim::Economy> economies(2);
        const std::vector<int> commandersEver(2, 0);

        for (rm::TickIndex tick = nextTick; tick < nextTick + ticks; ++tick) {
            for (const CommandIssue& issue : log.at(tick, CommandPhase::PreTick)) {
                (void)apply(issue);
            }
            // The routing table for queued orders, one entry per registered type (P4.1). The
            // fixture's units all share a grid, so this is a vector of one pointer repeated —
            // but it goes through the same field the app fills, so the tick exercises the same
            // code either way.
            const std::vector<const rm::sim::PassabilityGrid*> grids(roster.catalog.size(),
                                                                    &grid);
            rm::sim::Match match{.armies = armies,
                                 .economies = economies,
                                  .projectiles = &shots,
                                  .building = &building,
                                  .passability = grids,
                                  .pathService = &paths,
                                  .commandersEver = commandersEver,
                                  .intel = intel};
            (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain);
            for (const CommandIssue& issue : log.at(tick, CommandPhase::PostSpawn)) {
                (void)apply(issue);
            }
        }
        nextTick += ticks;
    }

    [[nodiscard]] rm::StateHash hash() {
        std::vector<rm::sim::Economy> economies(2);
        const std::vector<int> commandersEver(2, 0);
        rm::sim::Match match{.armies = armies,
                              .economies = economies,
                              .pathService = &paths,
                              .commandersEver = commandersEver};
        return rm::sim::hashMatch(roster.store, match);
    }
};

[[nodiscard]] Command moveOrder(rm::TickIndex tick, rm::PlayerIndex player, UnitId unit,
                                float x, float z) {
    return Command{.tick = tick,
                   .player = player,
                   .kind = CommandKind::Move,
                   .unit = unit,
                   .targetX = rm::test::fx(x),
                   .targetZ = rm::test::fx(z),
                   .buildType = 0};
}

[[nodiscard]] CommandIssue logged(Command command, std::uint32_t counter = 0,
                                  CommandPhase phase = CommandPhase::PreTick) {
    return CommandIssue{
        .tick = command.tick,
        .phase = phase,
        .source = static_cast<rm::CommandSource>(command.player),
        .id = rm::commandId(static_cast<rm::CommandSource>(command.player), counter),
        .player = command.player,
        .kind = command.kind,
        .queued = command.queued,
        .units = {command.unit},
        .targetX = command.targetX,
        .targetZ = command.targetZ,
        .target = command.target,
        .buildType = command.buildType,
    };
}

/// The facing `applyCommand` derives for a grouped move: the bearing from the live
/// group's centroid to the click (the stand-in for the wire command's formation
/// quaternion, C-151). Recomputed here from the same positions so the assertions
/// measure slot geometry, not the angle itself.
[[nodiscard]] rm::Brad groupFacing(rm::test::Roster& roster,
                                   const std::vector<UnitId>& units,
                                   rm::sim::Fx clickX, rm::sim::Fx clickZ) {
    rm::FxWide sumX = 0;
    rm::FxWide sumZ = 0;
    std::size_t count = 0;
    for (const UnitId unit : units) {
        if (!roster.store.alive(unit)) {
            continue;
        }
        sumX += roster.transform(unit).x.raw();
        sumZ += roster.transform(unit).z.raw();
        ++count;
    }
    if (count == 0) {
        return 0;
    }
    const rm::sim::Fx centreX = rm::sim::Fx::fromRaw(
        rm::sim::saturate(sumX / static_cast<rm::FxWide>(count)));
    const rm::sim::Fx centreZ = rm::sim::Fx::fromRaw(
        rm::sim::saturate(sumZ / static_cast<rm::FxWide>(count)));
    return rm::sim::fxBearing(clickX - centreX, clickZ - centreZ);
}

/// A queued target's projection onto the formation's facing axis, measured off the
/// click anchor. The front row sits at local z = 0; each later row trails one
/// collision diameter behind it.
[[nodiscard]] rm::sim::Fx forwardOffAnchor(const rm::sim::QueuedCommand& entry,
                                           rm::sim::Fx clickX, rm::sim::Fx clickZ,
                                           rm::Brad facing) {
    return (entry.targetX() - clickX) * rm::sim::fxSin(facing)
           + (entry.targetZ() - clickZ) * rm::sim::fxCos(facing);
}

/// The same projection onto the flank axis: local +x, the centre-outward column
/// order retail's `BlockBuilderLand` enumerates.
[[nodiscard]] rm::sim::Fx flankOffAnchor(const rm::sim::QueuedCommand& entry,
                                         rm::sim::Fx clickX, rm::sim::Fx clickZ,
                                         rm::Brad facing) {
    return (entry.targetX() - clickX) * rm::sim::fxCos(facing)
           - (entry.targetZ() - clickZ) * rm::sim::fxSin(facing);
}

} // namespace

TEST_CASE("a move command routes a unit, and a stop cancels it") {
    Fixture fix;

    CHECK(fix.apply(moveOrder(0, 0, fix.mine, 500.0f, 200.0f)));
    CHECK(fix.roster.motion(fix.mine).path.empty());
    fix.run(CommandLog{}, 2);
    CHECK(fix.roster.motion(fix.mine).moving);
    CHECK_FALSE(fix.roster.motion(fix.mine).path.empty());

    const Command stop{.tick = 1,
                       .player = 0,
                       .kind = CommandKind::Stop,
                       .unit = fix.mine,
                       .targetX = {},
                       .targetZ = {},
                       .buildType = 0};
    CHECK(fix.apply(stop));
    CHECK_FALSE(fix.roster.motion(fix.mine).moving);
    // The route is cleared too, or the unit resumes its old orders the moment something else
    // sets `moving`.
    CHECK(fix.roster.motion(fix.mine).path.empty());
}

TEST_CASE("a submerged submarine routes on its own depth, not the hull's draft",
          "[navy][depth]") {
    // C-205/C-219's layer admission: a `SurfacingSub`'s `Sub` layer asks for the
    // footprint's own `MinWaterDepth` — unauthored on every shipped sub, so
    // submerged routing asks "is it wet" — while the surfaced hull needs its
    // `Physics.Elevation` draft. A shelf 10 elmos under the waterline is a wall
    // to a hull drawing 12 and open water to the sub riding the seabed clamp
    // (C-200) beneath it.
    rm::HeightField field;
    field.squaresX = 64;
    field.squaresZ = 64;
    field.baseHeight = -20.0f;
    field.heightScale = 1.0f;
    field.raw.assign(field.sampleCount(), std::uint16_t{0});
    // One full pathfinding cell of shelf, spanning the map top to bottom:
    // squares 16..23 in X, terrain raised to height 0 — 10 elmos of water.
    for (int z = 0; z < field.verticesZ(); ++z) {
        for (int x = 16; x <= 24; ++x) {
            field.raw[static_cast<std::size_t>(z) * static_cast<std::size_t>(field.verticesX())
                      + static_cast<std::size_t>(x)] = std::uint16_t{20};
        }
    }
    const rm::sim::Terrain terrain{field, true, 10.0f};
    const rm::sim::PassabilityGrid surfaced =
        rm::sim::buildSurfaceWaterPassability(field, 10.0f, 12.0f);
    const rm::sim::PassabilityGrid submerged =
        rm::sim::buildSurfaceWaterPassability(field, 10.0f, 0.0f);
    const std::vector<const rm::sim::PassabilityGrid*> grids{&surfaced};
    const std::vector<const rm::sim::PassabilityGrid*> submergedGrids{&submerged};

    rm::test::Roster roster;
    rm::unitdef::UnitDef subDef;
    subDef.name = "test_sub";
    subDef.categories = {"NAVAL", "SUBMERSIBLE"};
    subDef.motion = rm::unitdef::MotionType::SurfacingSub;
    subDef.elevationElmos = -12.0f;
    const rm::UnitTypeIndex subType = roster.addType(subDef);
    const UnitId sub = roster.add(subType, 64.0f, 256.0f, 0, 500.0f);
    roster.motion(sub).submersible = true;
    roster.motion(sub).surfaceWater = true;

    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<Player> players = rm::sim::onePlayerPerArmy(1, /*humanArmy=*/0);
    // Queued, so intake stores the order and `advanceOrders` routes it — the
    // deferred pick is what the per-type spans feed.
    const CommandIssue issue{.tick = 0,
                             .source = 0,
                             .id = rm::commandId(0, 0),
                             .player = 0,
                             .kind = CommandKind::Move,
                             .queued = true,
                             .units = {sub},
                             .targetX = rm::test::fx(448.0f),
                             .targetZ = rm::test::fx(256.0f)};
    // Intake answers with the layer grid too — the same contract the app's
    // dispatcher fills.
    const auto gridForUnit = [&](UnitId) -> const rm::sim::PassabilityGrid* {
        return roster.motion(sub).submerged ? &submerged : &surfaced;
    };
    const auto issueAndAdvance = [&] {
        REQUIRE(static_cast<bool>(rm::sim::applyCommand(
            issue, roster.store, roster.catalog, players, armies, terrain, gridForUnit,
            roster.rate)));
        return rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids,
                                      roster.rate, nullptr, nullptr, nullptr, nullptr,
                                      nullptr, {}, nullptr, nullptr, nullptr, nullptr,
                                      nullptr, 0, submergedGrids);
    };

    SECTION("submerged, the shelf is open water") {
        roster.motion(sub).submerged = true;
        CHECK(issueAndAdvance() == 1);
        CHECK(roster.motion(sub).moving);
    }
    SECTION("surfaced, the hull's draft refuses the shelf") {
        roster.motion(sub).submerged = false;
        CHECK_FALSE(roster.motion(sub).moving);
    }
    SECTION("mid-dive still routes on the surfaced layer") {
        // C-219 holds the old layer until the transition completes: the dive is
        // ORDERED but `submerged` has not flipped, so the hull's draft still
        // governs.
        roster.motion(sub).submerged = false;
        roster.motion(sub).diveTargetSubmerged = true;
        CHECK_FALSE(roster.motion(sub).moving);
    }
}

TEST_CASE("path requests admitted during a beat wait until the next beat") {
    Fixture fix;
    const UnitId second = fix.roster.add(fix.roster.store.typeAt(fix.mine.index), 200.0f, 300.0f,
                                          0, 500.0f);

    CommandLog log;
    REQUIRE(log.record(logged(moveOrder(0, 0, fix.mine, 500.0f, 200.0f))));
    REQUIRE(log.record(logged(moveOrder(0, 0, second, 500.0f, 300.0f), 1)));

    // Both orders are admitted during beat 0, so neither is eligible for that beat's path service.
    // They wait for beat 1; the army's FIFO budget then admits only the first route.
    fix.run(log, 1);
    CHECK(fix.roster.motion(fix.mine).path.empty());
    CHECK(fix.roster.motion(second).path.empty());

    fix.run(CommandLog{}, 1);
    CHECK_FALSE(fix.roster.motion(fix.mine).path.empty());
    CHECK(fix.roster.motion(second).path.empty());

    fix.run(CommandLog{}, 1);
    CHECK_FALSE(fix.roster.motion(second).path.empty());
}

TEST_CASE("a homogeneous grouped ground move uses GrowthFormation land-slot topology") {
    Fixture fix;
    const UnitId second = fix.roster.add(fix.roster.store.typeAt(fix.mine.index), 200.0f, 300.0f,
                                         0, 500.0f);
    const UnitId third = fix.roster.add(fix.roster.store.typeAt(fix.mine.index), 200.0f, 400.0f,
                                        0, 500.0f);
    const UnitId fourth = fix.roster.add(fix.roster.store.typeAt(fix.mine.index), 200.0f, 500.0f,
                                         0, 500.0f);
    const UnitId fifth = fix.roster.add(fix.roster.store.typeAt(fix.mine.index), 200.0f, 600.0f,
                                        0, 500.0f);
    const rm::sim::Fx clickX = rm::test::fx(500.0f);
    const rm::sim::Fx clickZ = rm::test::fx(200.0f);

    // C-178 assigns slots once at issue time. GrowthFormation's five-unit land block fills its
    // four-wide first row before entering the second, so only its fifth slot has a Z offset.
    // Selection order is presentation-only, and the shared command retains the clicked anchor.
    // The enemy is refused before formation membership, so it cannot consume the second slot.
    // C-179/C-174 still admit one ordinary request per unit to the existing per-army FIFO.
    const CommandIssue issue{.tick = 0,
                             .source = 0,
                             .id = rm::commandId(0, 0),
                             .player = 0,
                             .kind = CommandKind::Move,
                              .units = {fifth, third, fix.theirs, second, fourth, fix.mine},
                             .targetX = clickX,
                             .targetZ = clickZ};
    const rm::sim::ApplyCommandResult result = rm::sim::applyCommand(
        issue, fix.roster.store, fix.roster.catalog, fix.players, fix.armies, fix.terrain,
        [&fix](UnitId) { return &fix.grid; }, fix.roster.rate, &fix.building, nullptr, nullptr,
        &fix.paths);

    REQUIRE(result.accepted == std::vector<UnitId>{fix.mine, second, third, fourth, fifth});
    REQUIRE(fix.paths.admissions().size() == 1);
    CHECK(fix.paths.admissions()[0].size() == 5);

    const auto& mineQueue = fix.roster.store.orders()[fix.mine.index].entries();
    const auto& secondQueue = fix.roster.store.orders()[second.index].entries();
    const auto& thirdQueue = fix.roster.store.orders()[third.index].entries();
    const auto& fourthQueue = fix.roster.store.orders()[fourth.index].entries();
    const auto& fifthQueue = fix.roster.store.orders()[fifth.index].entries();
    REQUIRE(mineQueue.size() == 1);
    REQUIRE(secondQueue.size() == 1);
    REQUIRE(thirdQueue.size() == 1);
    REQUIRE(fourthQueue.size() == 1);
    REQUIRE(fifthQueue.size() == 1);

    CHECK(mineQueue.front().payload().targetX == clickX);
    CHECK(mineQueue.front().payload().targetZ == clickZ);
    CHECK(secondQueue.front().payload().targetX == clickX);
    CHECK(secondQueue.front().payload().targetZ == clickZ);
    CHECK(thirdQueue.front().payload().targetX == clickX);
    CHECK(thirdQueue.front().payload().targetZ == clickZ);
    CHECK(fourthQueue.front().payload().targetX == clickX);
    CHECK(fourthQueue.front().payload().targetZ == clickZ);
    CHECK(fifthQueue.front().payload().targetX == clickX);
    CHECK(fifthQueue.front().payload().targetZ == clickZ);

    const auto differs = [](const rm::sim::QueuedCommand& a,
                            const rm::sim::QueuedCommand& b) {
        return a.targetX() != b.targetX() || a.targetZ() != b.targetZ();
    };
    CHECK(differs(mineQueue.front(), secondQueue.front()));
    CHECK(differs(mineQueue.front(), thirdQueue.front()));
    CHECK(differs(secondQueue.front(), thirdQueue.front()));
    CHECK(differs(thirdQueue.front(), fourthQueue.front()));
    CHECK(differs(fourthQueue.front(), fifthQueue.front()));
    // The block is rotated to face the click, so the front row is measured along
    // the facing axis: four members on the anchor line, the fifth one diameter back.
    // The facing derives from the issued selection — `theirs` counts toward the
    // centroid even though the command refuses it.
    const std::vector<UnitId> issued{fix.mine, second, third, fourth, fifth, fix.theirs};
    const rm::Brad facing = groupFacing(fix.roster, issued, clickX, clickZ);
    const auto onFrontRow = [&](const rm::sim::QueuedCommand& entry) {
        const rm::sim::Fx forward = forwardOffAnchor(entry, clickX, clickZ, facing);
        return forward > rm::sim::Fx::fromInt(-1) && forward < rm::sim::Fx::fromInt(1);
    };
    CHECK(onFrontRow(mineQueue.front()));
    CHECK(onFrontRow(secondQueue.front()));
    CHECK(onFrontRow(thirdQueue.front()));
    CHECK(onFrontRow(fourthQueue.front()));
    CHECK_FALSE(onFrontRow(fifthQueue.front()));

    // A Shift-move bypasses the path-service intake and appends its local queue entry directly.
    // It must keep the same fan-out rather than reconstructing targets from the shared anchor.
    CommandIssue queuedIssue = issue;
    queuedIssue.id = rm::commandId(0, 1);
    queuedIssue.queued = true;
    queuedIssue.targetX = rm::test::fx(700.0f);
    const rm::sim::ApplyCommandResult queuedResult = rm::sim::applyCommand(
        queuedIssue, fix.roster.store, fix.roster.catalog, fix.players, fix.armies, fix.terrain,
        [&fix](UnitId) { return &fix.grid; }, fix.roster.rate, &fix.building, nullptr, nullptr,
        &fix.paths);
    REQUIRE(queuedResult.accepted == std::vector<UnitId>{fix.mine, second, third, fourth, fifth});
    REQUIRE(mineQueue.size() == 2);
    REQUIRE(secondQueue.size() == 2);
    REQUIRE(thirdQueue.size() == 2);
    REQUIRE(fourthQueue.size() == 2);
    REQUIRE(fifthQueue.size() == 2);
    CHECK(differs(mineQueue.back(), secondQueue.back()));
    CHECK(differs(mineQueue.back(), thirdQueue.back()));
    CHECK(differs(secondQueue.back(), thirdQueue.back()));
    CHECK(differs(thirdQueue.back(), fourthQueue.back()));
    CHECK(differs(fourthQueue.back(), fifthQueue.back()));
    const rm::Brad queuedFacing =
        groupFacing(fix.roster, issued, queuedIssue.targetX, queuedIssue.targetZ);
    const auto onQueuedFrontRow = [&](const rm::sim::QueuedCommand& entry) {
        const rm::sim::Fx forward = forwardOffAnchor(
            entry, queuedIssue.targetX, queuedIssue.targetZ, queuedFacing);
        return forward > rm::sim::Fx::fromInt(-1) && forward < rm::sim::Fx::fromInt(1);
    };
    CHECK(onQueuedFrontRow(mineQueue.back()));
    CHECK(onQueuedFrontRow(secondQueue.back()));
    CHECK(onQueuedFrontRow(thirdQueue.back()));
    CHECK(onQueuedFrontRow(fourthQueue.back()));
    CHECK_FALSE(onQueuedFrontRow(fifthQueue.back()));
}

TEST_CASE("a mixed grouped ground move fills front rows by category", "[formation]") {
    Fixture fix;
    const auto typed = [&](std::string name, std::vector<std::string> categories) {
        rm::unitdef::UnitDef def;
        def.name = std::move(name);
        def.categories = std::move(categories);
        return fix.roster.addType(def);
    };
    // Issued engineers-first: the block must still put direct fire up front, in
    // tech order, with artillery and air defence behind it and engineers last.
    const UnitId engineer =
        fix.roster.add(typed("test_engineer", {"ENGINEER", "LAND", "MOBILE", "TECH1"}),
                       200.0f, 300.0f, 0, 500.0f);
    const UnitId aa =
        fix.roster.add(typed("test_aa", {"ANTIAIR", "LAND", "MOBILE", "TECH1"}), 200.0f,
                       400.0f, 0, 500.0f);
    const UnitId artillery =
        fix.roster.add(typed("test_artillery", {"ARTILLERY", "LAND", "MOBILE", "TECH1"}),
                       200.0f, 500.0f, 0, 500.0f);
    const UnitId tank1 =
        fix.roster.add(typed("test_tank1", {"DIRECTFIRE", "LAND", "MOBILE", "TECH1"}),
                       200.0f, 600.0f, 0, 500.0f);
    const UnitId tank2 =
        fix.roster.add(typed("test_tank2", {"DIRECTFIRE", "LAND", "MOBILE", "TECH2"}),
                       200.0f, 700.0f, 0, 500.0f);
    const rm::sim::Fx clickX = rm::test::fx(500.0f);
    const rm::sim::Fx clickZ = rm::test::fx(200.0f);

    const CommandIssue issue{.tick = 0,
                             .source = 0,
                             .id = rm::commandId(0, 0),
                             .player = 0,
                             .kind = CommandKind::Move,
                             .units = {engineer, aa, artillery, tank1, tank2},
                             .targetX = clickX,
                             .targetZ = clickZ};
    const rm::sim::ApplyCommandResult result = rm::sim::applyCommand(
        issue, fix.roster.store, fix.roster.catalog, fix.players, fix.armies, fix.terrain,
        [&fix](UnitId) { return &fix.grid; }, fix.roster.rate, &fix.building, nullptr, nullptr,
        &fix.paths);
    REQUIRE(result.accepted.size() == 5);

    const auto& engineerQueue = fix.roster.store.orders()[engineer.index].entries();
    const auto& aaQueue = fix.roster.store.orders()[aa.index].entries();
    const auto& artilleryQueue = fix.roster.store.orders()[artillery.index].entries();
    const auto& tank1Queue = fix.roster.store.orders()[tank1.index].entries();
    const auto& tank2Queue = fix.roster.store.orders()[tank2.index].entries();
    REQUIRE(engineerQueue.size() == 1);
    // Five units fill a four-wide first row: everyone but the engineer stands on
    // the line through the anchor perpendicular to the facing, and the T2 tank
    // stands left of the T1 within direct fire — measured on the rotated axes,
    // since the block now faces the click.
    const std::vector<UnitId> accepted{engineer, aa, artillery, tank1, tank2};
    const rm::Brad facing = groupFacing(fix.roster, accepted, clickX, clickZ);
    const auto onFrontRow = [&](const rm::sim::QueuedCommand& entry) {
        const rm::sim::Fx forward = forwardOffAnchor(entry, clickX, clickZ, facing);
        return forward > rm::sim::Fx::fromInt(-1) && forward < rm::sim::Fx::fromInt(1);
    };
    CHECK(onFrontRow(tank2Queue.front()));
    CHECK(onFrontRow(tank1Queue.front()));
    CHECK(onFrontRow(artilleryQueue.front()));
    CHECK(onFrontRow(aaQueue.front()));
    CHECK_FALSE(onFrontRow(engineerQueue.front()));
    CHECK(flankOffAnchor(tank2Queue.front(), clickX, clickZ, facing)
          < flankOffAnchor(tank1Queue.front(), clickX, clickZ, facing));
}

TEST_CASE("a stopped move is removed before path service spends work on it") {
    Fixture fix;

    REQUIRE(fix.apply(moveOrder(0, 0, fix.mine, 500.0f, 200.0f)));
    REQUIRE(fix.apply(Command{.tick = 0, .player = 0, .kind = CommandKind::Stop, .unit = fix.mine}));
    REQUIRE(fix.apply(moveOrder(0, 0, fix.mine, 600.0f, 200.0f)));

    fix.run(CommandLog{}, 2);
    CHECK_FALSE(fix.roster.motion(fix.mine).path.empty());
    CHECK(fix.roster.motion(fix.mine).path.back()[0] == rm::test::fx(600.0f));
}

TEST_CASE("a short move in one path cell reaches the clicked point") {
    Fixture fix;

    REQUIRE(fix.apply(moveOrder(0, 0, fix.mine, 220.0f, 220.0f)));
    fix.run(CommandLog{}, 2);
    const rm::sim::MoveState& motion = fix.roster.motion(fix.mine);
    REQUIRE(motion.path.size() == 1);
    CHECK(motion.path[0][0] == rm::test::fx(220.0f));
    CHECK(motion.path[0][1] == rm::test::fx(220.0f));
}

TEST_CASE("a player cannot order another army's units") {
    // THE AUTHORISATION CHECK, which was impossible before orders were data: with `orderTo`
    // called at the click site, nothing compared the clicker to the owner. Invisible in a
    // single-player game and the first thing a networked one gets wrong.
    Fixture fix;

    // Player 0 drives army 0. Ordering army 1's unit must be refused, and must change nothing.
    const Command trespass = moveOrder(0, 0, fix.theirs, 100.0f, 100.0f);
    CHECK_FALSE(fix.apply(trespass));
    CHECK_FALSE(fix.roster.motion(fix.theirs).moving);

    // And its own player can.
    CHECK(fix.apply(moveOrder(0, 1, fix.theirs, 100.0f, 100.0f)));
    fix.run(CommandLog{}, 2);
    CHECK(fix.roster.motion(fix.theirs).moving);
}

TEST_CASE("a defeated army takes no more orders") {
    Fixture fix;
    fix.armies[0].defeated = true;
    CHECK_FALSE(fix.apply(moveOrder(0, 0, fix.mine, 500.0f, 200.0f)));
    CHECK_FALSE(fix.roster.motion(fix.mine).moving);
}

TEST_CASE("a stale handle is refused, not resolved to whoever inherited the slot") {
    // The case that makes handles worth having. A player clicks a unit; it dies on the same
    // tick; the slot is reused by a new unit. The order must not arrive at the newcomer.
    Fixture fix;

    const UnitId doomed = fix.mine;
    fix.roster.store.kill(doomed);

    rm::unitdef::UnitDef def;
    def.name = "test_tank";
    const UnitId newcomer = fix.roster.add(fix.roster.addType(def), 200.0f, 200.0f, 0, 500.0f);
    REQUIRE(newcomer.index == doomed.index);       // same slot
    REQUIRE(newcomer.generation != doomed.generation);  // different unit

    CHECK_FALSE(fix.apply(moveOrder(0, 0, doomed, 500.0f, 200.0f)));
    CHECK_FALSE(fix.roster.motion(newcomer).moving);

    // The newcomer takes its own orders perfectly well.
    CHECK(fix.apply(moveOrder(0, 0, newcomer, 500.0f, 200.0f)));
    fix.run(CommandLog{}, 2);
    CHECK(fix.roster.motion(newcomer).moving);
}

TEST_CASE("an unreachable move retries twice after ten idle service beats before retiring") {
    // Driving into the water is a worse answer than not moving, but C-176 keeps the intent
    // through two wait-then-repath attempts before it gives up on the third failure.
    rm::HeightField sunken = flatField();
    sunken.baseHeight = -500.0f;  // the whole map is under water

    Fixture fix;
    fix.grid = rm::sim::buildPassability(sunken, 0.0f);

    CHECK(fix.apply(moveOrder(0, 0, fix.mine, 500.0f, 200.0f)));
    fix.run(CommandLog{}, 2);  // admission, then the first failed search
    CHECK_FALSE(fix.roster.store.orders()[fix.mine.index].empty());

    fix.run(CommandLog{}, 10);  // C-176's wait contains ten complete idle service passes
    CHECK_FALSE(fix.roster.store.orders()[fix.mine.index].empty());
    REQUIRE(fix.paths.retryWaits()[0] == 0);
    REQUIRE(fix.paths.failureCounts()[0] == 1);

    fix.run(CommandLog{}, 1);  // only now does the second failed search run
    CHECK_FALSE(fix.roster.store.orders()[fix.mine.index].empty());
    REQUIRE(fix.paths.retryWaits()[0] == 10);
    REQUIRE(fix.paths.failureCounts()[0] == 2);

    fix.run(CommandLog{}, 10);  // the second wait is also ten complete idle service passes
    REQUIRE(fix.paths.retryWaits()[0] == 0);
    REQUIRE(fix.paths.failureCounts()[0] == 2);

    fix.run(CommandLog{}, 1);  // the third failure retires the intent
    CHECK(fix.roster.store.orders()[fix.mine.index].empty());
}

TEST_CASE("queued movers to one goal share a single flow field") {
    // P10.5 (ADR-035 layer 2): a goal's route data is ONE reverse-Dijkstra field
    // every requester walks, not one A* search each — a shift-clicked column stops
    // paying a beat of path work per unit.
    Fixture fix;
    const rm::UnitTypeIndex type = fix.roster.store.typeAt(fix.mine.index);
    std::vector<UnitId> movers{fix.mine};
    for (int i = 0; i < 5; ++i) {
        movers.push_back(
            fix.roster.add(type, 200.0f + 40.0f * static_cast<float>(i + 1), 260.0f, 0, 500.0f));
    }
    for (const UnitId mover : movers) {
        REQUIRE(fix.apply(moveOrder(0, 0, mover, 900.0f, 500.0f)));
    }
    fix.run(CommandLog{}, 4);

    CHECK(fix.paths.fieldsCreated() == 1);
    for (const UnitId mover : movers) {
        CHECK(fix.roster.motion(mover).moving);
    }
}

TEST_CASE("a structure on the corridor redirects a later move around it") {
    // P10.5 (ADR-035 layer 3): a placed building is a blocking layer over the
    // terrain grid — routes asked for after it stands go around rather than through.
    Fixture fix;
    const rm::UnitTypeIndex type = fix.roster.store.typeAt(fix.mine.index);
    const UnitId wall = fix.roster.add(type, 512.0f, 200.0f, 0, 500.0f);
    fix.roster.motion(wall).speedPerTick = {};
    fix.roster.motion(wall).radiusElmos = rm::test::fx(40.0f);
    fix.run(CommandLog{}, 1);  // let the tick's blocking layer see the structure

    REQUIRE(fix.apply(moveOrder(0, 0, fix.mine, 900.0f, 200.0f)));
    fix.run(CommandLog{}, 6);

    const std::vector<std::array<rm::sim::Fx, 2>>& path = fix.roster.motion(fix.mine).path;
    REQUIRE_FALSE(path.empty());
    const std::vector<std::uint8_t> blocked =
        rm::sim::blockingCells(fix.roster.store, fix.grid, nullptr);
    for (const auto& point : path) {
        const int cell = fix.grid.cellAtWorld(point[1]) * fix.grid.cellsX
                       + fix.grid.cellAtWorld(point[0]);
        CHECK(blocked[static_cast<std::size_t>(cell)] == 0);
    }
}

TEST_CASE("a blocking change dirties only the fields it touches") {
    // The layer-3 contract: a placement invalidates the fields whose explored
    // region it lands in, and leaves the rest cached.
    Fixture fix;
    const rm::UnitTypeIndex type = fix.roster.store.typeAt(fix.mine.index);
    const UnitId other = fix.roster.add(type, 300.0f, 300.0f, 0, 500.0f);

    const auto request = [&fix](UnitId unit, float fromX, float fromZ,
                                float toX, float toZ, rm::CommandId command) {
        return rm::sim::PathRequest{.unit = unit,
                                    .command = command,
                                    .army = 0,
                                    .fromX = rm::test::fx(fromX),
                                    .fromZ = rm::test::fx(fromZ),
                                    .targetX = rm::test::fx(toX),
                                    .targetZ = rm::test::fx(toZ),
                                    .grid = std::make_shared<rm::sim::PassabilityGrid>(fix.grid)};
    };

    // Field A: goal cell (14,7). Field B: goal cell (1,14), far enough away that a
    // building in A's explored region is outside B's.
    fix.paths.enqueue(request(fix.mine, 200.0f, 200.0f, 900.0f, 500.0f, rm::CommandId{100}));
    fix.paths.enqueue(request(other, 300.0f, 900.0f, 100.0f, 900.0f, rm::CommandId{101}));
    for (int i = 0; i < 8; ++i) {
        (void)fix.paths.service();
    }
    REQUIRE(fix.paths.fieldsCreated() == 2);

    // A building at cell (14,0) sits inside A's frontier disc and outside B's.
    std::vector<std::uint8_t> blocked(
        static_cast<std::size_t>(fix.grid.cellsX) * static_cast<std::size_t>(fix.grid.cellsZ), 0);
    blocked[static_cast<std::size_t>(0) * static_cast<std::size_t>(fix.grid.cellsX) + 14] = 1;
    fix.paths.setBlocking(fix.grid, blocked);

    const UnitId again = fix.roster.add(type, 320.0f, 220.0f, 0, 500.0f);
    const UnitId againB = fix.roster.add(type, 340.0f, 880.0f, 0, 500.0f);
    fix.paths.enqueue(request(again, 320.0f, 220.0f, 900.0f, 500.0f, rm::CommandId{102}));
    fix.paths.enqueue(request(againB, 340.0f, 880.0f, 100.0f, 900.0f, rm::CommandId{103}));
    for (int i = 0; i < 8; ++i) {
        (void)fix.paths.service();
    }

    // A's field rebuilt; B's was reused untouched.
    CHECK(fix.paths.fieldsCreated() == 3);
}

TEST_CASE("a path retry wait changes the authoritative hash") {
    rm::HeightField sunken = flatField();
    sunken.baseHeight = -500.0f;

    Fixture fix;
    fix.grid = rm::sim::buildPassability(sunken, 0.0f);
    REQUIRE(fix.apply(moveOrder(0, 0, fix.mine, 500.0f, 200.0f)));
    fix.run(CommandLog{}, 2);  // admission, then the failed search starts C-176's wait

    const rm::StateHash waitingTenBeats = fix.hash();
    fix.run(CommandLog{}, 1);
    CHECK(fix.hash() != waitingTenBeats);
}

TEST_CASE("a published route retries a newly blocked final cell on its due pass") {
    Fixture fix;

    // Put the route in cell (0, 0): its phase is due at tick zero and then every 91 ticks.
    // The target is far enough away that the route remains published until the next due pass.
    fix.roster.transform(fix.mine).x = rm::test::fx(32.0f);
    fix.roster.transform(fix.mine).z = rm::test::fx(32.0f);
    fix.roster.reindex();
    constexpr rm::TickIndex kNextDueTick = 91;
    REQUIRE(rm::sim::pathPhaseDue(0, 0, fix.grid.cellsX, 0));
    REQUIRE(rm::sim::pathPhaseDue(0, 0, fix.grid.cellsX, kNextDueTick));

    REQUIRE(fix.apply(moveOrder(0, 0, fix.mine, 900.0f, 32.0f)));
    fix.run(CommandLog{}, 2);  // admission, then publication
    REQUIRE_FALSE(fix.roster.motion(fix.mine).path.empty());
    fix.roster.motion(fix.mine).speedPerTick = {};  // keep the published route in place

    const int finalX = fix.grid.cellAtWorld(rm::test::fx(900.0f));
    const int finalZ = fix.grid.cellAtWorld(rm::test::fx(32.0f));
    fix.grid.divisor[static_cast<std::size_t>(finalZ * fix.grid.cellsX + finalX)] = 0;

    // A pass not selected by the existing phase gate leaves the published route alone.
    REQUIRE_FALSE(rm::sim::pathPhaseDue(0, 0, fix.grid.cellsX, 2));
    fix.run(CommandLog{}, 1);
    CHECK_FALSE(fix.roster.motion(fix.mine).path.empty());

    fix.run(CommandLog{}, kNextDueTick - 3);
    REQUIRE_FALSE(fix.roster.motion(fix.mine).path.empty());

    const rm::CommandId command =
        fix.roster.store.orders()[fix.mine.index].active()->payload().id;
    fix.run(CommandLog{}, 1);  // tick 91: the next due pass

    // A stale route is withdrawn, but its command remains alive while the path service owns the
    // retry; a blocked destination must not turn a previously accepted player order into a drop.
    CHECK(fix.roster.motion(fix.mine).path.empty());
    CHECK_FALSE(fix.roster.store.orders()[fix.mine.index].empty());
    CHECK(fix.paths.contains(fix.mine, command));
}

TEST_CASE("a build command creates a construction, costed from the blueprint") {
    // THE HOLE THIS CLOSED (P3). A `Build` command used to be recorded and refused, because
    // `Construction::blueprintIndex` meant "an index into whatever list the caller is building
    // from" — so the sim had no way to name a blueprint the caller would recognise. One index
    // space later, it can.
    Fixture fix;

    // A builder, and something for it to build.
    rm::unitdef::UnitDef engineerDef;
    engineerDef.name = "engineer";
    engineerDef.buildRate = 10.0f;
    // The build TREE is enforced now: a builder states what it may build, in the same
    // category language the blueprints use, or the order is refused.
    engineerDef.buildableCategory = {{"TESTSTRUCTURE"}};
    const rm::UnitTypeIndex engineerType = fix.roster.addType(engineerDef);

    rm::unitdef::UnitDef mexDef;
    mexDef.name = "mex";
    mexDef.categories = {"TESTSTRUCTURE"};
    mexDef.buildCostMass = rm::test::mag(36.0f);
    mexDef.buildCostEnergy = rm::test::mag(360.0f);
    mexDef.buildTime = rm::test::mag(60.0f);
    const rm::UnitTypeIndex mexType = fix.roster.addType(mexDef);

    const UnitId engineer = fix.roster.add(engineerType, 300.0f, 300.0f, 0, 500.0f);

    const Command build{.tick = 0,
                        .player = 0,
                        .kind = CommandKind::Build,
                        .unit = engineer,
                        .targetX = rm::test::fx(320.0f),
                        .targetZ = rm::test::fx(300.0f),
                        .buildType = mexType};

    REQUIRE(fix.apply(build));
    REQUIRE(fix.building.size() == 1);

    const rm::sim::Construction& work = fix.building.front();
    CHECK(work.armyIndex == 0);
    // Cost and time from the DEFINITION, not from the command — a command says what and where,
    // and the blueprint says what it costs.
    CHECK(rm::test::asFloat(work.cost.mass) == 36.0f);
    CHECK(rm::test::asFloat(work.cost.energy) == 360.0f);
    CHECK(rm::test::asFloat(work.totalBuildTime) == 60.0f);
    // And the rate from the BUILDER, through the clock.
    CHECK(rm::test::asFloat(work.buildPerTick)
          == rm::test::asFloat(fix.roster.rate.magPerTick(10.0f)));
    // The index is the type index, which is the whole point: the caller can resolve it.
    CHECK(work.blueprintIndex == mexType);
}

TEST_CASE("a mobile builder approaches until its footprint and the target skirt reach") {
    Fixture fix;

    rm::unitdef::UnitDef engineerDef;
    engineerDef.name = "engineer";
    engineerDef.speedElmosPerSecond = 80.0f;
    engineerDef.turnRateRadiansPerSecond = 100.0f;
    engineerDef.buildRate = 10.0f;
    engineerDef.buildDistanceElmos = 40.0f;
    engineerDef.footprintSquaresX = 2;
    engineerDef.footprintSquaresZ = 4;
    engineerDef.buildableCategory = {{"TESTSTRUCTURE"}};
    const rm::UnitTypeIndex engineerType = fix.roster.addType(engineerDef);

    rm::unitdef::UnitDef structureDef;
    structureDef.name = "structure";
    structureDef.categories = {"TESTSTRUCTURE"};
    structureDef.skirtSquaresX = 3.0f;
    structureDef.skirtSquaresZ = 5.0f;
    structureDef.buildTime = rm::test::mag(60.0f);
    const rm::UnitTypeIndex structureType = fix.roster.addType(structureDef);

    const UnitId engineer = fix.roster.add(engineerType, 100.0f, 100.0f, 0, 500.0f);
    const Command build{.tick = 0,
                        .player = 0,
                        .kind = CommandKind::Build,
                        .unit = engineer,
                        .targetX = rm::test::fx(300.0f),
                        .targetZ = rm::test::fx(100.0f),
                        .buildType = structureType};

    REQUIRE(fix.apply(build));
    CHECK(fix.building.empty());
    CHECK(fix.roster.motion(engineer).moving);

    // Retail subtracts min(builder footprint) and max(target skirt) from centre distance:
    // 40 + 2*8 + 5*8 = 96 elmos. Half an elmo outside remains an approach.
    fix.roster.transform(engineer).x = rm::test::fx(203.5f);
    const std::vector<const rm::sim::PassabilityGrid*> grids(fix.roster.catalog.size(),
                                                              &fix.grid);
    CHECK(rm::sim::advanceOrders(fix.roster.store, fix.roster.catalog, fix.terrain, grids,
                                 fix.roster.rate, &fix.building)
          == 0);
    CHECK(fix.building.empty());

    // The active build starts exactly at the boundary, even though its route still says it is
    // moving toward the site's centre.
    fix.roster.transform(engineer).x = rm::test::fx(204.0f);
    CHECK(rm::sim::advanceOrders(fix.roster.store, fix.roster.catalog, fix.terrain, grids,
                                 fix.roster.rate, &fix.building)
          == 0);
    REQUIRE(fix.building.size() == 1);
    CHECK_FALSE(fix.roster.motion(engineer).moving);
}

TEST_CASE("a factory builds mobile products on its own pad, not the clicked plan") {
    Fixture fix;

    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "air_factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    factoryDef.buildableCategory = {{"AIRPRODUCT"}};
    const rm::UnitTypeIndex factoryType = fix.roster.addType(factoryDef);

    rm::unitdef::UnitDef aircraftDef;
    aircraftDef.name = "aircraft";
    aircraftDef.categories = {"AIRPRODUCT"};
    aircraftDef.motion = rm::unitdef::MotionType::Air;
    aircraftDef.speedElmosPerSecond = 10.0f;
    const rm::UnitTypeIndex aircraftType = fix.roster.addType(aircraftDef);

    const UnitId factory = fix.roster.add(factoryType, 300.0f, 300.0f, 0, 500.0f);
    const Command build{.tick = 0,
                        .player = 0,
                        .kind = CommandKind::Build,
                        .unit = factory,
                        .targetX = rm::test::fx(600.0f),
                        .targetZ = rm::test::fx(600.0f),
                        .buildType = aircraftType};

    REQUIRE(fix.apply(build));
    REQUIRE(fix.building.size() == 1);
    CHECK(fix.building[0].position[0] == rm::test::fx(300.0f));
    CHECK(fix.building[0].position[2] == rm::test::fx(300.0f));
}

TEST_CASE("a factory ignores an unplaceable plan for a land product") {
    Fixture fix;

    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "land_factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    factoryDef.buildableCategory = {{"LANDPRODUCT"}};
    const rm::UnitTypeIndex factoryType = fix.roster.addType(factoryDef);

    rm::unitdef::UnitDef tankDef;
    tankDef.name = "tank";
    tankDef.categories = {"LANDPRODUCT"};
    tankDef.speedElmosPerSecond = 10.0f;
    const rm::UnitTypeIndex tankType = fix.roster.addType(tankDef);

    const UnitId factory = fix.roster.add(factoryType, 300.0f, 300.0f, 0, 500.0f);
    const Command build{.tick = 0,
                        .player = 0,
                        .kind = CommandKind::Build,
                        .unit = factory,
                        .targetX = rm::test::fx(600.0f),  // off the 512-elmo fixture map
                        .targetZ = rm::test::fx(600.0f),
                        .buildType = tankType};

    REQUIRE(fix.apply(build));
    REQUIRE(fix.building.size() == 1);
    CHECK(fix.building[0].position[0] == rm::test::fx(300.0f));
    CHECK(fix.building[0].position[2] == rm::test::fx(300.0f));
}
TEST_CASE("the unit cap holds factory production and refuses a mobile scaffold") {
    // Retail's creation gate (`0x0074fda0`): `costTotal + CapCost > UnitCap`
    // refuses the entity. `CFactoryBuildTask` answers by retrying the create
    // every beat — the order waits — while a mobile build's scaffold has no
    // retrying task and is refused outright.
    Fixture fix;

    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "land_factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    factoryDef.buildableCategory = {{"LANDPRODUCT"}};
    const rm::UnitTypeIndex factoryType = fix.roster.addType(factoryDef);

    rm::unitdef::UnitDef tankDef;
    tankDef.name = "tank";
    tankDef.categories = {"LANDPRODUCT"};
    tankDef.speedElmosPerSecond = 10.0f;
    const rm::UnitTypeIndex tankType = fix.roster.addType(tankDef);

    const UnitId factory = fix.roster.add(factoryType, 300.0f, 300.0f, 0, 500.0f);

    // Army 0 at its cap: `mine` and the factory are both its units, one
    // `CapCost` each. `unitCostTotal` is set by hand because it is only
    // recomputed inside `tickSkirmish`, and the intake check runs first.
    fix.armies[0].unitCap = rm::sim::Fx::fromInt(2);
    fix.armies[0].unitCostTotal = rm::sim::Fx::fromInt(2);

    const Command build{.tick = 0,
                        .player = 0,
                        .kind = CommandKind::Build,
                        .unit = factory,
                        .targetX = rm::test::fx(600.0f),
                        .targetZ = rm::test::fx(600.0f),
                        .buildType = tankType};

    // Admitted — production waits rather than dropping the order — but nothing
    // materialises while the cap holds.
    REQUIRE(fix.apply(build));
    CHECK(fix.building.empty());
    fix.run(CommandLog{}, 5);
    CHECK(fix.building.empty());

    // Room again: the same order starts on the next beat.
    fix.armies[0].unitCap = rm::sim::Fx::fromInt(500);
    fix.run(CommandLog{}, 1);
    REQUIRE(fix.building.size() == 1);

    // A mobile builder's scaffold is refused outright at the cap. Army 0 now
    // counts three live units plus the rising tank's reservation.
    rm::unitdef::UnitDef engineerDef;
    engineerDef.name = "engineer";
    engineerDef.buildRate = 10.0f;
    engineerDef.buildableCategory = {{"TESTSTRUCTURE"}};
    const rm::UnitTypeIndex engineerType = fix.roster.addType(engineerDef);
    rm::unitdef::UnitDef structureDef;
    structureDef.name = "structure";
    structureDef.categories = {"TESTSTRUCTURE"};
    const rm::UnitTypeIndex structureType = fix.roster.addType(structureDef);
    const UnitId engineer = fix.roster.add(engineerType, 100.0f, 100.0f, 0, 500.0f);

    fix.armies[0].unitCap = rm::sim::Fx::fromInt(3);
    fix.armies[0].unitCostTotal = rm::sim::Fx::fromInt(3);
    const Command place{.tick = 0,
                        .player = 0,
                        .kind = CommandKind::Build,
                        .unit = engineer,
                        // In build reach, so the refusal is the cap gate itself
                        // and not the approach route an out-of-reach site takes.
                        .targetX = rm::test::fx(110.0f),
                        .targetZ = rm::test::fx(110.0f),
                        .buildType = structureType};
    CHECK_FALSE(fix.apply(place));
}


TEST_CASE("a build command refuses a blocked target footprint") {
    Fixture fix;

    rm::unitdef::UnitDef engineerDef;
    engineerDef.name = "engineer";
    engineerDef.buildRate = 10.0f;
    engineerDef.buildableCategory = {{"TESTSTRUCTURE"}};
    const rm::UnitTypeIndex engineerType = fix.roster.addType(engineerDef);

    rm::unitdef::UnitDef structureDef;
    structureDef.name = "structure";
    structureDef.categories = {"TESTSTRUCTURE"};
    structureDef.collisionRadiusElmos = 8.0f;
    const rm::UnitTypeIndex structureType = fix.roster.addType(structureDef);

    const UnitId engineer = fix.roster.add(engineerType, 300.0f, 300.0f, 0, 500.0f);
    std::fill(fix.grid.divisor.begin(), fix.grid.divisor.end(), std::uint8_t{0});

    const Command build{.tick = 0,
                        .player = 0,
                        .kind = CommandKind::Build,
                        .unit = engineer,
                        .targetX = rm::test::fx(400.0f),
                        .targetZ = rm::test::fx(400.0f),
                        .buildType = structureType};

    CHECK_FALSE(fix.apply(build));
    CHECK(fix.building.empty());
}

TEST_CASE("C-190: a blocked mobile build retries ten times before giving up") {
    // `CUnitMobileBuildTask` state 3 counts `task+0xb4` and gives up past 10 —
    // a blocked placement RETRIES, it does not die on the first refusal. The
    // order survives ten failed beats and is dropped on the eleventh.
    Fixture fix;

    rm::unitdef::UnitDef engineerDef;
    engineerDef.name = "engineer";
    engineerDef.buildRate = 10.0f;
    engineerDef.buildableCategory = {{"TESTSTRUCTURE"}};
    engineerDef.collisionRadiusElmos = 4.0f;  // a footprint, so it can block a site
    const rm::UnitTypeIndex engineerType = fix.roster.addType(engineerDef);

    rm::unitdef::UnitDef structureDef;
    structureDef.name = "structure";
    structureDef.categories = {"TESTSTRUCTURE"};
    structureDef.collisionRadiusElmos = 8.0f;
    structureDef.buildTime = rm::test::mag(60.0f);
    const rm::UnitTypeIndex structureType = fix.roster.addType(structureDef);

    const UnitId engineer = fix.roster.add(engineerType, 390.0f, 400.0f, 0, 500.0f);
    // The blocker parks on the site AFTER the order is accepted — the retry
    // path only exists for a refusal at dispatch, not at issue. The engineer
    // starts inside its 40-elmo reach, so every beat is an attempt.
    const UnitId blocker = fix.roster.add(engineerType, 400.0f, 400.0f, 0, 500.0f);
    (void)blocker;

    CommandLog log;
    // QUEUED, so the order is appended without an issue-time `startCommand` —
    // a plain order is refused outright on the blocked site and the retry
    // path, which lives in dispatch, never sees it.
    REQUIRE(log.record(logged(Command{.tick = 0,
                                      .player = 0,
                                      .kind = CommandKind::Build,
                                      .queued = true,
                                      .unit = engineer,
                                      .targetX = rm::test::fx(400.0f),
                                      .targetZ = rm::test::fx(400.0f),
                                      .buildType = structureType})));
    // Ten failed attempts and the order still stands — retail's task returns
    // 50 (a five-second retry) on each, it does not die on the first refusal.
    fix.run(log, 10);
    CHECK_FALSE(fix.roster.store.orders()[engineer.index].empty());
    CHECK(fix.building.empty());

    // The eleventh attempt is the one retail's `> 10` gives up on.
    fix.run(log, 5);
    CHECK(fix.roster.store.orders()[engineer.index].empty());
}

TEST_CASE("C-238: a gift hands the unit to an allied army with its state restored") {
    // `SimUtils.TransferUnitsOwnership` → `ChangeUnitArmy` directly: no capture
    // task, no captor, no cost. The transfer is a replacement-entity swap, so
    // the unit leaves army 0 and a same-type replacement stands under army 1
    // with its health, veterancy and fuel carried over.
    Fixture fix;
    fix.armies[1].alliance = fix.armies[0].alliance;  // allies, not enemies

    // Wound the unit and give it a kill, so the restore has something to carry.
    fix.roster.store.health()[fix.mine.index].current = rm::test::mag(250.0f);
    fix.roster.store.health()[fix.mine.index].veterancy.kills = 3;

    const CommandIssue gift{.tick = 0,
                            .source = 0,
                            .id = rm::commandId(0, 0),
                            .player = 0,
                            .kind = CommandKind::Gift,
                            .units = {fix.mine},
                            .scriptBit = 1};  // recipient army index
    REQUIRE(fix.apply(gift));

    // The old handle is dead; the replacement stands under army 1 with the
    // health record — and the veterancy inside it — intact.
    CHECK_FALSE(fix.roster.store.alive(fix.mine));
    const UnitId replacement = fix.roster.store.idAt(fix.mine.index);
    REQUIRE(replacement.generation != fix.mine.generation);
    CHECK(fix.roster.store.motion()[replacement.index].armyIndex == 1);
    CHECK(fix.roster.store.health()[replacement.index].current
          == rm::test::mag(250.0f));
    CHECK(fix.roster.store.health()[replacement.index].veterancy.kills == 3);

    // A gift to a hostile army is refused outright.
    Fixture hostile;
    const CommandIssue refused{.tick = 0,
                               .source = 0,
                               .id = rm::commandId(0, 0),
                               .player = 0,
                               .kind = CommandKind::Gift,
                               .units = {hostile.mine},
                               .scriptBit = 1};
    CHECK_FALSE(hostile.apply(refused));
    CHECK(hostile.roster.store.alive(hostile.mine));
    CHECK(hostile.roster.store.motion()[hostile.mine.index].armyIndex == 0);
}

TEST_CASE("only a builder builds") {
    // A tank founding a factory is a caller bug, and refusing it deterministically beats
    // letting it through.
    Fixture fix;
    rm::unitdef::UnitDef mexDef;
    mexDef.name = "mex";
    mexDef.categories = {"TESTSTRUCTURE"};
    mexDef.buildTime = rm::test::mag(60.0f);
    const rm::UnitTypeIndex mexType = fix.roster.addType(mexDef);

    const Command build{.tick = 0,
                        .player = 0,
                        .kind = CommandKind::Build,
                        .unit = fix.mine,  // a plain unit with no build rate
                        .targetX = rm::test::fx(400.0f),
                        .targetZ = rm::test::fx(400.0f),
                        .buildType = mexType};
    CHECK_FALSE(fix.apply(build));
    CHECK(fix.building.empty());
}

TEST_CASE("a build with nowhere to put it, or nothing to build, is refused") {
    Fixture fix;
    rm::unitdef::UnitDef engineerDef;
    engineerDef.name = "engineer";
    engineerDef.buildRate = 10.0f;
    const UnitId engineer =
        fix.roster.add(fix.roster.addType(engineerDef), 300.0f, 300.0f, 0, 500.0f);

    // A type the catalog does not know.
    const Command unknown{.tick = 0,
                          .player = 0,
                          .kind = CommandKind::Build,
                          .unit = engineer,
                          .targetX = rm::test::fx(400.0f),
                          .targetZ = rm::test::fx(400.0f),
                          .buildType = 999};
    CHECK_FALSE(fix.apply(unknown));

    // And a scene with no construction list at all — a decorative crowd. Refused rather than
    // crashing, which is what the null default is for.
    const Command noList{.tick = 0,
                         .player = 0,
                         .kind = CommandKind::Build,
                         .unit = engineer,
                         .targetX = rm::test::fx(400.0f),
                         .targetZ = rm::test::fx(400.0f),
                         .buildType = 0};
    CHECK_FALSE(rm::sim::applyCommand(noList, fix.roster.store, fix.roster.catalog, fix.players,
                                      fix.armies, fix.terrain, fix.grid, fix.roster.rate,
                                      nullptr));
    CHECK(fix.building.empty());
}

// --- The log ---------------------------------------------------------------------------

TEST_CASE("a log returns semantic issues by tick and phase") {
    CommandLog log;
    REQUIRE(log.record(logged(moveOrder(0, 0, UnitId{0, 1}, 100.0f, 100.0f))));
    REQUIRE(log.record(logged(moveOrder(5, 0, UnitId{0, 1}, 200.0f, 100.0f), 1)));
    REQUIRE(log.record(logged(moveOrder(5, 1, UnitId{1, 1}, 300.0f, 100.0f), 0)));
    REQUIRE(log.record(logged(moveOrder(5, 0, UnitId{2, 1}, 400.0f, 100.0f), 2,
                              CommandPhase::PostSpawn)));

    CHECK(log.at(0, CommandPhase::PreTick).size() == 1);
    CHECK(log.at(1, CommandPhase::PreTick).empty());
    CHECK(log.at(5, CommandPhase::PreTick).size() == 2);
    CHECK(log.at(5, CommandPhase::PostSpawn).size() == 1);
    CHECK(log.at(1000, CommandPhase::PreTick).empty());
    CHECK(log.lastTick() == 5);
    CHECK(log.at(5, CommandPhase::PreTick)[0].source == 0);
    CHECK(log.at(5, CommandPhase::PreTick)[1].source == 1);

    CHECK_FALSE(log.record(logged(moveOrder(5, 0, UnitId{0, 1}, 0.0f, 0.0f), 3)));
    CHECK_FALSE(log.record(logged(moveOrder(3, 0, UnitId{0, 1}, 0.0f, 0.0f), 3)));
}

TEST_CASE("a grouped semantic log round-trips through a strict versioned file") {
    CommandLog original;
    REQUIRE(original.record(CommandIssue{
        .tick = 7,
        .phase = CommandPhase::PreTick,
        .source = 1,
        .id = rm::commandId(1, 42),
        .player = 1,
        .kind = CommandKind::Attack,
        .queued = true,
        .units = {UnitId{3, 7}, UnitId{9, 2}},
        .targetX = rm::test::fx(-42.5f),
        .targetZ = rm::test::fx(0.125f),
        .target = UnitId{12, 4},
        .count = 9,
    }));
    REQUIRE(original.record(CommandIssue{
        .tick = 8,
        .phase = CommandPhase::PostSpawn,
        .source = 1,
        .id = rm::commandId(1, 43),
        .player = 1,
        .kind = CommandKind::Build,
        .units = {UnitId{9, 2}},
        .targetX = rm::test::fx(64.0f),
        .targetZ = rm::test::fx(64.0f),
        .buildType = 5,
    }));
    REQUIRE(original.record(CommandIssue{
        .tick = 9,
        .phase = CommandPhase::PreTick,
        .source = 1,
        .id = rm::commandId(1, 44),
        .player = 1,
        .kind = CommandKind::Stop,
        .units = {},
    }));

    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / "rm-command-log-test.txt";
    REQUIRE(rm::sim::writeCommandLog(original, path.string(), [](std::uint32_t type) {
        return type == 5 ? "/units/test build.bp" : std::string{};
    }));

    std::vector<std::string> paths;
    const std::optional<CommandLog> read = rm::sim::readCommandLog(path.string(), &paths);
    REQUIRE(read.has_value());
    CHECK(std::ranges::equal(read->all(), original.all()));
    REQUIRE(paths.size() == 3);
    CHECK(paths[0].empty());
    CHECK(paths[1] == "/units/test build.bp");
    CHECK(paths[2].empty());

    std::filesystem::remove(path);
}

TEST_CASE("the semantic reader rejects legacy, malformed, and truncated logs") {
    CHECK_FALSE(rm::sim::readCommandLog("/nonexistent/rm-command-log").has_value());

    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / "rm-command-log-bad.txt";
    {
        std::ofstream out{path};
        out << "0 0 move 1 1 100 200 0\n";
    }
    CHECK_FALSE(rm::sim::readCommandLog(path.string()).has_value());
    {
        std::ofstream out{path, std::ios::trunc};
        out << "recoil-metal semantic command log\nversion 99\nissue-count 0\n";
    }
    CHECK_FALSE(rm::sim::readCommandLog(path.string()).has_value());
    {
        std::ofstream out{path, std::ios::trunc};
        out << "recoil-metal semantic command log\nversion 1\nissue-count 2\n"
               "0 pre-tick 0 0 0 move 0 1 100 200 0 0 0 1 1 1 \"\"\n";
    }
    CHECK_FALSE(rm::sim::readCommandLog(path.string()).has_value());
    {
        std::ofstream out{path, std::ios::trunc};
        out << "recoil-metal semantic command log\nversion 1\nissue-count 1\n"
               "0 pre-tick 0 0 0 move 0 1 100 200 0 0 0 2 4 1 3 1 \"\"\n";
    }
    CHECK_FALSE(rm::sim::readCommandLog(path.string()).has_value());
    std::filesystem::remove(path);
}

TEST_CASE("factory edits replay with their own ID and the selected build ID",
          "[factory-cancel][factory-advance]") {
    CommandLog log;
    CommandIssue issue{.tick = 7, .source = 0, .id = rm::commandId(0, 18),
                       .kind = CommandKind::AdvanceFactoryBuild, .units = {UnitId{0, 1}},
                       .cancelCommandId = rm::commandId(0, 17)};
    REQUIRE(log.record(issue));
    issue.id = rm::commandId(0, 19);
    issue.kind = CommandKind::CancelFactoryBuild;
    REQUIRE(log.record(issue));
    const auto path = std::filesystem::temp_directory_path() / "rm-factory-edit-log.txt";
    REQUIRE(rm::sim::writeCommandLog(log, path.string()));
    const auto restored = rm::sim::readCommandLog(path.string());
    std::filesystem::remove(path);
    REQUIRE(restored);
    REQUIRE(restored->size() == 2);
    CHECK(restored->all()[0] == log.all()[0]);
    CHECK(restored->all()[1] == log.all()[1]);
}

TEST_CASE("only factory edits take a queue target and neither accepts a missing ID",
          "[factory-cancel][factory-advance]") {
    rm::sim::UnitStore store;
    rm::sim::CommandBuffer input;
    CommandLog log;
    for (auto kind : {CommandKind::AdvanceFactoryBuild, CommandKind::CancelFactoryBuild,
                      CommandKind::Build}) {
        CommandIssue issue{.source = 0, .kind = kind, .units = {UnitId{0, 1}}};
        if (kind == CommandKind::Build) issue.cancelCommandId = rm::commandId(0, 7);
        CHECK_FALSE(input.submit(issue, store));
        issue.id = rm::commandId(0, 8);
        CHECK_FALSE(log.record(issue));
    }
    CHECK(store.nextCommandCounter(0) == 0);
}

TEST_CASE("version two command logs remain readable after factory cancellation") {
    const auto path = std::filesystem::temp_directory_path() / "rm-v2-command-log.txt";
    {
        std::ofstream file{path};
        file << "recoil-metal semantic command log\nversion 2\nissue-count 1\n"
                "0 pre-tick 0 0 0 stop 0 1 0 0 0 0 0 1 0 1 \"\" \"\" \"\"\n";
    }
    const auto commands = rm::sim::readCommandLog(path.string());
    REQUIRE(commands);
    REQUIRE(commands->size() == 1);
    CHECK(commands->all().front().kind == CommandKind::Stop);
    CHECK(commands->all().front().cancelCommandId == rm::kInvalidCommandId);
    std::filesystem::remove(path);
}
TEST_CASE("version five and six command logs remain readable") {
    // The reader promises versions 2-6 stay readable (CommandLog.cpp's version
    // comment): a v5 dive-era log and a v6 priority-era log must both parse.
    for (const char* version : {"5", "6"}) {
        const std::string name =
            std::string{"rm-v"} + version + "-command-log.txt";
        const auto path = std::filesystem::temp_directory_path() / name;
        {
            std::ofstream file{path};
            file << "recoil-metal semantic command log\nversion " << version << "\nissue-count 1\n"
                    "0 pre-tick 0 0 0 dive 0 1 0 0 0 0 0 1 0 1 \"\" \"\" \"\" 4294967295";
            if (std::string{version} == "6") {
                file << " 0";
            }
            file << "\n";
        }
        const auto commands = rm::sim::readCommandLog(path.string());
        REQUIRE(commands);
        REQUIRE(commands->size() == 1);
        CHECK(commands->all().front().kind == CommandKind::Dive);
        std::filesystem::remove(path);
    }
}

TEST_CASE("a queued route survives file round-trip and replay") {
    CommandLog original;
    REQUIRE(original.record(logged(moveOrder(0, 0, UnitId{0, 1}, 300.0f, 200.0f))));
    Command second = moveOrder(0, 0, UnitId{0, 1}, 300.0f, 500.0f);
    second.queued = true;
    REQUIRE(original.record(logged(second, 1)));

    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / "rm-command-log-queued-route.txt";
    REQUIRE(rm::sim::writeCommandLog(original, path.string()));
    const std::optional<CommandLog> replayLog = rm::sim::readCommandLog(path.string());
    REQUIRE(replayLog.has_value());

    Fixture live;
    Fixture replay;
    live.run(original, 500);
    replay.run(*replayLog, 500);

    REQUIRE(live.roster.store.orders()[live.mine.index].empty());
    REQUIRE(replay.roster.store.orders()[replay.mine.index].empty());
    CHECK(live.roster.store.transforms()[live.mine.index].z
          == replay.roster.store.transforms()[replay.mine.index].z);
    CHECK(live.roster.store.transforms()[live.mine.index].z > rm::test::fx(450.0f));
    std::filesystem::remove(path);
}

// --- The property §7 P2.5 names --------------------------------------------------------

TEST_CASE("a human log and a script log replay through the same path") {
    // THE STATED TEST. Two logs from two sources — one standing in for a player's clicks, one
    // for a script's decisions — both applied by `applyCommand` and both producing a match
    // that a replay reproduces exactly.
    //
    // "The same path" is the claim, and it is structural rather than measured: there is one
    // `applyCommand`, so a human's order and a script's cannot diverge. What is MEASURED here
    // is the consequence: the same log twice is the same match, byte for byte, by state hash.

    // A log as a human would produce it: orders at the moments a person clicked.
    CommandLog human;
    {
        Fixture fix;
        human.record(logged(moveOrder(0, 0, fix.mine, 400.0f, 200.0f), 0));
        human.record(logged(moveOrder(30, 0, fix.mine, 400.0f, 600.0f), 1));
        human.record(logged(Command{.tick = 60,
                                    .player = 0,
                                    .kind = CommandKind::Stop,
                                    .unit = fix.mine}, 2));
    }

    // A log as a script would produce it: one decision a second, for the other army.
    CommandLog script;
    {
        Fixture fix;
        for (rm::TickIndex tick = 0; tick < 100; tick += 10) {
            script.record(logged(moveOrder(tick, 1, fix.theirs, 300.0f,
                                           300.0f + static_cast<float>(tick)),
                                 static_cast<std::uint32_t>(tick / 10)));
        }
    }

    // Both logs, concatenated in tick order — which is what a real match's log is: two sources
    // interleaved. That the two are indistinguishable once recorded IS the property.
    CommandLog both;
    {
        std::vector<CommandIssue> merged;
        merged.insert(merged.end(), human.all().begin(), human.all().end());
        merged.insert(merged.end(), script.all().begin(), script.all().end());
        std::stable_sort(merged.begin(), merged.end(),
                         [](const CommandIssue& a, const CommandIssue& b) {
                             return a.tick < b.tick;
                         });
        for (const CommandIssue& issue : merged) {
            both.record(issue);
        }
    }
    REQUIRE(both.size() == human.size() + script.size());

    // Replayed twice, in two separate sims stepped in one process — the strongest form of the
    // determinism test, and the payoff for having no sim globals (§5.4).
    const auto play = [&both]() {
        Fixture fix;
        fix.run(both, 120);
        std::vector<rm::sim::Projectile> shots;
        std::vector<rm::sim::Economy> economies(2);
        const std::vector<int> commandersEver(2, 0);
        rm::sim::Match match{.armies = fix.armies,
                             .economies = economies,
                             .projectiles = &shots,
                             .commandersEver = commandersEver};
        return rm::sim::hashMatch(fix.roster.store, match);
    };

    const rm::StateHash first = play();
    const rm::StateHash second = play();
    CHECK(first == second);

    // And the log actually did something — otherwise two frozen matches would agree about
    // nothing.
    Fixture moved;
    moved.run(both, 120);
    Fixture still;
    still.run(CommandLog{}, 120);
    CHECK(moved.roster.transform(moved.mine).z != still.roster.transform(still.mine).z);
}

TEST_CASE("a script's order and a click produce identical hashes") {
    // §7 P4.2's stated test, and the sharper half of the one above: not "two replays of one log
    // agree" but "the SOURCE of an order leaves no trace in the match".
    //
    // The two fixtures differ in exactly one way — which army has a human at the keyboard —
    // so in the first the order for army 0 comes from a human player and in the second the
    // identical order comes from a script. Everything else, including the player INDEX, is the
    // same. If the two hashes differ, something about who issued an order has leaked into the
    // world.
    //
    // This is what `feedOrders` deliberately excludes `tick` and `player` for. Those are
    // provenance, they belong in the `CommandLog`, and hashing them would make this test
    // impossible to state rather than merely make it fail.
    const auto playAs = [](int humanArmy) {
        Fixture fix;
        fix.players = rm::sim::onePlayerPerArmy(2, humanArmy);

        CommandLog log;
        log.record(logged(moveOrder(0, 0, fix.mine, 400.0f, 200.0f), 0));
        log.record(logged(moveOrder(30, 0, fix.mine, 400.0f, 600.0f), 1));
        fix.run(log, 120);

        std::vector<rm::sim::Projectile> shots;
        std::vector<rm::sim::Economy> economies(2);
        const std::vector<int> commandersEver(2, 0);
        rm::sim::Match match{.armies = fix.armies,
                             .economies = economies,
                             .projectiles = &shots,
                             .commandersEver = commandersEver};
        return rm::sim::hashMatch(fix.roster.store, match);
    };

    // Army 0 driven by a human, then by a script. Same orders, same result.
    CHECK(playAs(0) == playAs(1));

    // And the orders are not being silently refused in one of the two — a match where nothing
    // happened would agree with another where nothing happened.
    Fixture human;
    human.players = rm::sim::onePlayerPerArmy(2, 0);
    CommandLog log;
    log.record(logged(moveOrder(0, 0, human.mine, 400.0f, 200.0f)));
    human.run(log, 120);
    Fixture idle;
    idle.run(CommandLog{}, 120);
    CHECK(human.roster.transform(human.mine).x != idle.roster.transform(idle.mine).x);
}

TEST_CASE("an upgrade builds where the builder stands and remembers who it replaces") {
    // Moho's tech path: a T2 factory is the T1 factory BECOMING one, declared by the
    // blueprint's General.UpgradesTo. Same Build command; the sim recognises the pair and
    // pins the work to the builder's own position, whatever the order said — a factory does
    // not upgrade into a field — and records the unit to replace at completion.
    Fixture fix;

    rm::unitdef::UnitDef t1Def;
    t1Def.name = "FACT1";
    t1Def.buildRate = 20.0f;
    t1Def.buildableCategory = {{"BUILTBYT1"}};
    t1Def.upgradesTo = "FACT2";
    const rm::UnitTypeIndex t1Type = fix.roster.addType(t1Def);

    rm::unitdef::UnitDef t2Def;
    t2Def.name = "FACT2";
    t2Def.categories = {"BUILTBYT1"};
    t2Def.buildTime = rm::test::mag(60.0f);
    const rm::UnitTypeIndex t2Type = fix.roster.addType(t2Def);

    const UnitId factory = fix.roster.add(t1Type, 300.0f, 300.0f, 0, 500.0f);

    // The order names a point far away; the upgrade ignores it.
    const Command upgrade{.tick = 0,
                          .player = 0,
                          .kind = CommandKind::Build,
                          .unit = factory,
                          .targetX = rm::test::fx(700.0f),
                          .targetZ = rm::test::fx(700.0f),
                          .buildType = t2Type};
    REQUIRE(fix.apply(upgrade));
    REQUIRE(fix.building.size() == 1);

    const rm::sim::Construction& work = fix.building.front();
    CHECK(work.isUpgrade());
    CHECK(work.upgradeOf == factory);
    CHECK(rm::test::asFloat(work.position[0]) == 300.0f);
    CHECK(rm::test::asFloat(work.position[2]) == 300.0f);

    // An ordinary build by the same factory type is NOT an upgrade: the target has to be
    // what the blueprint says the builder becomes, not merely something it may build.
    rm::unitdef::UnitDef tankDef;
    tankDef.name = "TANK1";
    tankDef.categories = {"BUILTBYT1"};
    tankDef.motion = rm::unitdef::MotionType::Land;
    tankDef.speedElmosPerSecond = 30.0f;
    tankDef.buildTime = rm::test::mag(10.0f);
    const rm::UnitTypeIndex tankType = fix.roster.addType(tankDef);
    const UnitId secondFactory = fix.roster.add(t1Type, 500.0f, 500.0f, 0, 500.0f);
    const Command train{.tick = 0,
                        .player = 0,
                        .kind = CommandKind::Build,
                        .unit = secondFactory,
                        .targetX = rm::test::fx(500.0f),
                        .targetZ = rm::test::fx(500.0f),
                        .buildType = tankType};
    REQUIRE(fix.apply(train));
    CHECK_FALSE(fix.building.back().isUpgrade());
}

TEST_CASE("a build order names a place on the map, and the ground decides the height") {
    // THE `y` IS ALWAYS ZERO. `spawnUnit` overwrites whatever height a construction carries with
    // `terrain.heightAt(x, z)`, so a height stored here is never read — it is derived data that
    // reaches only the state hash, where it makes two runs of one match look different for a
    // reason no player can observe.
    //
    // This is not hypothetical tidiness. The app's build path carried a mass marker's own `y`
    // through, and routing builds onto `applyCommand` zeroed it — which is exactly why that
    // change moved the golden at the first EXTRACTOR (whose site is a marker) and at neither the
    // power generator nor the factory (whose sites are computed with a zero `y` already).
    Fixture fix;

    rm::unitdef::UnitDef engineerDef;
    engineerDef.name = "engineer";
    engineerDef.buildRate = 10.0f;
    // The build TREE is enforced now: a builder states what it may build, in the same
    // category language the blueprints use, or the order is refused.
    engineerDef.buildableCategory = {{"TESTSTRUCTURE"}};
    const rm::UnitTypeIndex engineerType = fix.roster.addType(engineerDef);

    rm::unitdef::UnitDef mexDef;
    mexDef.name = "mex";
    mexDef.categories = {"TESTSTRUCTURE"};
    mexDef.buildTime = rm::test::mag(60.0f);
    const rm::UnitTypeIndex mexType = fix.roster.addType(mexDef);

    const UnitId engineer = fix.roster.add(engineerType, 300.0f, 300.0f, 0, 500.0f);
    REQUIRE(fix.apply(moveOrder(0, 0, engineer, 600.0f, 300.0f)));
    fix.run(CommandLog{}, 2);
    REQUIRE(fix.roster.motion(engineer).moving);

    REQUIRE(fix.apply(Command{.tick = 0,
                              .player = 0,
                              .kind = CommandKind::Build,
                              .unit = engineer,
                              .targetX = rm::test::fx(320.0f),
                              .targetZ = rm::test::fx(300.0f),
                              .buildType = mexType}));
    REQUIRE(fix.building.size() == 1);

    const rm::sim::Construction& work = fix.building.front();
    CHECK(rm::test::asFloat(work.position[0]) == 320.0f);
    CHECK(work.position[1] == rm::sim::Fx{});
    CHECK(rm::test::asFloat(work.position[2]) == 300.0f);
}

TEST_CASE("a build occupies its builder and a re-task orphans the scaffold") {
    Fixture fix;

    rm::unitdef::UnitDef engineerDef;
    engineerDef.name = "engineer";
    engineerDef.buildRate = 10.0f;
    // The build TREE is enforced now: a builder states what it may build, in the same
    // category language the blueprints use, or the order is refused.
    engineerDef.buildableCategory = {{"TESTSTRUCTURE"}};
    const rm::UnitTypeIndex engineerType = fix.roster.addType(engineerDef);

    rm::unitdef::UnitDef mexDef;
    mexDef.name = "mex";
    mexDef.categories = {"TESTSTRUCTURE"};
    mexDef.buildTime = rm::test::mag(60.0f);
    const rm::UnitTypeIndex mexType = fix.roster.addType(mexDef);

    const UnitId engineer = fix.roster.add(engineerType, 300.0f, 300.0f, 0, 500.0f);

    REQUIRE(fix.apply(Command{.tick = 0,
                              .player = 0,
                              .kind = CommandKind::Build,
                              .unit = engineer,
                              .targetX = rm::test::fx(320.0f),
                               .targetZ = rm::test::fx(300.0f),
                               .buildType = mexType}));

    CHECK_FALSE(fix.roster.motion(engineer).moving);
    CHECK(fix.roster.motion(engineer).path.empty());
    CHECK_FALSE(fix.roster.store.orders()[engineer.index].empty());
    // A second structure order re-tasks the engineer rather than being refused: the first
    // scaffold stays on the map as a paused orphan any builder can resume, while the new
    // work takes the builder and its own row.
    REQUIRE(fix.apply(Command{.tick = 1,
                              .player = 0,
                              .kind = CommandKind::Build,
                              .unit = engineer,
                              .targetX = rm::test::fx(280.0f),
                              .targetZ = rm::test::fx(300.0f),
                              .buildType = mexType}));
    REQUIRE(fix.building.size() == 2);
    CHECK(fix.building[0].paused);
    CHECK_FALSE(fix.building[1].paused);

    Command queued{.tick = 1,
                   .player = 0,
                   .kind = CommandKind::Build,
                   .queued = true,
                   .unit = engineer,
                   .targetX = rm::test::fx(300.0f),
                   .targetZ = rm::test::fx(320.0f),
                   .buildType = mexType};
    REQUIRE(fix.apply(queued));
    CHECK(fix.roster.store.orders()[engineer.index].size() == 2);
    CHECK(fix.building.size() == 2);

    fix.run(CommandLog{}, 60);
    CHECK(fix.building[1].finished());
    CHECK_FALSE(fix.building[0].finished());
    CHECK(fix.building[0].paused);
    CHECK(fix.roster.store.orders()[engineer.index].size() == 1);
    fix.run(CommandLog{}, 1);
    REQUIRE(fix.building.size() == 3);
    CHECK_FALSE(fix.building[2].finished());
}

TEST_CASE("a structure build refuses live occupancy and only unfinished work") {
    Fixture fix;

    rm::unitdef::UnitDef engineerDef;
    engineerDef.name = "engineer";
    engineerDef.buildRate = 10.0f;
    engineerDef.buildableCategory = {{"TESTSTRUCTURE"}};
    const rm::UnitTypeIndex engineerType = fix.roster.addType(engineerDef);

    rm::unitdef::UnitDef structureDef;
    structureDef.name = "structure";
    structureDef.categories = {"TESTSTRUCTURE"};
    structureDef.collisionRadiusElmos = 10.0f;
    structureDef.buildTime = rm::test::mag(60.0f);
    const rm::UnitTypeIndex structureType = fix.roster.addType(structureDef);

    const UnitId firstBuilder = fix.roster.add(engineerType, 300.0f, 300.0f, 0, 500.0f);
    const UnitId secondBuilder = fix.roster.add(engineerType, 320.0f, 300.0f, 0, 500.0f);
    const UnitId blocker = fix.roster.add(engineerType, 340.0f, 300.0f, 0, 500.0f);
    const auto build = [&](UnitId builder, float x, float z) {
        return fix.apply(Command{.tick = 0,
                                 .player = 0,
                                 .kind = CommandKind::Build,
                                 .unit = builder,
                                 .targetX = rm::test::fx(x),
                                 .targetZ = rm::test::fx(z),
                                 .buildType = structureType});
    };

    CHECK_FALSE(build(firstBuilder, 300.0f, 300.0f));  // the builder itself occupies the site
    CHECK_FALSE(build(firstBuilder, 340.0f, 300.0f));
    fix.roster.store.kill(blocker);
    REQUIRE(build(firstBuilder, 340.0f, 300.0f));
    CHECK_FALSE(build(secondBuilder, 345.0f, 300.0f));
    CHECK(fix.building.size() == 1);

    // Finished entries remain as history but no longer occupy ground. The spawned structure
    // would normally become the live blocker; this fixture deliberately has not spawned it.
    fix.building[0].buildTimeRemaining = rm::sim::Mag{};
    REQUIRE(build(secondBuilder, 340.0f, 300.0f));
    CHECK(fix.building.size() == 2);
}

TEST_CASE("an attack with a target is a pursuit: chase, hold in range, finish on the kill") {
    Fixture fixture;

    // An armed, mobile attacker type. The fixture's default is toothless, and a unit with no
    // firing weapon deliberately does not chase — for it an attack is the plain walk it was.
    rm::unitdef::UnitDef armed;
    armed.name = "test_gunner";
    armed.speedElmosPerSecond = 40.0f;
    armed.motion = rm::unitdef::MotionType::Land;
    rm::unitdef::Weapon gun;
    gun.label = "gun";
    gun.damage = rm::sim::magFromFloat(10.0f);
    gun.maxRange = rm::test::fx(100.0f);
    gun.rateOfFire = 1.0f;
    armed.weapons.push_back(gun);
    const rm::UnitTypeIndex type = fixture.roster.addType(armed);
    const UnitId hunter = fixture.roster.add(type, 200.0f, 200.0f, 0, 500.0f);
    const UnitId prey = fixture.theirs;  // at 600, 600 — far outside the 100-elmo reach

    CommandLog log;
    Command attack = moveOrder(0, 0, hunter, 600.0f, 600.0f);
    attack.kind = CommandKind::Attack;
    attack.target = prey;
    log.record(logged(attack));

    // The hunter closes. After a while it is nearer the prey than it started, and once the
    // gap is inside the weapon's reach it HOLDS rather than walking to the prey's feet.
    fixture.run(log, 200);
    const auto gapNow = [&] {
        const rm::sim::Transform& a = fixture.roster.store.transforms()[hunter.index];
        const rm::sim::Transform& b = fixture.roster.store.transforms()[prey.index];
        return rm::sim::groundDistanceElmos({a.x, a.y, a.z}, {b.x, b.y, b.z});
    };
    CHECK(gapNow() <= rm::test::fx(100.0f));
    CHECK_FALSE(fixture.roster.store.orders()[hunter.index].empty());

    // The prey breaks away; the chase re-routes without a fresh order.
    {
        rm::sim::Transform& b = fixture.roster.store.transforms()[prey.index];
        b.x = rm::test::fx(900.0f);
        b.z = rm::test::fx(200.0f);
        fixture.roster.reindex();
    }
    const CommandLog quiet;
    fixture.run(quiet, 300);
    CHECK(gapNow() <= rm::test::fx(100.0f));

    // The kill completes the order: the queue empties on its own.
    fixture.roster.store.health()[prey.index].current = rm::sim::Mag{};
    fixture.run(quiet, 10);
    CHECK(fixture.roster.store.orders()[hunter.index].empty());
}

TEST_CASE("a projectile-only defence weapon cannot accept a unit attack order") {
    Fixture fixture;
    rm::unitdef::UnitDef pointDefence;
    pointDefence.name = "test_point_defence";
    pointDefence.motion = rm::unitdef::MotionType::Land;
    rm::unitdef::Weapon interceptor;
    interceptor.label = "interceptor";
    interceptor.damage = rm::sim::magFromFloat(10.0f);
    interceptor.maxRange = rm::test::fx(300.0f);
    interceptor.rateOfFire = 1.0f;
    interceptor.targetsProjectiles = true;
    pointDefence.weapons.push_back(interceptor);
    const UnitId defender =
        fixture.roster.add(fixture.roster.addType(pointDefence), 200.0f, 200.0f, 0, 500.0f);

    Command attack = moveOrder(0, 0, defender, 600.0f, 600.0f);
    attack.kind = CommandKind::Attack;
    attack.target = fixture.theirs;
    CHECK_FALSE(fixture.apply(attack));
}

TEST_CASE("a short-range pursuit closes inside the target's path cell") {
    Fixture fixture;

    rm::unitdef::UnitDef armed;
    armed.name = "test_short_range_gunner";
    armed.speedElmosPerSecond = 40.0f;
    armed.motion = rm::unitdef::MotionType::Land;
    rm::unitdef::Weapon gun;
    gun.label = "short gun";
    gun.damage = rm::sim::magFromFloat(1.0f);
    gun.maxRange = rm::test::fx(12.0f);
    gun.rateOfFire = 1.0f;
    armed.weapons.push_back(gun);
    const UnitId hunter =
        fixture.roster.add(fixture.roster.addType(armed), 200.0f, 200.0f, 0, 500.0f);
    const UnitId prey = fixture.theirs;
    fixture.roster.transform(prey).x = rm::test::fx(630.0f);
    fixture.roster.transform(prey).z = rm::test::fx(630.0f);
    fixture.roster.reindex();

    Command attack = moveOrder(0, 0, hunter, 630.0f, 630.0f);
    attack.kind = CommandKind::Attack;
    attack.target = prey;
    CommandLog log;
    log.record(logged(attack));
    fixture.run(log, 300);

    CHECK(rm::sim::groundDistanceElmos(rm::sim::positionOf(fixture.roster.transform(hunter)),
                                       rm::sim::positionOf(fixture.roster.transform(prey)))
          <= gun.maxRange);
    CHECK_FALSE(fixture.roster.motion(hunter).moving);
}

TEST_CASE("an explicit attack fires at its ordered target, not the automatic nearest target") {
    Fixture fixture;

    rm::unitdef::UnitDef turret;
    turret.name = "test_turreted_beam";
    rm::unitdef::Weapon beam;
    beam.label = "beam";
    beam.role = rm::unitdef::WeaponRole::DirectFire;
    beam.targetPriorities = {{"LAND"}};
    beam.damage = rm::sim::magFromFloat(10.0f);
    beam.maxRange = rm::test::fx(200.0f);
    beam.rateOfFire = static_cast<float>(fixture.roster.rate.ticksPerSecond());
    beam.beam = true;
    beam.turreted = true;
    turret.weapons.push_back(beam);
    const UnitId attacker =
        fixture.roster.add(fixture.roster.addType(turret), 200.0f, 200.0f, 0, 500.0f);
    const UnitId decoy = fixture.roster.add(fixture.roster.store.typeAt(fixture.theirs.index),
                                            250.0f, 200.0f, 1, 500.0f);
    const UnitId target = fixture.theirs;
    fixture.roster.transform(target).x = rm::test::fx(350.0f);
    fixture.roster.transform(target).z = rm::test::fx(200.0f);
    fixture.roster.reindex();

    const rm::sim::Mag targetHealth = fixture.roster.store.health()[target.index].current;
    const rm::sim::Mag decoyHealth = fixture.roster.store.health()[decoy.index].current;

    // Without an order, automatic acquisition selects the nearer eligible enemy.
    fixture.run(CommandLog{}, 1);
    CHECK(fixture.roster.store.health()[decoy.index].current < decoyHealth);
    CHECK(fixture.roster.store.health()[target.index].current == targetHealth);

    Command attack = moveOrder(fixture.nextTick, 0, attacker, 350.0f, 200.0f);
    attack.kind = CommandKind::Attack;
    attack.target = target;
    CommandLog log;
    REQUIRE(log.record(logged(attack)));

    const rm::sim::Mag decoyHealthAfterAutomatic =
        fixture.roster.store.health()[decoy.index].current;
    fixture.run(log, 1);

    CHECK(fixture.roster.store.health()[target.index].current < targetHealth);
    CHECK(fixture.roster.store.health()[decoy.index].current == decoyHealthAfterAutomatic);
}

TEST_CASE("an explicit attack cannot fire after its target is no longer seen") {
    Fixture fixture;

    rm::unitdef::UnitDef turret;
    turret.name = "test_turreted_beam";
    rm::unitdef::Weapon beam;
    beam.label = "beam";
    beam.role = rm::unitdef::WeaponRole::DirectFire;
    beam.damage = rm::sim::magFromFloat(10.0f);
    beam.maxRange = rm::test::fx(200.0f);
    beam.rateOfFire = static_cast<float>(fixture.roster.rate.ticksPerSecond());
    beam.beam = true;
    beam.turreted = true;
    turret.weapons.push_back(beam);
    const UnitId attacker =
        fixture.roster.add(fixture.roster.addType(turret), 200.0f, 200.0f, 0, 500.0f);

    rm::unitdef::UnitDef targetDef;
    targetDef.name = "test_target";
    const rm::UnitTypeIndex targetType = fixture.roster.addType(targetDef);
    const UnitId target = fixture.roster.add(targetType, 300.0f, 200.0f, 1, 500.0f);

    rm::unitdef::UnitDef spotterDef;
    spotterDef.name = "test_spotter";
    spotterDef.visionRadiusElmos = 200.0f;
    const UnitId spotter = fixture.roster.add(fixture.roster.addType(spotterDef), 200.0f,
                                              220.0f, 0, 500.0f);

    rm::sim::Intel intel;
    const rm::sim::Fx mapWidth =
        rm::sim::Fx::fromInt(fixture.field.squaresX * rm::kSquareSize);
    const rm::sim::Fx mapDepth =
        rm::sim::Fx::fromInt(fixture.field.squaresZ * rm::kSquareSize);
    intel.configure(2, mapWidth, mapDepth, rm::sim::VisionStyle::ForgedAlliance);

    Command attack = moveOrder(0, 0, attacker, 300.0f, 200.0f);
    attack.kind = CommandKind::Attack;
    attack.target = target;
    CommandLog log;
    REQUIRE(log.record(logged(attack)));
    fixture.run(log, 1, &intel);
    const rm::sim::Mag visibleHealth = fixture.roster.store.health()[target.index].current;
    REQUIRE(visibleHealth < rm::sim::magFromFloat(500.0f));

    fixture.roster.store.health()[spotter.index].current = rm::sim::Mag{};
    // Intel updates before the dead unit is retired, so this tick spends the spotter's final
    // sight and retires it. The next tick must reach the forced-target Seen gate without it.
    fixture.run(CommandLog{}, 1, &intel);
    const rm::sim::Mag retiredSpotterHealth = fixture.roster.store.health()[target.index].current;
    fixture.run(CommandLog{}, 1, &intel);

    CHECK(fixture.roster.store.health()[target.index].current == retiredSpotterHealth);
}
