// A unit's order list: queueing, replacing, cancelling, and finishing.
//
// TWO LAYERS, tested separately on purpose. `CommandQueue` is pure — no world, no store — so
// the cancel rules can be pinned exactly, which matters because they are Recoil's semantics
// copied rather than invented and "what feels right" is not a specification. Then the wiring:
// three queued moves actually run in order through the tick, which is §7 P4.1's stated test and
// the only thing that can catch the queue being right and unused.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "core/sim/CommandInternal.hpp"
#include "core/sim/CommandQueue.hpp"
#include "core/sim/Intel.hpp"
#include "core/scene/OrderTimes.hpp"
#include "core/sim/Pathfinding.hpp"
#include "core/sim/Skirmish.hpp"
#include "core/sim/StateHash.hpp"

#include "support/TestRoster.hpp"

#include <array>
#include <cstdio>
#include <vector>

using rm::sim::Command;
using rm::sim::CommandIssue;
using rm::sim::CommandKind;
using rm::sim::CommandQueue;
using rm::sim::UnitId;
using Result = rm::sim::CommandQueue::Result;

namespace {

[[nodiscard]] Command moveTo(float x, float z, UnitId unit = UnitId{}, bool queued = false) {
    return Command{.kind = CommandKind::Move,
                    .queued = queued,
                    .unit = unit,
                   .targetX = rm::sim::fxFromFloat(x),
                   .targetZ = rm::sim::fxFromFloat(z)};
}

} // namespace


// --- The queue itself ------------------------------------------------------------------

TEST_CASE("a plain order replaces everything") {
    CommandQueue queue;
    CHECK(queue.give(moveTo(100, 0), true) == Result::Appended);
    CHECK(queue.give(moveTo(200, 0), true) == Result::Appended);
    REQUIRE(queue.size() == 2);

    // Recoil clears the whole queue before appending an unshifted order
    // (`CommandAI.cpp:998-1011`), which is why a right-click makes a unit forget its route.
    CHECK(queue.give(moveTo(300, 0), false) == Result::Replaced);
    REQUIRE(queue.size() == 1);
    REQUIRE(queue.current() != nullptr);
    CHECK(queue.current()->asCommand() == moveTo(300, 0));
}

TEST_CASE("queue clear notifies before reverse removal and inserts the replacement last") {
    struct Seen {
        rm::sim::CommandQueueStatus status;
        rm::CommandId id;
        std::size_t queueSize;
    };
    CommandQueue queue;
    std::vector<Seen> seen;
    queue.setObserver([&seen](const rm::sim::CommandQueueChange& change,
                              const CommandQueue& observed) {
        seen.push_back(Seen{change.status, change.id, observed.size()});
    });
    const auto entry = [](std::uint32_t counter, float x) {
        const auto payload = std::make_shared<const rm::sim::SharedCommand>(
            rm::sim::SharedCommand{
                .source = 0,
                .id = rm::commandId(0, counter),
                .kind = CommandKind::Move,
                .targetX = rm::sim::fxFromFloat(x),
                .originalCount = 1,
                .remainingCount = 1,
            });
        return rm::sim::QueuedCommand{UnitId{0, 1}, payload};
    };
    queue.append(entry(0, 100.0f));
    queue.append(entry(1, 200.0f));
    queue.append(entry(2, 300.0f));
    queue.markCurrentActive();
    seen.clear();

    CHECK(queue.give(entry(3, 400.0f), false) == Result::Replaced);
    REQUIRE(seen.size() == 6);
    CHECK(seen[0].status == rm::sim::CommandQueueStatus::Cleared);
    CHECK(seen[0].queueSize == 3);
    CHECK(seen[1].status == rm::sim::CommandQueueStatus::Removed);
    CHECK(seen[1].id == rm::commandId(0, 2));
    CHECK(seen[2].status == rm::sim::CommandQueueStatus::Removed);
    CHECK(seen[2].id == rm::commandId(0, 1));
    CHECK(seen[3].status == rm::sim::CommandQueueStatus::Aborted);
    CHECK(seen[3].id == rm::commandId(0, 0));
    CHECK(seen[3].queueSize == 1);
    CHECK(seen[4].status == rm::sim::CommandQueueStatus::Removed);
    CHECK(seen[4].id == rm::commandId(0, 0));
    CHECK(seen[4].queueSize == 0);
    CHECK(seen[5].status == rm::sim::CommandQueueStatus::Inserted);
    CHECK(seen[5].id == rm::commandId(0, 3));
    CHECK(seen[5].queueSize == 1);
}

TEST_CASE("only removing the queue head emits aborted") {
    CommandQueue queue;
    std::vector<rm::sim::CommandQueueStatus> statuses;
    queue.setObserver([&statuses](const rm::sim::CommandQueueChange& change,
                                  const CommandQueue&) {
        statuses.push_back(change.status);
    });
    (void)queue.give(moveTo(100, 0), false);
    (void)queue.give(moveTo(200, 0), true);
    statuses.clear();

    CHECK(queue.give(moveTo(200, 0), true) == Result::Cancelled);
    CHECK(statuses == std::vector{rm::sim::CommandQueueStatus::Removed});
    statuses.clear();
    CHECK(queue.give(moveTo(100, 0), true) == Result::CancelledCurrent);
    CHECK(statuses == std::vector{rm::sim::CommandQueueStatus::Aborted,
                                  rm::sim::CommandQueueStatus::Removed});
}

TEST_CASE("exact rotation moves only the named shared command and keeps the active head") {
    const auto payload = [](std::uint32_t counter) {
        return std::make_shared<const rm::sim::SharedCommand>(rm::sim::SharedCommand{
            .source = 0,
            .id = rm::commandId(0, counter),
            .kind = CommandKind::Build,
            .buildType = 7,
            .creationSerial = counter,
            .originalCount = 1,
            .remainingCount = 1,
        });
    };
    const auto first = payload(1);
    const auto selected = payload(2);
    const auto equalNeighbor = payload(3);
    CommandQueue queue;
    queue.append(rm::sim::QueuedCommand{UnitId{0, 1}, first});
    queue.append(rm::sim::QueuedCommand{UnitId{0, 1}, selected});
    queue.append(rm::sim::QueuedCommand{UnitId{0, 1}, equalNeighbor});
    queue.markCurrentActive();

    REQUIRE(queue.cycleExact(selected.get()) == 1);
    REQUIRE(queue.entries().size() == 3);
    CHECK(queue.entries()[0].payload().id == first->id);
    CHECK(queue.entries()[1].payload().id == equalNeighbor->id);
    CHECK(queue.entries()[2].payload().id == selected->id);
    REQUIRE(queue.active() != nullptr);
    CHECK(queue.active()->payload().id == first->id);
}

TEST_CASE("a shift-order appends behind what is already there") {
    CommandQueue queue;
    CHECK(queue.give(moveTo(100, 0), false) == Result::Replaced);
    CHECK(queue.give(moveTo(200, 0), true) == Result::Appended);
    CHECK(queue.give(moveTo(300, 0), true) == Result::Appended);

    // Order preserved, current first.
    const std::vector<Command> all = queue.all();
    REQUIRE(all.size() == 3);
    CHECK(all[0] == moveTo(100, 0));
    CHECK(all[1] == moveTo(200, 0));
    CHECK(all[2] == moveTo(300, 0));
}

TEST_CASE("shift-clicking a queued waypoint takes it away again") {
    // The behaviour players feel in their hands, and the reason this file is not a bare
    // `std::deque`: Recoil's `GetCancelQueued` (`CommandAI.cpp:1312`) makes a matching
    // shift-order a REMOVAL rather than a second copy.
    CommandQueue queue;
    (void)queue.give(moveTo(100, 0), false);
    (void)queue.give(moveTo(200, 0), true);
    (void)queue.give(moveTo(300, 0), true);

    CHECK(queue.give(moveTo(200, 0), true) == Result::Cancelled);
    const std::vector<Command> all = queue.all();
    REQUIRE(all.size() == 2);
    CHECK(all[0] == moveTo(100, 0));
    CHECK(all[1] == moveTo(300, 0));  // the rest of the route closes up behind it
}

TEST_CASE("cancelling the order in progress says so") {
    // Distinguished from an ordinary cancel because the caller has to interrupt the unit as
    // well as forget the order — Recoil pushes a stop to the front for exactly this
    // (`CommandAI.cpp:1044-1049`).
    CommandQueue queue;
    (void)queue.give(moveTo(100, 0), false);
    (void)queue.give(moveTo(200, 0), true);

    CHECK(queue.give(moveTo(100, 0), true) == Result::CancelledCurrent);
    REQUIRE(queue.size() == 1);
    CHECK(queue.current()->asCommand() == moveTo(200, 0));
}

TEST_CASE("a queue cannot come to hold two orders for the same place") {
    // The cancel rule has a consequence worth pinning, and it is also why Recoil's "only delete
    // one non-build order" (`CommandAI.cpp:1400`) is not directly observable here: `give` is
    // the only way into the queue, and it cancels a match rather than adding one. So a
    // duplicate can never accumulate, and "remove one" and "remove all" are the same act.
    //
    // Recoil's rule is kept anyway, because the moment something that is not a player click
    // can enqueue — a patrol that crosses itself, an internal order, a formation move — the
    // two stop being the same act, and that is a bad time to discover the loop was unbounded.
    CommandQueue queue;
    (void)queue.give(moveTo(100, 0), false);
    (void)queue.give(moveTo(200, 0), true);

    // Trying to add the head again removes it instead.
    CHECK(queue.give(moveTo(100, 0), true) == Result::CancelledCurrent);
    REQUIRE(queue.size() == 1);
    CHECK(queue.current()->asCommand() == moveTo(200, 0));

    // And once more: still no duplicate, and now nothing left.
    CHECK(queue.give(moveTo(200, 0), true) == Result::CancelledCurrent);
    CHECK(queue.empty());
}

TEST_CASE("near enough counts as the same order") {
    // `kCancelDistance` is Recoil's `COMMAND_CANCEL_DIST = 17` elmos, which is about one unit's
    // own width — the FA corpus's median `SizeX` is 2.3 ogrids, 18.4 elmos. A player clicking
    // twice within a unit's width meant one place.
    CommandQueue queue;
    (void)queue.give(moveTo(100, 100), false);

    CHECK(queue.give(moveTo(110, 100), true) == Result::CancelledCurrent);  // 10 elmos away
    CHECK(queue.empty());

    (void)queue.give(moveTo(100, 100), false);
    CHECK(queue.give(moveTo(100, 130), true) == Result::Appended);  // 30 elmos: a real waypoint
    CHECK(queue.size() == 2);
}

TEST_CASE("different kinds of order at the same place are both kept") {
    CommandQueue queue;
    (void)queue.give(moveTo(100, 0), false);

    Command attack = moveTo(100, 0);
    attack.kind = CommandKind::Attack;
    CHECK(queue.give(attack, true) == Result::Appended);
    CHECK(queue.size() == 2);
}

TEST_CASE("two different buildings on the same spot are a plan, not a duplicate") {
    // Stricter than Recoil, which compares footprints only. Two different structures queued at
    // one place is a sequence a player might mean; the same structure twice is a slip.
    CommandQueue queue;
    Command first{.kind = CommandKind::Build, .buildType = 3};
    Command second{.kind = CommandKind::Build, .buildType = 7};

    (void)queue.give(first, false);
    CHECK(queue.give(second, true) == Result::Appended);
    CHECK(queue.give(first, true) == Result::CancelledCurrent);
}

TEST_CASE("queued structures use footprint cancellation instead of waypoint radius", "[construction][queue]") {
    rm::unitdef::UnitDef def;
    def.footprintSquaresX=2;
    def.footprintSquaresZ=4;
    rm::sim::UnitCatalog catalog;
    const auto type=catalog.add(&def);
    const auto entry = [type](int x,int z) {
        return rm::sim::QueuedCommand{UnitId{0,1},
            std::make_shared<const rm::sim::SharedCommand>(rm::sim::SharedCommand{
                .kind=CommandKind::Build,.targetX=rm::sim::Fx::fromInt(x),
                .targetZ=rm::sim::Fx::fromInt(z),.buildType=type})};
    };
    CommandQueue queue;
    REQUIRE(queue.give(entry(100,100),false,&catalog)==Result::Replaced);
    CHECK(queue.give(entry(116,100),true,&catalog)==Result::Appended);
    CHECK(queue.size()==2);
    // Same center, and either inclusive half-footprint boundary, remain duplicates.
    CHECK(queue.give(entry(116,100),true,&catalog)==Result::Cancelled);
    CHECK(queue.give(entry(108,116),true,&catalog)==Result::CancelledCurrent);
    CHECK(queue.empty());
    (void)queue.give(entry(100,100),false,&catalog);
    CHECK(queue.give(entry(100,117),true,&catalog)==Result::Appended);
}

TEST_CASE("a stop never cancels another stop") {
    // Recoil's predicate needs one or three parameters and a stop has none, so it reaches this
    // answer structurally. It is also the right one: stopping twice is not a request to
    // un-stop.
    const Command stop{.kind = CommandKind::Stop};
    CHECK_FALSE(rm::sim::sameOrder(stop, stop));
}

TEST_CASE("finishing drops the head and hands over the next") {
    CommandQueue queue;
    (void)queue.give(moveTo(100, 0), false);
    (void)queue.give(moveTo(200, 0), true);

    const rm::sim::QueuedCommand* next = queue.finish();
    REQUIRE(next != nullptr);
    CHECK(next->asCommand() == moveTo(200, 0));
    CHECK(queue.finish() == nullptr);  // and the queue is empty
    CHECK(queue.empty());
    CHECK(queue.finish() == nullptr);  // finishing an empty queue is not an error
}

// --- The wiring: does a queued route actually run? -------------------------------------

namespace {

/// A flat, wholly walkable map — so a route is a straight line and this is a test about the
/// queue rather than about pathfinding.
[[nodiscard]] rm::HeightField flatField() {
    rm::HeightField field;
    field.squaresX = 64;
    field.squaresZ = 64;
    field.baseHeight = 0.0f;
    field.heightScale = 1.0f;
    field.raw.assign(field.sampleCount(), std::uint16_t{0});
    return field;
}

[[nodiscard]] rm::unitdef::UnitDef walkerDef() {
    rm::unitdef::UnitDef def;
    def.name = "test_walker";
    def.categories = {"LAND"};
    def.speedElmosPerSecond = 200.0f;  // fast, so the waypoints are reached in few ticks
    def.turnRateRadiansPerSecond = 100.0f;
    return def;
}

[[nodiscard]] rm::unitdef::UnitDef fighterDef(float minimumRange = 0.0f) {
    rm::unitdef::UnitDef def = walkerDef();
    def.visionRadiusElmos = 140.0f;
    rm::unitdef::Weapon weapon;
    weapon.label = "test gun";
    weapon.role = rm::unitdef::WeaponRole::DirectFire;
    weapon.targetPriorities = {{"LAND"}};
    weapon.damage = rm::sim::magFromFloat(10.0f);
    weapon.maxRange = rm::sim::fxFromFloat(100.0f);
    weapon.minRange = rm::sim::fxFromFloat(minimumRange);
    weapon.rateOfFire = 1.0f;
    weapon.muzzleVelocityElmosPerSecond = 100.0f;
    def.weapons.push_back(weapon);
    return def;
}

} // namespace
TEST_CASE("a guard holds fire when a radar contact's blip reads in reach") {
    // FA-INTEL: automatic acquisition scores at the blip (`C-277` family; 96 elmos per
    // `LosHandler.h:322`), so the guard hold/chase gate must read the same estimate —
    // truth-far but blip-near holds position instead of chasing truth.
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef guardDef;
    guardDef.name = "commander";
    guardDef.categories = {"COMMAND"};
    guardDef.buildRate = 10.0f;
    guardDef.speedElmosPerSecond = 20.0f;
    rm::unitdef::Weapon gun;
    gun.label = "commander gun";
    gun.role = rm::unitdef::WeaponRole::DirectFire;
    gun.targetPriorities = {{"LAND"}};
    gun.damage = rm::sim::magFromFloat(10.0f);
    gun.maxRange = rm::sim::fxFromFloat(100.0f);
    gun.rateOfFire = 1.0f;
    guardDef.weapons.push_back(gun);
    guardDef.guardScanRadiusElmos = rm::sim::fxFromFloat(240.0f);
    guardDef.radarRadiusElmos = 400.0f;
    guardDef.visionRadiusElmos = 0.0f;
    const rm::UnitTypeIndex guardType = roster.addType(guardDef);
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);
    rm::unitdef::UnitDef enemyDef;
    enemyDef.name = "enemy";
    enemyDef.categories = {"LAND"};
    const rm::UnitTypeIndex enemyType = roster.addType(enemyDef);
    const UnitId guard = roster.add(guardType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId guardee = roster.add(factoryType, 44.0f, 40.0f, 0, 100.0f);
    // Truth sits 150 elmos out: inside the 240-elmo scan, outside the 100-elmo gun.
    const UnitId enemy = roster.add(enemyType, 40.0f, 190.0f, 1, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    rm::sim::Intel intel;
    intel.configure(2, rm::sim::fxFromFloat(field.widthElmos()),
                    rm::sim::fxFromFloat(field.depthElmos()),
                    rm::sim::VisionStyle::ForgedAlliance);
    intel.update(roster.store, roster.catalog, armies, &terrain, roster.rate);
    REQUIRE(rm::sim::contactKindForUnit(0, enemy.index, roster.store, roster.catalog,
                                        armies, intel)
            == rm::sim::ContactKind::Radar);
    // The blip wanders up to 96 elmos, so some tick reads inside the 100-elmo gun while
    // truth stays 150 out. The blip is a pure function of unit, tick and rate, so the
    // search is deterministic.
    rm::TickIndex holdTick = 0;
    bool blipIn = false;
    for (rm::TickIndex tick = 0; tick < 400 && !blipIn; ++tick) {
        const auto [x, z] = rm::sim::radarBlipPosition(
            enemy, roster.transform(enemy).x, roster.transform(enemy).z, tick,
            roster.rate);
        const rm::sim::Fx gap = rm::sim::groundDistanceElmos(
            rm::sim::positionOf(roster.transform(guard)), {x, {}, z});
        if (gap <= rm::sim::fxFromFloat(100.0f)) {
            holdTick = tick;
            blipIn = true;
        }
    }
    REQUIRE(blipIn);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid, &grid};
    std::vector<rm::sim::Construction> building;
    const auto apply = [&](const CommandIssue& issue) {
        return rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                     terrain, [&grid](UnitId) { return &grid; }, roster.rate,
                                     &building);
    };
    const CommandIssue assist{.source = 0, .id = rm::commandId(0, 101), .player = 0,
                              .kind = CommandKind::Assist, .units = {guard}, .target = guardee};
    REQUIRE(apply(assist));
    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
        &building, nullptr, nullptr, nullptr, nullptr, armies, &intel, nullptr, nullptr,
        nullptr, nullptr, holdTick);
    // The blip reads in reach, so the guard holds to fire — a truth-reading gate chases.
    REQUIRE(roster.store.orders()[guard.index].active() != nullptr);
    CHECK(roster.store.orders()[guard.index].active()->kind() == CommandKind::Assist);
    CHECK_FALSE(roster.store.motion()[guard.index].moving);
}
TEST_CASE("a guard chasing a radar contact routes to its blip, not truth") {
    // FA-INTEL: automatic acquisition scores at the blip (`C-277` family; 96 elmos per
    // `LosHandler.h:322`), so the guard chase leg must route to the same estimate —
    // truth-near but blip-far still walks toward the blip. Units: elmos.
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef guardDef;
    guardDef.name = "commander";
    guardDef.categories = {"COMMAND"};
    guardDef.buildRate = 10.0f;
    guardDef.speedElmosPerSecond = 20.0f;
    rm::unitdef::Weapon gun;
    gun.label = "commander gun";
    gun.role = rm::unitdef::WeaponRole::DirectFire;
    gun.targetPriorities = {{"LAND"}};
    gun.damage = rm::sim::magFromFloat(10.0f);
    gun.maxRange = rm::sim::fxFromFloat(20.0f);
    gun.rateOfFire = 1.0f;
    guardDef.weapons.push_back(gun);
    guardDef.guardScanRadiusElmos = rm::sim::fxFromFloat(400.0f);
    guardDef.radarRadiusElmos = 600.0f;
    guardDef.visionRadiusElmos = 0.0f;
    const rm::UnitTypeIndex guardType = roster.addType(guardDef);
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);
    rm::unitdef::UnitDef enemyDef;
    enemyDef.name = "enemy";
    enemyDef.categories = {"LAND"};
    const rm::UnitTypeIndex enemyType = roster.addType(enemyDef);
    const UnitId guard = roster.add(guardType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId guardee = roster.add(factoryType, 44.0f, 40.0f, 0, 100.0f);
    // Truth sits 60 elmos out: inside the 400-elmo scan, outside the 20-elmo gun.
    const UnitId enemy = roster.add(enemyType, 40.0f, 100.0f, 1, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    rm::sim::Intel intel;
    intel.configure(2, rm::sim::fxFromFloat(field.widthElmos()),
                    rm::sim::fxFromFloat(field.depthElmos()),
                    rm::sim::VisionStyle::ForgedAlliance);
    intel.update(roster.store, roster.catalog, armies, &terrain, roster.rate);
    REQUIRE(rm::sim::contactKindForUnit(0, enemy.index, roster.store, roster.catalog,
                                        armies, intel)
            == rm::sim::ContactKind::Radar);
    rm::TickIndex chaseTick = 0;
    bool blipFar = false;
    for (rm::TickIndex tick = 0; tick < 400 && !blipFar; ++tick) {
        const auto [x, z] = rm::sim::radarBlipPosition(
            enemy, roster.transform(enemy).x, roster.transform(enemy).z, tick,
            roster.rate);
        const rm::sim::Fx gap = rm::sim::groundDistanceElmos(
            rm::sim::positionOf(roster.transform(guard)), {x, {}, z});
        if (gap > rm::sim::fxFromFloat(25.0f)) {
            chaseTick = tick;
            blipFar = true;
        }
    }
    REQUIRE(blipFar);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid, &grid};
    std::vector<rm::sim::Construction> building;
    const auto apply = [&](const CommandIssue& issue) {
        return rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                     terrain, [&grid](UnitId) { return &grid; }, roster.rate,
                                     &building);
    };
    const CommandIssue assist{.source = 0, .id = rm::commandId(0, 101), .player = 0,
                              .kind = CommandKind::Assist, .units = {guard}, .target = guardee};
    REQUIRE(apply(assist));
    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
        &building, nullptr, nullptr, nullptr, nullptr, armies, &intel, nullptr, nullptr,
        nullptr, nullptr, chaseTick);
    // The chase leg routes toward the blip the hold gate read — not toward truth.
    const auto [blipX, blipZ] = rm::sim::radarBlipPosition(
        enemy, roster.transform(enemy).x, roster.transform(enemy).z, chaseTick,
        roster.rate);
    REQUIRE(rm::sim::positionOf(roster.transform(guard)) != rm::sim::positionOf(roster.transform(enemy)));
    CHECK(rm::sim::groundDistanceElmos(
              {blipX, roster.transform(guard).y, blipZ},
              {roster.store.motion()[guard.index].destinationX, {},
               roster.store.motion()[guard.index].destinationZ})
          < rm::sim::fxFromFloat(8.0f));
}

TEST_CASE("accepted commands consume one match-global creation serial") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId first = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    const UnitId second = roster.add(type, 40.0f, 80.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const auto apply = [&](const Command& command) {
        return rm::sim::applyCommand(command, roster.store, roster.catalog, players, armies,
                                     terrain, grid, roster.rate);
    };

    Command rejected = moveTo(200.0f, 40.0f, UnitId{99, 1});
    rejected.tick = 7;
    CHECK_FALSE(apply(rejected));
    CHECK(roster.store.nextCommandSerial() == 0);

    Command firstMove = moveTo(200.0f, 40.0f, first);
    firstMove.tick = 7;
    REQUIRE(apply(firstMove));
    REQUIRE(roster.store.orders()[first.index].current() != nullptr);
    CHECK(roster.store.orders()[first.index].currentEntry()->payload().creationSerial == 0);

    Command secondMove = moveTo(200.0f, 80.0f, second);
    secondMove.tick = 7;
    REQUIRE(apply(secondMove));
    REQUIRE(roster.store.orders()[second.index].current() != nullptr);
    CHECK(roster.store.orders()[second.index].currentEntry()->payload().creationSerial == 1);

    Command queued = moveTo(300.0f, 80.0f, second, true);
    queued.tick = 7;
    REQUIRE(apply(queued));
    REQUIRE(roster.store.orders()[second.index].entries().size() == 2);
    CHECK(roster.store.orders()[second.index].entries()[1].payload().creationSerial == 2);

    // The second click creates command serial 3 even though cancellation means that command
    // never enters the queue. Accepted command creation and queue retention are separate facts.
    REQUIRE(apply(queued));
    CHECK(roster.store.nextCommandSerial() == 4);
    REQUIRE(roster.store.orders()[second.index].current() != nullptr);
    CHECK(roster.store.orders()[second.index].currentEntry()->payload().creationSerial == 1);

    Command stop{.tick = 7, .kind = CommandKind::Stop, .unit = first};
    REQUIRE(apply(stop));
    CHECK(roster.store.nextCommandSerial() == 5);
    CHECK(roster.store.orders()[first.index].empty());

    roster.store.kill(first);
    const UnitId replacement = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    REQUIRE(replacement.index == first.index);
    Command replacementMove = moveTo(240.0f, 40.0f, replacement);
    replacementMove.tick = 7;
    REQUIRE(apply(replacementMove));
    REQUIRE(roster.store.orders()[replacement.index].current() != nullptr);
    CHECK(roster.store.orders()[replacement.index].currentEntry()->payload().creationSerial == 5);
    CHECK(roster.store.nextCommandSerial() == 6);
}

TEST_CASE("one grouped issue shares immutable intent and keeps execution local") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId first = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    const UnitId second = roster.add(type, 40.0f, 80.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};

    const CommandIssue issue{
        .tick = 7,
        .source = 0,
        .id = rm::commandId(0, 7),
        .player = 0,
        .kind = CommandKind::AttackMove,
        .units = {second, first, second},
        .targetX = rm::sim::fxFromFloat(300.0f),
        .targetZ = rm::sim::fxFromFloat(300.0f),
    };
    const rm::sim::ApplyCommandResult result = rm::sim::applyCommand(
        issue, roster.store, roster.catalog, players, armies, terrain,
        [&grid](UnitId) { return &grid; }, roster.rate);

    const std::vector<UnitId> canonical{first, second};
    CHECK(result.accepted == canonical);
    CHECK(roster.store.nextCommandSerial() == 1);

    const rm::sim::QueuedCommand* firstEntry =
        roster.store.orders()[first.index].currentEntry();
    const rm::sim::QueuedCommand* secondEntry =
        roster.store.orders()[second.index].currentEntry();
    REQUIRE(firstEntry != nullptr);
    REQUIRE(secondEntry != nullptr);
    CHECK(&firstEntry->payload() == &secondEntry->payload());
    CHECK(firstEntry->payload().units == canonical);
    CHECK(firstEntry->payload().creationSerial == 0);
    CHECK(firstEntry->unit() == first);
    CHECK(secondEntry->unit() == second);

    roster.store.orders()[first.index].currentEntryMutable()->setTarget(UnitId{99, 1});
    roster.store.orders()[first.index].currentEntryMutable()->setTargetPosition(
        rm::sim::fxFromFloat(111.0f), rm::sim::fxFromFloat(222.0f));
    CHECK(firstEntry->target() == UnitId{99, 1});
    CHECK(secondEntry->target() == UnitId{});
    CHECK(firstEntry->targetX() == rm::sim::fxFromFloat(111.0f));
    // A two-member group fills one AttackFormation row (width 8), so the second member
    // keeps its slot target — one half-diameter off the anchor along the facing's flank
    // — rather than the click itself. The shared payload still records the click.
    CHECK(secondEntry->targetX() != issue.targetX);
    CHECK(secondEntry->payload().targetX == issue.targetX);
    CHECK(firstEntry->payload().target == UnitId{});
}

TEST_CASE("a grouped issue skips refused members without putting them in shared state") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId accepted = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    const UnitId unauthorized = roster.add(type, 80.0f, 40.0f, 1, 100.0f);
    const UnitId dead = roster.add(type, 120.0f, 40.0f, 0, 100.0f);
    roster.store.kill(dead);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};

    const auto apply = [&](std::vector<UnitId> units, rm::CommandId id) {
        return rm::sim::applyCommand(
            CommandIssue{
                .source = 0,
                .id = id,
                .player = 0,
                .kind = CommandKind::Move,
                .units = std::move(units),
                .targetX = rm::sim::fxFromFloat(300.0f),
                .targetZ = rm::sim::fxFromFloat(300.0f),
            },
            roster.store, roster.catalog, players, armies, terrain,
            [&](UnitId unit) {
                // Dead and unauthorized handles are rejected before a resolver may index them.
                CHECK(roster.store.alive(unit));
                CHECK(unit == accepted);
                return &grid;
            },
            roster.rate);
    };

    const rm::sim::ApplyCommandResult result =
        apply({unauthorized, accepted, dead, accepted}, rm::commandId(0, 1));
    CHECK(result.accepted == std::vector{accepted});
    CHECK(roster.store.nextCommandSerial() == 1);
    REQUIRE(roster.store.orders()[accepted.index].size() == 1);
    CHECK(roster.store.orders()[unauthorized.index].empty());
    const rm::sim::QueuedCommand* entry = roster.store.orders()[accepted.index].current();
    REQUIRE(entry != nullptr);
    CHECK(entry->payload().units == std::vector{accepted});

    CHECK_FALSE(apply({unauthorized, dead}, rm::commandId(0, 2)));
    CHECK(roster.store.nextCommandSerial() == 1);
}

TEST_CASE("source-tagged command IDs are unique only while a queue owns them") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId first = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    const UnitId second = roster.add(type, 40.0f, 80.0f, 1, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    const std::vector<rm::sim::Player> players{
        rm::sim::Player{.index = 0, .army = 0},
        rm::sim::Player{.index = 1, .army = 1},
    };
    const auto apply = [&](CommandIssue issue) {
        return rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                     terrain, [&grid](UnitId) { return &grid; }, roster.rate);
    };

    CommandIssue firstIssue{
        .source = 0,
        .id = rm::commandId(0, 7),
        .player = 0,
        .kind = CommandKind::Move,
        .units = {first},
        .targetX = rm::sim::fxFromFloat(300.0f),
        .targetZ = rm::sim::fxFromFloat(40.0f),
    };
    REQUIRE(apply(firstIssue));
    CHECK(roster.store.commandIdLive(firstIssue.id));

    // The same live ID is rejected before it can replace or append anything.
    firstIssue.targetZ = rm::sim::fxFromFloat(300.0f);
    CHECK_FALSE(apply(firstIssue));
    CHECK(roster.store.orders()[first.index].size() == 1);

    CommandIssue mismatched = firstIssue;
    mismatched.id = rm::commandId(1, 7);
    CHECK_FALSE(apply(mismatched));
    CommandIssue unknown = firstIssue;
    unknown.source = 2;
    unknown.id = rm::commandId(2, 7);
    unknown.player = 2;
    CHECK_FALSE(apply(unknown));

    // The same local counter under another registered source is a different ID.
    const CommandIssue secondIssue{
        .source = 1,
        .id = rm::commandId(1, 7),
        .player = 1,
        .kind = CommandKind::Move,
        .units = {second},
        .targetX = rm::sim::fxFromFloat(300.0f),
        .targetZ = rm::sim::fxFromFloat(80.0f),
    };
    REQUIRE(apply(secondIssue));
    CHECK(roster.store.commandIdLive(secondIssue.id));

    roster.store.orders()[first.index].clear();
    CHECK_FALSE(roster.store.commandIdLive(firstIssue.id));
    firstIssue.targetZ = rm::sim::fxFromFloat(200.0f);
    REQUIRE(apply(firstIssue));  // reuse after final release

    roster.store.kill(first);
    CHECK(roster.store.orders()[first.index].empty());
    CHECK_FALSE(roster.store.commandIdLive(firstIssue.id));
}

TEST_CASE("count exhaustion removes one exact shared command from every member queue") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId first = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    const UnitId second = roster.add(type, 40.0f, 80.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const auto apply = [&](const CommandIssue& issue) {
        return rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                     terrain, [&grid](UnitId) { return &grid; }, roster.rate);
    };

    const CommandIssue shared{
        .source = 0,
        .id = rm::commandId(0, 41),
        .player = 0,
        .kind = CommandKind::Move,
        .units = {second, first},
        .targetX = rm::sim::fxFromFloat(200.0f),
        .targetZ = rm::sim::fxFromFloat(200.0f),
        .count = 2,
    };
    const CommandIssue follower{
        .source = 0,
        .id = rm::commandId(0, 42),
        .player = 0,
        .kind = CommandKind::Move,
        .queued = true,
        .units = {first, second},
        .targetX = rm::sim::fxFromFloat(300.0f),
        .targetZ = rm::sim::fxFromFloat(300.0f),
    };
    REQUIRE(apply(shared));
    REQUIRE(apply(follower));
    REQUIRE(roster.store.orders()[first.index].size() == 2);
    REQUIRE(roster.store.orders()[second.index].size() == 2);

    {
        const std::shared_ptr<rm::sim::SharedCommand> command =
            roster.store.liveCommand(shared.id);
        REQUIRE(command != nullptr);
        CHECK(command->originalCount == 2);
        CHECK(command->remainingCount == 2);
    }
    REQUIRE(roster.store.decreaseCommandCount(shared.id));
    CHECK(roster.store.liveCommand(shared.id)->remainingCount == 1);
    CHECK(roster.store.orders()[first.index].size() == 2);

    REQUIRE(roster.store.decreaseCommandCount(shared.id));
    CHECK_FALSE(roster.store.commandIdLive(shared.id));
    for (const UnitId unit : std::array{first, second}) {
        REQUIRE(roster.store.orders()[unit.index].size() == 1);
        const rm::sim::QueuedCommand* remaining = roster.store.orders()[unit.index].current();
        REQUIRE(remaining != nullptr);
        CHECK(remaining->payload().id == follower.id);
        CHECK(remaining->payload().targetX == follower.targetX);
    }
}

TEST_CASE("command intake orders sources before preserving FIFO within a source") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId unit = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{
        rm::sim::Player{.index = 0, .army = 0},
        rm::sim::Player{.index = 1, .army = 0},
    };
    rm::sim::CommandBuffer intake;
    const auto submitMove = [&](rm::CommandSource source, float x,
                                rm::sim::CommandPhase phase = rm::sim::CommandPhase::PreTick) {
        return intake.submit(
            CommandIssue{
                .tick = 9,
                .phase = phase,
                .source = source,
                .player = static_cast<rm::PlayerIndex>(source),
                .kind = CommandKind::Move,
                .units = {unit},
                .targetX = rm::sim::fxFromFloat(x),
                .targetZ = rm::sim::fxFromFloat(40.0f),
            },
            roster.store);
    };

    REQUIRE(submitMove(1, 100.0f));
    REQUIRE(submitMove(1, 300.0f));
    REQUIRE(submitMove(0, 200.0f));
    REQUIRE(submitMove(0, 400.0f, rm::sim::CommandPhase::PostSpawn));

    const std::vector<CommandIssue> pre =
        intake.take(9, rm::sim::CommandPhase::PreTick);
    REQUIRE(pre.size() == 3);
    CHECK(pre[0].id == rm::commandId(0, 0));
    CHECK(pre[1].id == rm::commandId(1, 0));
    CHECK(pre[2].id == rm::commandId(1, 1));
    CHECK(intake.size() == 1);

    for (const CommandIssue& issue : pre) {
        REQUIRE(rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                      terrain, [&grid](UnitId) { return &grid; }, roster.rate));
    }
    REQUIRE(roster.store.orders()[unit.index].current() != nullptr);
    CHECK(roster.store.orders()[unit.index].current()->payload().id
          == rm::commandId(1, 1));
    CHECK(roster.store.orders()[unit.index].current()->targetX()
          == rm::sim::fxFromFloat(300.0f));

    const std::vector<CommandIssue> post =
        intake.take(9, rm::sim::CommandPhase::PostSpawn);
    REQUIRE(post.size() == 1);
    CHECK(post[0].targetX == rm::sim::fxFromFloat(400.0f));
    CHECK(intake.empty());
}

TEST_CASE("replay preserves an ID consumed by an issue that no unit accepted") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster live;
    const rm::UnitTypeIndex type = live.addType(walkerDef());
    const UnitId dead = live.add(type, 40.0f, 40.0f, 0, 100.0f);
    live.store.kill(dead);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    rm::sim::CommandBuffer input;
    REQUIRE(input.submit(CommandIssue{
                             .tick = 3,
                             .source = 0,
                             .player = 0,
                             .kind = CommandKind::Stop,
                             .units = {dead},
                         },
                         live.store)
            == rm::commandId(0, 0));
    std::vector<CommandIssue> due = input.take(3, rm::sim::CommandPhase::PreTick);
    REQUIRE(due.size() == 1);
    const rm::sim::ApplyCommandResult result = rm::sim::applyCommand(
        due.front(), live.store, live.catalog, players, armies, terrain,
        [&grid](UnitId) { return &grid; }, live.rate);
    REQUIRE(result.accepted.empty());

    due.front().units = result.accepted;
    rm::sim::CommandLog log;
    REQUIRE(log.record(due.front()));
    REQUIRE(log.all().front().units.empty());

    rm::test::Roster replay;
    rm::sim::CommandBuffer replayInput;
    REQUIRE(replayInput.submit(log.all().front(), replay.store) == rm::commandId(0, 0));
    CHECK(replay.store.nextCommandCounter(0) == 1);
    const std::vector<CommandIssue> replayed =
        replayInput.take(3, rm::sim::CommandPhase::PreTick);
    REQUIRE(replayed.size() == 1);
    CHECK(replayed.front().units.empty());
}
TEST_CASE("a replayed explicit command ID lands across a counter gap") {
    // C-153 (`0x00750580` rule 3 is live-uniqueness only): a replayed issue
    // carries its original ID, and the submit must accept any non-live
    // source-tagged ID — even when the local counter has moved past it —
    // instead of demanding the sequential next.
    rm::test::Roster roster;
    const UnitId unit = roster.add(roster.addType(walkerDef()), 40.0f, 40.0f, 0, 100.0f);
    rm::sim::CommandBuffer input;
    // Move the live counter ahead first: three live issues consume 0..2.
    for (int n = 0; n < 3; ++n) {
        REQUIRE(input.submit(CommandIssue{
                                 .tick = 5,
                                 .source = 0,
                                 .player = 0,
                                 .kind = CommandKind::Stop,
                                 .units = {unit},
                             },
                             roster.store)
                == rm::commandId(0, static_cast<std::uint32_t>(n)));
    }
    REQUIRE(roster.store.nextCommandCounter(0) == 3);
    // A replayed ID from beyond the consumed prefix still lands.
    CommandIssue replayed{
        .tick = 5,
        .source = 0,
        .id = rm::commandId(0, 9),
        .player = 0,
        .kind = CommandKind::Stop,
        .units = {},
    };
    REQUIRE(input.submit(replayed, roster.store) == rm::commandId(0, 9));
    // The counter moved past the replayed ID, so the next live issue does
    // not collide with it.
    REQUIRE(input.submit(CommandIssue{
                             .tick = 5,
                             .source = 0,
                             .player = 0,
                             .kind = CommandKind::Stop,
                             .units = {unit},
                         },
                         roster.store)
            == rm::commandId(0, 10));
}

TEST_CASE("a grouped first patrol stores each origin outside the shared payload") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId first = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    const UnitId second = roster.add(type, 80.0f, 80.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};

    const CommandIssue issue{
        .source = 0,
        .id = rm::commandId(0, 1),
        .kind = CommandKind::Patrol,
        .units = {second, first},
        .targetX = rm::sim::fxFromFloat(300.0f),
        .targetZ = rm::sim::fxFromFloat(300.0f),
    };
    REQUIRE(rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies, terrain,
                                  [&grid](UnitId) { return &grid; }, roster.rate));

    REQUIRE(roster.store.orders()[first.index].size() == 1);
    REQUIRE(roster.store.orders()[second.index].size() == 1);
    CHECK(roster.store.nextCommandSerial() == 1);
    const rm::sim::QueuedCommand* firstEntry =
        roster.store.orders()[first.index].currentEntry();
    const rm::sim::QueuedCommand* secondEntry =
        roster.store.orders()[second.index].currentEntry();
    REQUIRE(firstEntry != nullptr);
    REQUIRE(secondEntry != nullptr);
    CHECK(&firstEntry->payload() == &secondEntry->payload());
    CHECK(firstEntry->patrolOrigin()
          == std::optional{std::array{rm::sim::fxFromFloat(40.0f),
                                     rm::sim::fxFromFloat(40.0f)}});
    CHECK(secondEntry->patrolOrigin()
          == std::optional{std::array{rm::sim::fxFromFloat(80.0f),
                                     rm::sim::fxFromFloat(80.0f)}});
}

TEST_CASE("three queued moves run in order") {
    // §7 P4.1's stated test, end to end through the tick — which is the part the pure cases
    // above cannot reach: a queue that is correct and never consulted would pass all of them.
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid = rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId walker = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid};

    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    std::vector<rm::sim::Construction> building;

    // A leg east, a leg north, a leg west — chosen so each is a different direction and
    // arriving at one cannot be mistaken for arriving at another.
    const std::array<std::array<float, 2>, 3> legs{{{200.0f, 40.0f},
                                                    {200.0f, 200.0f},
                                                    {40.0f, 200.0f}}};

    CHECK(rm::sim::applyCommand(moveTo(legs[0][0], legs[0][1], walker), roster.store,
                                roster.catalog, players, armies, terrain, grid, roster.rate,
                                &building));
    for (std::size_t leg = 1; leg < legs.size(); ++leg) {
        CHECK(rm::sim::applyCommand(moveTo(legs[leg][0], legs[leg][1], walker, true), roster.store,
                                    roster.catalog, players, armies, terrain, grid, roster.rate,
                                    &building));
    }
    CHECK(roster.store.orders()[walker.index].size() == 3);

    // Run the ticks and record which leg the unit is heading for as it changes.
    std::vector<std::size_t> legsSeen;
    rm::sim::Match match{.armies = armies,
                         .economies = {},
                         .passability = grids,
                         .commandersEver = {}};
    for (int tick = 0; tick < 400; ++tick) {
        (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain, roster.rate);
        const CommandQueue& queue = roster.store.orders()[walker.index];
        const std::size_t remaining = queue.size();
        if (legsSeen.empty() || legsSeen.back() != remaining) {
            legsSeen.push_back(remaining);
        }
        if (queue.empty()) {
            break;
        }
    }

    // Three legs, consumed one at a time and in order.
    REQUIRE(legsSeen.size() == 4);
    CHECK(legsSeen[0] == 3);
    CHECK(legsSeen[1] == 2);
    CHECK(legsSeen[2] == 1);
    CHECK(legsSeen[3] == 0);

    // And it finished where the last leg said, not where the first did.
    const rm::sim::Transform& at = roster.store.transforms()[walker.index];
    CHECK(rm::sim::fxToFloat(at.x) < 100.0f);
    CHECK(rm::sim::fxToFloat(at.z) > 150.0f);
}

TEST_CASE("a queued command on an idle unit starts in the dispatch stage") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId walker = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid};

    REQUIRE(rm::sim::applyCommand(moveTo(300.0f, 40.0f, walker, true), roster.store,
                                  roster.catalog, players, armies, terrain, grid, roster.rate));
    CHECK_FALSE(roster.store.motion()[walker.index].moving);
    CHECK(roster.store.orders()[walker.index].active() == nullptr);

    CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate) == 1);
    REQUIRE(roster.store.orders()[walker.index].size() == 1);
    REQUIRE(roster.store.orders()[walker.index].active() != nullptr);
    CHECK(roster.store.motion()[walker.index].moving);
}

TEST_CASE("replacement kind controls movement teardown between clear and insert") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef engineerDef = walkerDef();
    engineerDef.name = "engineer";
    engineerDef.buildRate = 10.0f;
    engineerDef.buildDistanceElmos = 40.0f;
    engineerDef.buildableCategory = {{"STRUCTURE"}};
    const rm::UnitTypeIndex engineerType = roster.addType(engineerDef);
    rm::unitdef::UnitDef structureDef;
    structureDef.name = "structure";
    structureDef.categories = {"STRUCTURE"};
    structureDef.buildTime = rm::sim::magFromFloat(100.0f);
    const rm::UnitTypeIndex structureType = roster.addType(structureDef);
    const UnitId engineer = roster.add(engineerType, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    std::vector<rm::sim::Construction> building;

    REQUIRE(rm::sim::applyCommand(moveTo(100.0f, 40.0f, engineer), roster.store,
                                  roster.catalog, players, armies, terrain, grid, roster.rate,
                                  &building));
    REQUIRE(roster.store.motion()[engineer.index].moving);

    struct Seen {
        rm::sim::CommandQueueStatus status;
        bool moving;
    };
    std::vector<Seen> seen;
    roster.store.orders()[engineer.index].setObserver(
        [&seen, &roster, engineer](const rm::sim::CommandQueueChange& change,
                                   const CommandQueue&) {
            if (change.status == rm::sim::CommandQueueStatus::Cleared
                || change.status == rm::sim::CommandQueueStatus::Inserted) {
                seen.push_back(Seen{change.status,
                                    roster.store.motion()[engineer.index].moving});
            }
        });

    REQUIRE(rm::sim::applyCommand(moveTo(200.0f, 40.0f, engineer), roster.store,
                                  roster.catalog, players, armies, terrain, grid, roster.rate,
                                  &building));
    REQUIRE(seen.size() == 2);
    CHECK(seen[0].status == rm::sim::CommandQueueStatus::Cleared);
    CHECK(seen[0].moving);
    CHECK(seen[1].status == rm::sim::CommandQueueStatus::Inserted);
    CHECK_FALSE(seen[1].moving);  // Move is not in C-212's keep set.
    CHECK(roster.store.motion()[engineer.index].moving);  // replacement route now published

    seen.clear();
    Command build{
        .player = 0,
        .kind = CommandKind::Build,
        .unit = engineer,
        .targetX = rm::sim::fxFromFloat(70.0f),
        .targetZ = rm::sim::fxFromFloat(40.0f),
        .buildType = structureType,
    };
    REQUIRE(rm::sim::applyCommand(build, roster.store, roster.catalog, players, armies, terrain,
                                  grid, roster.rate, &building));
    REQUIRE(seen.size() == 2);
    CHECK(seen[0].status == rm::sim::CommandQueueStatus::Cleared);
    CHECK(seen[0].moving);
    CHECK(seen[1].status == rm::sim::CommandQueueStatus::Inserted);
    CHECK(seen[1].moving);  // BuildMobile preserves the outgoing move during insertion.
    CHECK_FALSE(roster.store.motion()[engineer.index].moving);  // construction then takes over
}

TEST_CASE("ordinary unstartable commands cascade within one dispatch beat") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId walker = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid};

    Command firstDead = moveTo(100.0f, 40.0f, walker, true);
    firstDead.kind = CommandKind::Attack;
    firstDead.target = UnitId{99, 1};
    REQUIRE(rm::sim::applyCommand(firstDead, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));

    Command secondDead = firstDead;
    secondDead.target = UnitId{98, 1};
    REQUIRE(rm::sim::applyCommand(secondDead, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));
    REQUIRE(rm::sim::applyCommand(moveTo(300.0f, 40.0f, walker, true), roster.store,
                                  roster.catalog, players, armies, terrain, grid, roster.rate));
    REQUIRE(roster.store.orders()[walker.index].size() == 3);

    CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate) == 1);
    const std::vector<Command> orders = roster.store.orders()[walker.index].all();
    REQUIRE(orders.size() == 1);
    CHECK(orders[0].kind == CommandKind::Move);
    CHECK(roster.store.motion()[walker.index].moving);
}

TEST_CASE("an attack-position cycles only while another command follows") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId walker = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid};

    Command attack = moveTo(300.0f, 40.0f, walker);
    attack.kind = CommandKind::Attack;
    REQUIRE(rm::sim::applyCommand(attack, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));

    SECTION("it retires when it is the only entry") {
        roster.store.motion()[walker.index].moving = false;

        CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate)
              == 0);
        CHECK(roster.store.orders()[walker.index].empty());
    }

    SECTION("it rotates behind the next entry") {
        REQUIRE(rm::sim::applyCommand(moveTo(300.0f, 300.0f, walker, true), roster.store,
                                      roster.catalog, players, armies, terrain, grid,
                                      roster.rate));
        roster.store.motion()[walker.index].moving = false;

        CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate)
              == 0);
        const std::vector<Command> orders = roster.store.orders()[walker.index].all();
        REQUIRE(orders.size() == 2);
        CHECK(orders[0].kind == CommandKind::Move);
        CHECK(orders[0].targetZ == rm::sim::fxFromFloat(300.0f));
        CHECK(orders[1].kind == CommandKind::Attack);
        CHECK(orders[1].targetZ == rm::sim::fxFromFloat(40.0f));
        CHECK_FALSE(roster.store.motion()[walker.index].moving);
        CHECK(roster.store.orders()[walker.index].active() == nullptr);

        CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate)
              == 1);
        REQUIRE(roster.store.orders()[walker.index].active() != nullptr);
        CHECK(roster.store.motion()[walker.index].moving);
    }
}

TEST_CASE("an attack-entity retires instead of cycling when its target dies") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex fighterType = roster.addType(fighterDef());
    const rm::UnitTypeIndex targetType = roster.addType(walkerDef());
    const UnitId fighter = roster.add(fighterType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId target = roster.add(targetType, 300.0f, 40.0f, 1, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};

    Command attack = moveTo(300.0f, 40.0f, fighter);
    attack.kind = CommandKind::Attack;
    attack.target = target;
    REQUIRE(rm::sim::applyCommand(attack, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));

    SECTION("it stops immediately when it has no follower") {
        roster.store.kill(target);

        CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate)
              == 0);
        CHECK(roster.store.orders()[fighter.index].empty());
        CHECK_FALSE(roster.store.motion()[fighter.index].moving);
        CHECK(roster.store.motion()[fighter.index].path.empty());
    }

    SECTION("it dispatches a follower in the same beat") {
        REQUIRE(rm::sim::applyCommand(moveTo(300.0f, 300.0f, fighter, true), roster.store,
                                      roster.catalog, players, armies, terrain, grid,
                                      roster.rate));
        roster.store.kill(target);

        CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate)
              == 1);
        const std::vector<Command> orders = roster.store.orders()[fighter.index].all();
        REQUIRE(orders.size() == 1);
        CHECK(orders[0].kind == CommandKind::Move);
    }
}

TEST_CASE("attack-move stops for a visible enemy then resumes its destination") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid = rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex fighterType = roster.addType(fighterDef());
    const rm::UnitTypeIndex targetType = roster.addType(walkerDef());
    const UnitId fighter = roster.add(fighterType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId enemy = roster.add(targetType, 240.0f, 40.0f, 1, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};

    Command attackMove = moveTo(500.0f, 40.0f, fighter);
    attackMove.kind = CommandKind::AttackMove;
    REQUIRE(rm::sim::applyCommand(attackMove, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));

    rm::sim::Match match{.armies = armies, .economies = {}, .passability = grids,
                         .commandersEver = {}};
    rm::sim::Intel intel;
    intel.configure(2, rm::sim::fxFromFloat(field.widthElmos()),
                    rm::sim::fxFromFloat(field.depthElmos()),
                    rm::sim::VisionStyle::ForgedAlliance);
    match.intel = &intel;
    bool engaged = false;
    for (int tick = 0; tick < 300; ++tick) {
        (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain, roster.rate);
        const rm::sim::QueuedCommand* current =
            roster.store.orders()[fighter.index].current();
        if (current != nullptr && current->target() == enemy) {
            engaged = true;
            CHECK_FALSE(roster.store.motion()[fighter.index].moving);
            CHECK(current->targetX() == rm::sim::fxFromFloat(500.0f));
            break;
        }
    }
    REQUIRE(engaged);

    roster.transform(enemy).z = rm::sim::fxFromFloat(400.0f);
    (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain, roster.rate);
    REQUIRE(roster.store.orders()[fighter.index].current() != nullptr);
    CHECK(roster.store.orders()[fighter.index].current()->target().generation == 0);
    CHECK(roster.store.motion()[fighter.index].moving);

    roster.health(enemy).current = rm::sim::Mag{};
    for (int tick = 0; tick < 500 && !roster.store.orders()[fighter.index].empty(); ++tick) {
        (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain, roster.rate);
    }

    CHECK(roster.store.orders()[fighter.index].empty());
    CHECK(rm::sim::fxToFloat(roster.store.transforms()[fighter.index].x) > 450.0f);
}

TEST_CASE("an interceptor's attack-move ignores surface units") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    rm::unitdef::UnitDef interceptor = fighterDef();
    interceptor.motion = rm::unitdef::MotionType::Air;
    interceptor.weapons[0].targetLayers = rm::unitdef::TargetLayerMask::Air;
    rm::unitdef::UnitDef aircraft = walkerDef();
    aircraft.motion = rm::unitdef::MotionType::Air;
    const UnitId fighter = roster.add(roster.addType(interceptor), 40.0f, 40.0f, 0, 100.0f);
    (void)roster.add(roster.addType(walkerDef()), 80.0f, 40.0f, 1, 100.0f);
    const UnitId enemyAir =
        roster.add(roster.addType(aircraft), 120.0f, 40.0f, 1, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};

    Command attackMove = moveTo(300.0f, 40.0f, fighter);
    attackMove.kind = CommandKind::AttackMove;
    REQUIRE(rm::sim::applyCommand(attackMove, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));
    rm::sim::Match match{.armies = armies, .economies = {}, .passability = grids,
                         .commandersEver = {}};
    (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain, roster.rate);

    REQUIRE(roster.store.orders()[fighter.index].current() != nullptr);
    CHECK(roster.store.orders()[fighter.index].current()->target() == enemyAir);
}

TEST_CASE("an interceptor refuses an explicit attack on a surface unit") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    rm::unitdef::UnitDef interceptor = fighterDef();
    interceptor.motion = rm::unitdef::MotionType::Air;
    interceptor.weapons[0].targetLayers = rm::unitdef::TargetLayerMask::Air;
    const UnitId fighter = roster.add(roster.addType(interceptor), 40.0f, 40.0f, 0, 100.0f);
    const UnitId surface =
        roster.add(roster.addType(walkerDef()), 120.0f, 40.0f, 1, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const Command attack{.kind = CommandKind::Attack,
                         .unit = fighter,
                         .targetX = roster.transform(surface).x,
                         .targetZ = roster.transform(surface).z,
                         .target = surface};

    CHECK_FALSE(rm::sim::applyCommand(attack, roster.store, roster.catalog, players, armies,
                                      terrain, grid, roster.rate));
    CHECK(roster.store.orders()[fighter.index].empty());
    CHECK_FALSE(roster.store.motion()[fighter.index].moving);
}

TEST_CASE("attack-move does not stop inside every weapon's minimum range") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid = rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex fighterType = roster.addType(fighterDef(80.0f));
    const rm::UnitTypeIndex targetType = roster.addType(walkerDef());
    const UnitId fighter = roster.add(fighterType, 40.0f, 40.0f, 0, 100.0f);
    (void)roster.add(targetType, 100.0f, 40.0f, 1, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};

    Command attackMove = moveTo(300.0f, 40.0f, fighter);
    attackMove.kind = CommandKind::AttackMove;
    REQUIRE(rm::sim::applyCommand(attackMove, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));
    rm::sim::Match match{.armies = armies, .economies = {}, .passability = grids,
                         .commandersEver = {}};
    (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain, roster.rate);

    REQUIRE(roster.store.orders()[fighter.index].current() != nullptr);
    CHECK(roster.store.orders()[fighter.index].current()->target().generation == 0);
    CHECK(roster.store.motion()[fighter.index].moving);
}

TEST_CASE("attack-move resumes its waypoint when a target retreats out of reach") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    rm::sim::PassabilityGrid grid = rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    for (int z = 0; z < grid.cellsZ; ++z) {
        grid.divisor[static_cast<std::size_t>(z * grid.cellsX + 4)] = 0;
    }

    rm::test::Roster roster;
    const rm::UnitTypeIndex fighterType = roster.addType(fighterDef());
    const rm::UnitTypeIndex targetType = roster.addType(walkerDef());
    const UnitId fighter = roster.add(fighterType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId enemy = roster.add(targetType, 120.0f, 40.0f, 1, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};

    Command attackMove = moveTo(180.0f, 40.0f, fighter);
    attackMove.kind = CommandKind::AttackMove;
    REQUIRE(rm::sim::applyCommand(attackMove, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));
    rm::sim::Match match{.armies = armies, .economies = {}, .passability = grids,
                         .commandersEver = {}};
    (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain, roster.rate);
    REQUIRE(roster.store.orders()[fighter.index].current() != nullptr);
    REQUIRE(roster.store.orders()[fighter.index].current()->target() == enemy);

    roster.transform(enemy).x = rm::sim::fxFromFloat(400.0f);
    (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain, roster.rate);

    REQUIRE(roster.store.orders()[fighter.index].current() != nullptr);
    CHECK(roster.store.orders()[fighter.index].current()->target().generation == 0);
    CHECK(roster.store.motion()[fighter.index].moving);
    CHECK(roster.store.motion()[fighter.index].path.back()[0]
          < rm::sim::fxFromFloat(256.0f));
}

TEST_CASE("patrol keeps cycling between its destination and starting point") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid = rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId walker = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid};

    Command patrol = moveTo(300.0f, 40.0f, walker);
    patrol.kind = CommandKind::Patrol;
    REQUIRE(rm::sim::applyCommand(patrol, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));
    REQUIRE(roster.store.orders()[walker.index].size() == 1);

    Command third = patrol;
    third.queued = true;
    third.targetX = rm::sim::fxFromFloat(300.0f);
    third.targetZ = rm::sim::fxFromFloat(300.0f);
    REQUIRE(rm::sim::applyCommand(third, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));
    REQUIRE(roster.store.orders()[walker.index].size() == 2);

    rm::sim::Match match{.armies = armies, .economies = {}, .passability = grids,
                         .commandersEver = {}};
    std::vector<std::array<rm::sim::Fx, 2>> destinations;
    for (int tick = 0; tick < 1600 && destinations.size() < 4; ++tick) {
        const rm::sim::QueuedCommand* current = roster.store.orders()[walker.index].current();
        REQUIRE(current != nullptr);
        const std::array<rm::sim::Fx, 2> destination{current->targetX(), current->targetZ()};
        if (destinations.empty() || destinations.back() != destination) {
            destinations.push_back(destination);
        }
        (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain, roster.rate);
        CHECK(roster.store.orders()[walker.index].size() == 2);
    }

    REQUIRE(destinations.size() >= 4);
    CHECK(destinations[0] == std::array{rm::sim::fxFromFloat(300.0f),
                                       rm::sim::fxFromFloat(40.0f)});
    CHECK(destinations[1] == std::array{rm::sim::fxFromFloat(40.0f),
                                       rm::sim::fxFromFloat(40.0f)});
    CHECK(destinations[2] == std::array{rm::sim::fxFromFloat(300.0f),
                                       rm::sim::fxFromFloat(300.0f)});
    CHECK(destinations[3] == destinations[0]);
}

TEST_CASE("a lone patrol retires instead of rotating forever") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId walker = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid};

    Command patrol = moveTo(300.0f, 40.0f, walker);
    patrol.kind = CommandKind::Patrol;
    REQUIRE(rm::sim::applyCommand(patrol, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));
    REQUIRE(roster.store.orders()[walker.index].size() == 1);

    // Simulate an out-of-band edit that leaves one ordinary patrol waypoint but removes the
    // first entry's hidden return leg. Retail's shared-count and guard paths can produce this;
    // the dispatch path must consume the waypoint rather than cycle it by itself.
    rm::sim::CommandQueue& queue = roster.store.orders()[walker.index];
    Command lone = queue.current()->asCommand();
    lone.targetX = rm::sim::fxFromFloat(40.0f);
    lone.targetZ = rm::sim::fxFromFloat(40.0f);
    queue.clear();
    (void)queue.give(lone, /*queued=*/false);
    roster.store.transforms()[walker.index].x = rm::sim::fxFromFloat(300.0f);
    roster.store.motion()[walker.index].moving = false;

    CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate) == 1);
    REQUIRE(roster.store.orders()[walker.index].active() != nullptr);

    roster.store.motion()[walker.index].moving = false;
    CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate) == 0);
    CHECK(roster.store.orders()[walker.index].empty());
}

TEST_CASE("a queued patrol joins the current cycle before its oldest waypoint") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId walker = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};

    Command patrol = moveTo(300.0f, 40.0f, walker);
    patrol.tick = 7;
    patrol.kind = CommandKind::Patrol;
    REQUIRE(rm::sim::applyCommand(patrol, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));

    patrol.queued = true;
    patrol.targetX = rm::sim::fxFromFloat(300.0f);
    patrol.targetZ = rm::sim::fxFromFloat(300.0f);
    REQUIRE(rm::sim::applyCommand(patrol, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));

    rm::sim::CommandQueue& queue = roster.store.orders()[walker.index];
    REQUIRE(queue.size() == 2);
    (void)queue.cycle();

    // Every input shares a tick, so only the command-creation serial can identify the first
    // destination after it rotates behind the other two waypoints.
    patrol.targetX = rm::sim::fxFromFloat(40.0f);
    patrol.targetZ = rm::sim::fxFromFloat(300.0f);
    REQUIRE(rm::sim::applyCommand(patrol, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));

    const std::vector<Command> orders = queue.all();
    REQUIRE(orders.size() == 3);
    CHECK(orders[0].targetX == rm::sim::fxFromFloat(300.0f));
    CHECK(orders[0].targetZ == rm::sim::fxFromFloat(300.0f));
    CHECK(orders[1].targetX == rm::sim::fxFromFloat(40.0f));
    CHECK(orders[1].targetZ == rm::sim::fxFromFloat(300.0f));
    CHECK(orders[2].targetX == rm::sim::fxFromFloat(300.0f));
    CHECK(orders[2].targetZ == rm::sim::fxFromFloat(40.0f));
}

TEST_CASE("cancelling a two-point patrol dissolves its synthetic endpoint") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid = rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId walker = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};

    Command patrol = moveTo(300.0f, 40.0f, walker);
    patrol.kind = CommandKind::Patrol;
    REQUIRE(rm::sim::applyCommand(patrol, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));
    patrol.queued = true;
    REQUIRE(rm::sim::applyCommand(patrol, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));

    CHECK(roster.store.orders()[walker.index].empty());
    CHECK_FALSE(roster.store.motion()[walker.index].moving);
}

TEST_CASE("a refused plain order changes nothing at all") {
    // Not even the queue. That is what keeps "a refused order is not part of the match" true —
    // if an unroutable click cleared the route the unit was following, a misclick into the sea
    // would stop a unit dead and there would be no record of why.
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    // A grid nothing can cross: every route search fails.
    const rm::sim::PassabilityGrid closed =
        rm::sim::buildPassability(field, 1.0e6f, 60.0f, 0.0f);
    const rm::sim::PassabilityGrid open = rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId walker = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};

    CHECK(rm::sim::applyCommand(moveTo(200.0f, 40.0f, walker), roster.store, roster.catalog,
                                players, armies, terrain, open, roster.rate, nullptr));
    REQUIRE(roster.store.orders()[walker.index].size() == 1);

    CHECK_FALSE(rm::sim::applyCommand(moveTo(300.0f, 300.0f, walker), roster.store,
                                      roster.catalog, players, armies, terrain, closed,
                                      roster.rate, nullptr));
    // The original order is still there.
    REQUIRE(roster.store.orders()[walker.index].size() == 1);
    CHECK(roster.store.orders()[walker.index].current()->asCommand()
          == moveTo(200.0f, 40.0f, walker));
}

TEST_CASE("a queued mobile product waits for and starts on its own grid") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid open =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    const rm::sim::PassabilityGrid closed =
        rm::sim::buildPassability(field, 1.0e6f, 60.0f, 0.0f);

    rm::test::Roster roster;
    rm::unitdef::UnitDef engineerDef = walkerDef();
    engineerDef.buildRate = 10.0f;
    // A mobile test double for the factory-specific queue path: keeping movement lets the
    // order ahead exercise deferred start, while the category selects repeatable products.
    engineerDef.categories = {"FACTORY"};
    engineerDef.buildableCategory = {{"TESTSTRUCTURE"}};
    const rm::UnitTypeIndex engineerType = roster.addType(engineerDef);

    rm::unitdef::UnitDef productDef = walkerDef();
    productDef.name = "product";
    productDef.categories = {"TESTSTRUCTURE"};
    productDef.collisionRadiusElmos = 8.0f;
    const rm::UnitTypeIndex productType = roster.addType(productDef);

    const UnitId engineer = roster.add(engineerType, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    std::vector<rm::sim::Construction> building;

    REQUIRE(rm::sim::applyCommand(moveTo(200.0f, 40.0f, engineer), roster.store,
                                  roster.catalog, players, armies, terrain, open, roster.rate,
                                  &building));
    Command build{.tick = 0,
                  .player = 0,
                  .kind = CommandKind::Build,
                  .queued = true,
                  .unit = engineer,
                  .targetX = rm::sim::fxFromFloat(400.0f),
                  .targetZ = rm::sim::fxFromFloat(400.0f),
                  .buildType = productType};
    REQUIRE(rm::sim::applyCommand(build, roster.store, roster.catalog, players, armies,
                                  terrain, closed, roster.rate, &building));
    const std::deque<rm::sim::QueuedCommand>& queued =
        roster.store.orders()[engineer.index].entries();
    REQUIRE(queued.size() == 2);
    CHECK(queued[1].payload().creationSerial == 1);
    CHECK(roster.store.nextCommandSerial() == 2);

    // The move has arrived, but this tick's table predates the newly registered product. The
    // build stays at the head rather than being dropped as though it had already run.
    roster.store.motion()[engineer.index].moving = false;
    const std::vector<const rm::sim::PassabilityGrid*> staleGrids{&closed};
    CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, staleGrids, roster.rate,
                                 &building)
          == 0);
    CHECK(building.empty());
    REQUIRE(roster.store.orders()[engineer.index].current() != nullptr);
    CHECK(roster.store.orders()[engineer.index].current()->kind() == CommandKind::Build);

    // On the next tick the product grid exists. The builder grid is deliberately closed, so a
    // successful start proves the deferred command selected productType's grid.
    const std::vector<const rm::sim::PassabilityGrid*> grids{&closed, &open};
    CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building)
          == 1);
    REQUIRE(building.size() == 1);
    CHECK(building.front().blueprintIndex == productType);
}

TEST_CASE("production queued on a factory under construction stacks on the founder") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    rm::unitdef::UnitDef engineerDef = walkerDef();
    engineerDef.name = "engineer";
    engineerDef.buildRate = 10.0f;
    engineerDef.buildableCategory = {{"STRUCTURE"}};
    const rm::UnitTypeIndex engineerType = roster.addType(engineerDef);

    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.categories = {"FACTORY", "STRUCTURE"};
    factoryDef.buildRate = 10.0f;
    factoryDef.buildableCategory = {{"PRODUCT"}};
    // A real build time, so the factory is genuinely UNDER CONSTRUCTION while the products
    // are queued on it (a zero build time completes the work the moment it is founded).
    factoryDef.buildTime = rm::sim::magFromFloat(100.0f);
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);

    rm::unitdef::UnitDef productDef = walkerDef();
    productDef.name = "product";
    productDef.categories = {"PRODUCT"};
    const rm::UnitTypeIndex productType = roster.addType(productDef);

    const UnitId engineer = roster.add(engineerType, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    std::vector<rm::sim::Construction> building;

    // The factory rises under the engineer's feet, so the order starts work at once.
    const Command found{.tick = 0,
                        .player = 0,
                        .kind = CommandKind::Build,
                        .unit = engineer,
                        .targetX = rm::sim::fxFromFloat(40.0f),
                        .targetZ = rm::sim::fxFromFloat(40.0f),
                        .buildType = factoryType};
    REQUIRE(rm::sim::applyCommand(found, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate, &building));
    REQUIRE(building.size() == 1);

    // Two identical queued orders for the mobile product: like factory production, the pair
    // STACKS rather than the second cancelling the first, because the rising factory will
    // take both the moment it comes online.
    const Command produced{.tick = 0,
                           .player = 0,
                           .kind = CommandKind::Build,
                           .queued = true,
                           .unit = engineer,
                           .targetX = rm::sim::fxFromFloat(40.0f),
                           .targetZ = rm::sim::fxFromFloat(40.0f),
                           .buildType = productType};
    REQUIRE(rm::sim::applyCommand(produced, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate, &building));
    REQUIRE(rm::sim::applyCommand(produced, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate, &building));
    const std::deque<rm::sim::QueuedCommand>& queued =
        roster.store.orders()[engineer.index].entries();
    REQUIRE(queued.size() == 3); // the rising factory + two stacked products
    CHECK(queued[1].buildType() == productType);
    CHECK(queued[2].buildType() == productType);
}

TEST_CASE("advancing a factory product edits only the addressed pending queue", "[factory-advance]") {
    const auto field = flatField();
    const rm::sim::Terrain terrain{field};
    const auto grid = rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef factory;
    factory.name = "factory";
    factory.categories = {"FACTORY"};
    factory.buildRate = 10.0f;
    factory.buildableCategory = {{"PRODUCT"}};
    const auto factoryType = roster.addType(factory);
    auto product = walkerDef();
    product.categories = {"PRODUCT"};
    product.buildTime = rm::sim::magFromFloat(100.0f);
    product.name = "scout";
    const auto scout = roster.addType(product);
    product.name = "tank";
    const auto tank = roster.addType(product);
    product.name = "engineer";
    const auto engineer = roster.addType(product);
    const auto first = roster.add(factoryType, 40.0f, 40.0f, 0, 100.0f);
    const auto second = roster.add(factoryType, 80.0f, 40.0f, 0, 100.0f);
    auto armies = rm::sim::freeForAll(2);
    const auto players = rm::sim::onePlayerPerArmy(2, 0);
    std::vector<rm::sim::Construction> building;
    const auto apply = [&](const CommandIssue& issue) {
        return rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                     terrain, [&grid](UnitId) { return &grid; }, roster.rate,
                                     &building);
    };
    const std::array products{scout, tank, engineer, tank};
    for (std::uint32_t i = 0; i < products.size(); ++i) {
        REQUIRE(apply({.source = 0, .id = rm::commandId(0, i), .kind = CommandKind::Build,
                       .queued = i != 0, .units = {first, second}, .buildType = products[i]}));
    }
    const auto active = rm::commandId(0, 0);
    const auto firstTank = rm::commandId(0, 1);
    const auto selected = rm::commandId(0, 2);
    const auto lastTank = rm::commandId(0, 3);
    const auto& queue = roster.store.orders()[first.index];
    const auto& sibling = roster.store.orders()[second.index].entries();
    const rm::sim::Match match{.armies = armies, .economies = {}, .passability = {},
                               .commandersEver = {}};
    const auto before = rm::sim::hashMatch(roster.store, match);
    CommandIssue advance{.source = 0, .id = rm::commandId(0, 4),
                         .kind = CommandKind::AdvanceFactoryBuild, .units = {first},
                         .cancelCommandId = selected};

    SECTION("active, first pending, stale and unauthorized requests change nothing") {
        for (auto target : {active, firstTank, rm::commandId(0, 99), rm::kInvalidCommandId}) {
            advance.cancelCommandId = target;
            CHECK_FALSE(apply(advance));
        }
        advance.cancelCommandId = selected;
        advance.source = 1;
        advance.player = 1;
        advance.id = rm::commandId(1, 0);
        CHECK_FALSE(apply(advance));
        CHECK(rm::sim::hashMatch(roster.store, match) == before);
        return;
    }

    SECTION("one adjacent swap preserves identities and drives actual completion") {
        const auto serial = roster.store.nextCommandSerial();
        REQUIRE(apply(advance).accepted == std::vector{first});
        CHECK(roster.store.nextCommandSerial() == serial);
        CHECK(rm::sim::hashMatch(roster.store, match) != before);
        REQUIRE(queue.size() == 4);
        REQUIRE(queue.active());
        CHECK(queue.active()->payload().id == active);
        CHECK(queue.entries()[1].payload().id == selected);
        CHECK(queue.entries()[2].payload().id == firstTank);
        CHECK(queue.entries()[3].payload().id == lastTank);
        REQUIRE(sibling.size() == 4);
        CHECK(&queue.entries()[1].payload() == &sibling[2].payload());
        CHECK(&queue.entries()[2].payload() == &sibling[1].payload());

        // Only the sibling can still advance this shared build.
        advance.id = rm::commandId(0, 5);
        advance.units = {second, first, second};
        CHECK(apply(advance).accepted == std::vector{second});
        CHECK(sibling[1].payload().id == selected);
        REQUIRE(apply({.source = 0, .id = rm::commandId(0, 6),
                       .kind = CommandKind::CancelFactoryBuild, .units = {first},
                       .cancelCommandId = firstTank}));
        REQUIRE(queue.size() == 3);
        CHECK(queue.entries()[2].payload().id == lastTank);
        CHECK(sibling[2].payload().id == firstTank);

        const std::array grids{&grid, &grid, &grid, &grid};
        std::vector<rm::sim::Construction> finished;
        for (auto expected : {active, selected, lastTank}) {
            REQUIRE(queue.active());
            CHECK(queue.active()->payload().id == expected);
            auto* work = rm::sim::activeConstruction(building, first);
            REQUIRE(work);
            work->buildTimeRemaining = rm::sim::magFromFloat(0.5f);
            (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids,
                                         roster.rate, &building, nullptr, nullptr, &finished);
        }
        REQUIRE(finished.size() == 3);
        CHECK(finished[0].blueprintIndex == scout);
        CHECK(finished[1].blueprintIndex == engineer);
        CHECK(finished[2].blueprintIndex == tank);
        CHECK(queue.empty());
        CHECK(sibling.size() == 4);
    }
}

TEST_CASE("factory repeat consumes a shared count before cycling mobile production") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    factoryDef.buildableCategory = {{"PRODUCT"}};
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);
    rm::unitdef::UnitDef productDef = walkerDef();
    productDef.name = "product";
    productDef.categories = {"PRODUCT"};
    productDef.buildTime = rm::sim::magFromFloat(100.0f);
    const rm::UnitTypeIndex productType = roster.addType(productDef);
    const UnitId factory = roster.add(factoryType, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};
    std::vector<rm::sim::Construction> building;

    const CommandIssue first{.source = 0,
                             .id = rm::commandId(0, 41),
                               .player = 0,
                               .kind = CommandKind::Build,
                               .units = {factory},
                               .buildType = productType,
                               .count = 2};
    REQUIRE(rm::sim::applyCommand(first, roster.store, roster.catalog, players, armies, terrain,
                                  [&grid](UnitId) { return &grid; }, roster.rate, &building));
    REQUIRE(rm::sim::applyCommand(
        Command{.kind = CommandKind::Build,
                .queued = true,
                .unit = factory,
                .buildType = productType},
        roster.store, roster.catalog, players, armies, terrain, grid, roster.rate, &building));
    const rm::CommandId repeated = roster.store.orders()[factory.index].current()->payload().id;
    rm::sim::CommandBuffer input;
    REQUIRE(input.submit(CommandIssue{.source = 0,
                                      .player = 0,
                                      .kind = CommandKind::ToggleFactoryRepeat,
                                      .units = {factory}},
                         roster.store));
    const std::vector<CommandIssue> repeatToggle =
        input.take(0, rm::sim::CommandPhase::PreTick);
    REQUIRE(repeatToggle.size() == 1);
    REQUIRE(rm::sim::applyCommand(repeatToggle.front(), roster.store, roster.catalog, players,
                                  armies, terrain, [&grid](UnitId) { return &grid; }, roster.rate));
    REQUIRE(roster.store.factoryRepeat(factory));

    // The first completion consumes one member of the shared repeat batch. It stays ahead of
    // the follower to start its final repetition rather than cycling early.
    building.front().buildTimeRemaining = rm::sim::Mag{};
    CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                  &building)
          == 1);
    const std::deque<rm::sim::QueuedCommand>& queue = roster.store.orders()[factory.index].entries();
    REQUIRE(queue.size() == 2);
    CHECK(queue.front().payload().id == repeated);
    CHECK(queue.back().payload().id != repeated);
    CHECK(roster.store.liveCommand(repeated)->remainingCount == 1);
    CHECK(roster.store.liveCommand(repeated)->originalCount == 2);
    REQUIRE(roster.store.orders()[factory.index].active() != nullptr);
    CHECK(roster.store.orders()[factory.index].active()->payload().id == repeated);

    // The final completion restores the original count and rotates the repeat behind its
    // follower, where the next dispatch can start that follower normally.
    building.back().buildTimeRemaining = rm::sim::Mag{};
    CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                  &building)
          == 1);
    REQUIRE(queue.size() == 2);
    CHECK(queue.front().payload().id != repeated);
    CHECK(queue.back().payload().id == repeated);
    CHECK(roster.store.liveCommand(repeated)->remainingCount
          == roster.store.liveCommand(repeated)->originalCount);
    CHECK(roster.store.liveCommand(repeated)->originalCount == 2);
    REQUIRE(roster.store.orders()[factory.index].active() != nullptr);
    CHECK(roster.store.orders()[factory.index].active()->payload().id != repeated);

    // Turning repeat back off does not change the ordinary completion path.
    REQUIRE(input.submit(CommandIssue{.source = 0,
                                      .player = 0,
                                      .kind = CommandKind::ToggleFactoryRepeat,
                                      .units = {factory}},
                         roster.store));
    const std::vector<CommandIssue> repeatToggleOff =
        input.take(0, rm::sim::CommandPhase::PreTick);
    REQUIRE(repeatToggleOff.size() == 1);
    REQUIRE(rm::sim::applyCommand(repeatToggleOff.front(), roster.store, roster.catalog, players,
                                  armies, terrain, [&grid](UnitId) { return &grid; }, roster.rate));
    REQUIRE_FALSE(roster.store.factoryRepeat(factory));
    building.back().buildTimeRemaining = rm::sim::Mag{};
    CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building)
          == 1);
    REQUIRE(roster.store.orders()[factory.index].size() == 1);
    CHECK(roster.store.orders()[factory.index].current()->payload().id == repeated);

    building.back().buildTimeRemaining = rm::sim::Mag{};
    CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building)
          == 1);
    REQUIRE(roster.store.orders()[factory.index].active() != nullptr);
    CHECK(roster.store.orders()[factory.index].active()->payload().id == repeated);
    CHECK(roster.store.liveCommand(repeated)->remainingCount == 1);

    building.back().buildTimeRemaining = rm::sim::Mag{};
    CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building)
          == 0);
    CHECK(roster.store.orders()[factory.index].empty());
}

TEST_CASE("one factory finishing a grouped build leaves its sibling factory's order owned") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    factoryDef.buildableCategory = {{"PRODUCT"}};
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);
    rm::unitdef::UnitDef productDef = walkerDef();
    productDef.name = "product";
    productDef.categories = {"PRODUCT"};
    productDef.buildTime = rm::sim::magFromFloat(100.0f);
    const rm::UnitTypeIndex productType = roster.addType(productDef);
    const UnitId first = roster.add(factoryType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId second = roster.add(factoryType, 80.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};
    std::vector<rm::sim::Construction> building;

    const CommandIssue grouped{.source = 0,
                               .id = rm::commandId(0, 51),
                               .player = 0,
                               .kind = CommandKind::Build,
                               .units = {second, first},
                               .buildType = productType};
    REQUIRE(rm::sim::applyCommand(grouped, roster.store, roster.catalog, players, armies,
                                  terrain, [&grid](UnitId) { return &grid; }, roster.rate,
                                  &building));
    REQUIRE(building.size() == 2);
    const auto firstWork = std::ranges::find(building, first, &rm::sim::Construction::builder);
    REQUIRE(firstWork != building.end());
    firstWork->buildTimeRemaining = rm::sim::Mag{};

    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building);

    CHECK(roster.store.orders()[first.index].empty());
    REQUIRE(roster.store.orders()[second.index].active() != nullptr);
    CHECK(roster.store.orders()[second.index].active()->payload().id == grouped.id);
    const std::shared_ptr<rm::sim::SharedCommand> shared = roster.store.liveCommand(grouped.id);
    REQUIRE(shared != nullptr);
    CHECK(shared->units == std::vector{first, second});
    CHECK(shared->remainingCount == 1);
}

TEST_CASE("a guarding factory reserves one shared build and finishes it without consuming twice") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    factoryDef.buildableCategory = {{"PRODUCT"}};
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);
    rm::unitdef::UnitDef productDef = walkerDef();
    productDef.name = "product";
    productDef.categories = {"PRODUCT"};
    productDef.buildTime = rm::sim::magFromFloat(100.0f);
    const rm::UnitTypeIndex productType = roster.addType(productDef);
    const UnitId guard = roster.add(factoryType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId guardee = roster.add(factoryType, 44.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};
    std::vector<rm::sim::Construction> building;

    const CommandIssue build{.source = 0,
                             .id = rm::commandId(0, 61),
                             .player = 0,
                             .kind = CommandKind::Build,
                             .units = {guardee},
                             .buildType = productType,
                             .count = 2};
    REQUIRE(rm::sim::applyCommand(build, roster.store, roster.catalog, players, armies, terrain,
                                  [&grid](UnitId) { return &grid; }, roster.rate, &building));
    const CommandIssue assist{.source = 0,
                              .id = rm::commandId(0, 62),
                              .player = 0,
                              .kind = CommandKind::Assist,
                              .units = {guard},
                              .target = guardee};
    REQUIRE(rm::sim::applyCommand(assist, roster.store, roster.catalog, players, armies, terrain,
                                  [&grid](UnitId) { return &grid; }, roster.rate, &building));
    const rm::CommandSerial serialAfterInputs = roster.store.nextCommandSerial();
    const std::uint32_t counterAfterInputs = roster.store.nextCommandCounter(0);

    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building);

    REQUIRE(building.size() == 2);
    const auto mirrored = std::ranges::find(building, guard, &rm::sim::Construction::builder);
    REQUIRE(mirrored != building.end());
    CHECK(mirrored->blueprintIndex == productType);
    REQUIRE(roster.store.orders()[guard.index].active() != nullptr);
    CHECK(roster.store.orders()[guard.index].active()->kind() == CommandKind::Assist);
    REQUIRE(roster.store.orders()[guardee.index].active() != nullptr);
    CHECK(roster.store.orders()[guardee.index].active()->payload().id == build.id);
    REQUIRE(roster.store.liveCommand(build.id) != nullptr);
    CHECK(roster.store.liveCommand(build.id)->remainingCount == 1);
    CHECK(roster.store.nextCommandSerial() == serialAfterInputs);
    CHECK(roster.store.nextCommandCounter(0) == counterAfterInputs);

    mirrored->buildTimeRemaining = rm::sim::Mag{};
    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building);
    REQUIRE(roster.store.liveCommand(build.id) != nullptr);
    CHECK(roster.store.liveCommand(build.id)->remainingCount == 1);
    CHECK(roster.store.nextCommandSerial() == serialAfterInputs);
    CHECK(roster.store.nextCommandCounter(0) == counterAfterInputs);

    // Repeat makes the otherwise ineligible lone head available to the guarding factory. Its
    // batch count is restored and the guardee's own active construction remains attached.
    REQUIRE(roster.store.setFactoryRepeat(guardee, true));
    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building);
    REQUIRE(building.size() == 3);
    CHECK(building.back().builder == guard);
    CHECK(roster.store.liveCommand(build.id)->remainingCount == 2);
    REQUIRE(roster.store.orders()[guardee.index].active() != nullptr);
    CHECK(roster.store.orders()[guardee.index].active()->payload().id == build.id);
    CHECK(roster.store.nextCommandSerial() == serialAfterInputs);
    CHECK(roster.store.nextCommandCounter(0) == counterAfterInputs);

    // The child build owns its remaining lifetime. Losing the guarded unit ends Assist only
    // after that child is done; it must not strand an upkeep-charging construction.
    rm::sim::Construction& inFlightMirror = building.back();
    const rm::sim::Mag beforeTargetDeath = inFlightMirror.buildTimeRemaining;
    roster.store.kill(guardee);
    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building);
    CHECK(inFlightMirror.buildTimeRemaining < beforeTargetDeath);
    REQUIRE(roster.store.orders()[guard.index].active() != nullptr);
    CHECK(roster.store.orders()[guard.index].active()->kind() == CommandKind::Assist);
}
TEST_CASE("a Guard-kind factory mirror survives its guardee until the child is done") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    factoryDef.buildableCategory = {{"PRODUCT"}};
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);
    rm::unitdef::UnitDef productDef = walkerDef();
    productDef.name = "product";
    productDef.categories = {"PRODUCT"};
    productDef.buildTime = rm::sim::magFromFloat(100.0f);
    const rm::UnitTypeIndex productType = roster.addType(productDef);
    const UnitId guard = roster.add(factoryType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId guardee = roster.add(factoryType, 44.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};
    std::vector<rm::sim::Construction> building;
    const CommandIssue build{.source = 0,
                             .id = rm::commandId(0, 61),
                             .player = 0,
                             .kind = CommandKind::Build,
                             .units = {guardee},
                             .buildType = productType,
                             .count = 2};
    REQUIRE(rm::sim::applyCommand(build, roster.store, roster.catalog, players, armies, terrain,
                                  [&grid](UnitId) { return &grid; }, roster.rate, &building));
    const CommandIssue guardOrder{.source = 0,
                                  .id = rm::commandId(0, 62),
                                  .player = 0,
                                  .kind = CommandKind::Guard,
                                  .units = {guard},
                                  .target = guardee};
    REQUIRE(rm::sim::applyCommand(guardOrder, roster.store, roster.catalog, players, armies,
                                  terrain, [&grid](UnitId) { return &grid; }, roster.rate,
                                  &building));
    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building);
    REQUIRE(building.size() == 2);
    rm::sim::Construction& inFlightMirror =
        *std::ranges::find(building, guard, &rm::sim::Construction::builder);
    const rm::sim::Mag beforeTargetDeath = inFlightMirror.buildTimeRemaining;
    roster.store.kill(guardee);
    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building);
    CHECK(inFlightMirror.buildTimeRemaining < beforeTargetDeath);
    REQUIRE(roster.store.orders()[guard.index].active() != nullptr);
    CHECK(roster.store.orders()[guard.index].active()->kind() == CommandKind::Guard);
}

TEST_CASE("factory guard skips a singleton head and locally takes the queued build behind it") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    factoryDef.buildableCategory = {{"PRODUCT"}};
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);
    rm::unitdef::UnitDef firstProduct = walkerDef();
    firstProduct.name = "first-product";
    firstProduct.categories = {"PRODUCT"};
    firstProduct.buildTime = rm::sim::magFromFloat(100.0f);
    const rm::UnitTypeIndex firstType = roster.addType(firstProduct);
    rm::unitdef::UnitDef queuedProduct = firstProduct;
    queuedProduct.name = "queued-product";
    const rm::UnitTypeIndex queuedType = roster.addType(queuedProduct);
    const UnitId guard = roster.add(factoryType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId guardee = roster.add(factoryType, 44.0f, 40.0f, 0, 100.0f);
    const UnitId peer = roster.add(factoryType, 80.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid, &grid};
    std::vector<rm::sim::Construction> building;
    const auto apply = [&](const CommandIssue& issue) {
        return rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                     terrain, [&grid](UnitId) { return &grid; }, roster.rate,
                                     &building);
    };

    const CommandIssue current{.source = 0,
                               .id = rm::commandId(0, 71),
                               .player = 0,
                               .kind = CommandKind::Build,
                               .units = {guardee},
                               .buildType = firstType};
    const CommandIssue queued{.source = 0,
                              .id = rm::commandId(0, 72),
                              .player = 0,
                              .kind = CommandKind::Build,
                              .queued = true,
                              .units = {peer, guardee},
                              .buildType = queuedType};
    const CommandIssue assist{.source = 0,
                              .id = rm::commandId(0, 73),
                              .player = 0,
                              .kind = CommandKind::Assist,
                              .units = {guard},
                              .target = guardee};
    REQUIRE(apply(current));
    REQUIRE(apply(queued));
    REQUIRE(apply(assist));

    bool repeating = false;
    SECTION("with repeat disabled") {}
    SECTION("with repeat enabled") {
        repeating = true;
        REQUIRE(roster.store.setFactoryRepeat(guardee, true));
    }

    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building);

    REQUIRE(roster.store.orders()[guardee.index].size() == (repeating ? 2 : 1));
    CHECK(roster.store.orders()[guardee.index].current()->payload().id == current.id);
    REQUIRE(roster.store.commandIdLive(queued.id));
    REQUIRE(roster.store.orders()[peer.index].active() != nullptr);
    CHECK(roster.store.orders()[peer.index].active()->payload().id == queued.id);
    const std::shared_ptr<rm::sim::SharedCommand> shared = roster.store.liveCommand(queued.id);
    REQUIRE(shared != nullptr);
    CHECK(shared->units == std::vector{guardee, peer});
    CHECK(shared->remainingCount == 1);
    REQUIRE(building.size() == 3);
    const auto mirrored = std::ranges::find(building, guard, &rm::sim::Construction::builder);
    REQUIRE(mirrored != building.end());
    CHECK(mirrored->blueprintIndex == queuedType);
}

TEST_CASE("a guarding factory builds its own queued product before the guardee's") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    factoryDef.buildableCategory = {{"PRODUCT"}};
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);
    rm::unitdef::UnitDef ownProduct = walkerDef();
    ownProduct.name = "own-product";
    ownProduct.categories = {"PRODUCT"};
    ownProduct.buildTime = rm::sim::magFromFloat(100.0f);
    const rm::UnitTypeIndex ownProductType = roster.addType(ownProduct);
    rm::unitdef::UnitDef guardedProduct = ownProduct;
    guardedProduct.name = "guarded-product";
    const rm::UnitTypeIndex guardedProductType = roster.addType(guardedProduct);
    const UnitId guard = roster.add(factoryType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId guardee = roster.add(factoryType, 44.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid, &grid};
    std::vector<rm::sim::Construction> building;
    const auto apply = [&](const CommandIssue& issue) {
        return rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                     terrain, [&grid](UnitId) { return &grid; }, roster.rate,
                                     &building);
    };
    const CommandIssue assist{.source = 0, .id = rm::commandId(0, 81), .player = 0,
                              .kind = CommandKind::Assist, .units = {guard}, .target = guardee};
    const CommandIssue own{.source = 0,
                           .id = rm::commandId(0, 82),
                           .player = 0,
                           .kind = CommandKind::Build,
                           .queued = true,
                           .units = {guard},
                           .buildType = ownProductType};
    const CommandIssue guarded{.source = 0,
                               .id = rm::commandId(0, 83),
                               .player = 0,
                               .kind = CommandKind::Build,
                               .units = {guardee},
                               .buildType = guardedProductType};
    REQUIRE(apply(assist));
    REQUIRE(apply(own));
    REQUIRE(apply(guarded));
    const std::shared_ptr<rm::sim::SharedCommand> ownPayload = roster.store.liveCommand(own.id);
    const std::shared_ptr<rm::sim::SharedCommand> guardedPayload =
        roster.store.liveCommand(guarded.id);
    REQUIRE(ownPayload != nullptr);
    REQUIRE(guardedPayload != nullptr);
    const rm::CommandSerial serialAfterInputs = roster.store.nextCommandSerial();
    const std::uint32_t counterAfterInputs = roster.store.nextCommandCounter(0);

    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building);

    REQUIRE(building.size() == 2);
    const auto ownWork = std::ranges::find(building, guard, &rm::sim::Construction::builder);
    REQUIRE(ownWork != building.end());
    CHECK(ownWork->blueprintIndex == ownProductType);
    REQUIRE(roster.store.orders()[guard.index].active() != nullptr);
    CHECK(&roster.store.orders()[guard.index].active()->payload() != ownPayload.get());
    CHECK(roster.store.orders()[guard.index].active()->kind() == CommandKind::Assist);
    CHECK(roster.store.orders()[guard.index].entries().back().payload().id == own.id);
    CHECK(roster.store.liveCommand(own.id) == ownPayload);
    CHECK(ownPayload->id == own.id);
    REQUIRE(roster.store.orders()[guardee.index].active() != nullptr);
    CHECK(roster.store.orders()[guardee.index].active()->payload().id == guarded.id);
    CHECK(roster.store.liveCommand(guarded.id) == guardedPayload);
    CHECK(guardedPayload->remainingCount == 1);
    CHECK(roster.store.nextCommandSerial() == serialAfterInputs);
    CHECK(roster.store.nextCommandCounter(0) == counterAfterInputs);
}

TEST_CASE("a guarding factory retires its own queued build through normal count and repeat") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    factoryDef.buildableCategory = {{"PRODUCT"}};
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);
    rm::unitdef::UnitDef product = walkerDef();
    product.name = "product";
    product.categories = {"PRODUCT"};
    product.buildTime = rm::sim::magFromFloat(100.0f);
    const rm::UnitTypeIndex productType = roster.addType(product);
    const UnitId guard = roster.add(factoryType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId guardee = roster.add(factoryType, 44.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};
    std::vector<rm::sim::Construction> building;
    const auto apply = [&](const CommandIssue& issue) {
        return rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                     terrain, [&grid](UnitId) { return &grid; }, roster.rate,
                                     &building);
    };
    const CommandIssue assist{.source = 0, .id = rm::commandId(0, 91), .player = 0,
                              .kind = CommandKind::Assist, .units = {guard}, .target = guardee};
    const CommandIssue own{.source = 0,
                           .id = rm::commandId(0, 92),
                           .player = 0,
                           .kind = CommandKind::Build,
                           .queued = true,
                           .units = {guard},
                           .buildType = productType,
                           .count = 1};
    REQUIRE(apply(assist));
    REQUIRE(apply(own));
    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building);
    const auto ownWork = std::ranges::find(building, guard, &rm::sim::Construction::builder);
    REQUIRE(ownWork != building.end());
    // Leave one sub-tick of work: `activeConstruction` only returns UNFINISHED records, so the
    // completion ladder runs only when `advanceConstruction` itself lands the beat on zero —
    // which is also the only way it ever runs in a live match.
    ownWork->buildTimeRemaining = rm::sim::magFromFloat(0.5);

    bool repeating = false;
    SECTION("without repeat") {}
    SECTION("with repeat") {
        repeating = true;
        REQUIRE(roster.store.setFactoryRepeat(guard, true));
    }

    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building);

    // The ordinary dispatcher ladder (`C-211`): a final-count completion removes the entry,
    // unless factory repeat restores the batch and cycles it behind the retained Assist head.
    REQUIRE(roster.store.orders()[guard.index].active() != nullptr);
    CHECK(roster.store.orders()[guard.index].active()->kind() == CommandKind::Assist);
    if (repeating) {
        const std::shared_ptr<rm::sim::SharedCommand> ownPayload =
            roster.store.liveCommand(own.id);
        REQUIRE(ownPayload != nullptr);
        CHECK(ownPayload->remainingCount == ownPayload->originalCount);
        CHECK(roster.store.orders()[guard.index].size() == 2);
    } else {
        CHECK(roster.store.liveCommand(own.id) == nullptr);
        CHECK(roster.store.orders()[guard.index].size() == 1);
    }
}

TEST_CASE("a guarding factory completion retires the first of identical own builds") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    factoryDef.buildableCategory = {{"PRODUCT"}};
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);
    rm::unitdef::UnitDef product = walkerDef();
    product.name = "product";
    product.categories = {"PRODUCT"};
    product.buildTime = rm::sim::magFromFloat(100.0f);
    const rm::UnitTypeIndex productType = roster.addType(product);
    const UnitId guard = roster.add(factoryType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId guardee = roster.add(factoryType, 44.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};
    std::vector<rm::sim::Construction> building;
    const auto apply = [&](const CommandIssue& issue) {
        return rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                     terrain, [&grid](UnitId) { return &grid; }, roster.rate,
                                     &building);
    };
    const CommandIssue assist{.source = 0, .id = rm::commandId(0, 101), .player = 0,
                              .kind = CommandKind::Assist, .units = {guard}, .target = guardee};
    const CommandIssue first{.source = 0,
                             .id = rm::commandId(0, 102),
                             .player = 0,
                             .kind = CommandKind::Build,
                             .queued = true,
                             .units = {guard},
                             .buildType = productType};
    const CommandIssue second{.source = 0,
                              .id = rm::commandId(0, 103),
                              .player = 0,
                              .kind = CommandKind::Build,
                              .queued = true,
                              .units = {guard},
                              .buildType = productType};
    REQUIRE(apply(assist));
    REQUIRE(apply(first));
    REQUIRE(apply(second));
    REQUIRE(roster.store.orders()[guard.index].active() != nullptr);
    CHECK(roster.store.orders()[guard.index].active()->kind() == CommandKind::Assist);

    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building);
    const auto started = std::ranges::find(building, guard, &rm::sim::Construction::builder);
    REQUIRE(started != building.end());
    started->buildTimeRemaining = rm::sim::magFromFloat(0.5f);

    SECTION("a pending product cannot pass the build running behind Guard") {
        CHECK_FALSE(apply({.source = 0, .id = rm::commandId(0, 104),
                           .kind = CommandKind::AdvanceFactoryBuild, .units = {guard},
                           .cancelCommandId = second.id}));
        CHECK(roster.store.orders()[guard.index].entries().back().payload().id == second.id);
    }

    SECTION("without repeat") {
        (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                     &building);

        const std::deque<rm::sim::QueuedCommand>& entries =
            roster.store.orders()[guard.index].entries();
        REQUIRE(entries.size() == 2);
        CHECK(entries[0].kind() == CommandKind::Assist);
        CHECK(entries[1].payload().id == second.id);
        CHECK_FALSE(roster.store.commandIdLive(first.id));
    }

    SECTION("with repeat") {
        REQUIRE(roster.store.setFactoryRepeat(guard, true));
        (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                     &building);

        const std::deque<rm::sim::QueuedCommand>& entries =
            roster.store.orders()[guard.index].entries();
        REQUIRE(entries.size() == 3);
        CHECK(entries[0].kind() == CommandKind::Assist);
        CHECK(entries[1].payload().id == second.id);
        CHECK(entries[2].payload().id == first.id);
    }
}

TEST_CASE("factory repeat toggles through a logged semantic issue and replays") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.categories = {"FACTORY"};
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const auto makeRoster = [&] {
        rm::test::Roster roster;
        const UnitId factory = roster.add(roster.addType(factoryDef), 40.0f, 40.0f, 0, 100.0f);
        return std::pair{std::move(roster), factory};
    };

    auto [live, factory] = makeRoster();
    rm::sim::CommandBuffer input;
    REQUIRE(input.submit(CommandIssue{.tick = 7,
                                      .source = 0,
                                      .player = 0,
                                      .kind = CommandKind::ToggleFactoryRepeat,
                                      .units = {factory}},
                         live.store));
    std::vector<CommandIssue> due = input.take(7, rm::sim::CommandPhase::PreTick);
    REQUIRE(due.size() == 1);
    const rm::sim::ApplyCommandResult accepted = rm::sim::applyCommand(
        due.front(), live.store, live.catalog, players, armies, terrain,
        [&grid](UnitId) { return &grid; }, live.rate);
    due.front().units = accepted.accepted;
    rm::sim::CommandLog log;
    REQUIRE(log.record(due.front()));
    CHECK(live.store.factoryRepeat(factory));

    auto [replay, replayFactory] = makeRoster();
    rm::sim::CommandBuffer replayInput;
    REQUIRE(replayInput.submit(log.all().front(), replay.store));
    const std::vector<CommandIssue> replayed =
        replayInput.take(7, rm::sim::CommandPhase::PreTick);
    REQUIRE(replayed.size() == 1);
    CHECK(rm::sim::applyCommand(replayed.front(), replay.store, replay.catalog, players, armies,
                                terrain, [&grid](UnitId) { return &grid; }, replay.rate));
    CHECK(replay.store.factoryRepeat(replayFactory));
}

TEST_CASE("factory repeat state contributes to the match hash") {
    rm::test::Roster disabled;
    rm::test::Roster enabled;
    const rm::UnitTypeIndex disabledType = disabled.addType(walkerDef());
    const rm::UnitTypeIndex enabledType = enabled.addType(walkerDef());
    const UnitId disabledUnit = disabled.add(disabledType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId enabledUnit = enabled.add(enabledType, 40.0f, 40.0f, 0, 100.0f);
    REQUIRE(disabledUnit == enabledUnit);
    REQUIRE(enabled.store.setFactoryRepeat(enabledUnit, true));

    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const rm::sim::Match match{.armies = armies,
                               .economies = {},
                               .passability = {},
                               .commandersEver = {}};
    CHECK(rm::sim::hashMatch(disabled.store, match) != rm::sim::hashMatch(enabled.store, match));
}

TEST_CASE("a queued immobile structure falls back to its builder grid") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid open =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    const rm::sim::PassabilityGrid empty;

    rm::test::Roster roster;
    rm::unitdef::UnitDef engineerDef = walkerDef();
    engineerDef.buildRate = 10.0f;
    engineerDef.buildableCategory = {{"TESTSTRUCTURE"}};
    const rm::UnitTypeIndex engineerType = roster.addType(engineerDef);

    rm::unitdef::UnitDef structureDef;
    structureDef.name = "structure";
    structureDef.categories = {"TESTSTRUCTURE"};
    structureDef.collisionRadiusElmos = 8.0f;
    const rm::UnitTypeIndex structureType = roster.addType(structureDef);

    const UnitId engineer = roster.add(engineerType, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    std::vector<rm::sim::Construction> building;

    REQUIRE(rm::sim::applyCommand(moveTo(200.0f, 40.0f, engineer), roster.store,
                                  roster.catalog, players, armies, terrain, open, roster.rate,
                                  &building));
    const Command build{.tick = 0,
                        .player = 0,
                        .kind = CommandKind::Build,
                        .queued = true,
                        .unit = engineer,
                        .targetX = rm::sim::fxFromFloat(70.0f),
                        .targetZ = rm::sim::fxFromFloat(40.0f),
                        .buildType = structureType};
    REQUIRE(rm::sim::applyCommand(build, roster.store, roster.catalog, players, armies,
                                  terrain, open, roster.rate, &building));

    roster.store.motion()[engineer.index].moving = false;
    const std::vector<const rm::sim::PassabilityGrid*> grids{&open, &empty};
    CHECK(rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building)
          == 1);
    REQUIRE(building.size() == 1);
    CHECK(building.front().blueprintIndex == structureType);
}

TEST_CASE("an aircraft flies directly across a map no ground unit can route") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid closed =
        rm::sim::buildPassability(field, 1.0e6f, 60.0f, 0.0f);

    rm::test::Roster roster;
    rm::unitdef::UnitDef aircraft = walkerDef();
    aircraft.motion = rm::unitdef::MotionType::Air;
    const rm::UnitTypeIndex type = roster.addType(aircraft);
    const UnitId flyer = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&closed};

    REQUIRE(rm::sim::applyCommand(moveTo(400.0f, 400.0f, flyer), roster.store,
                                  roster.catalog, players, armies, terrain, closed, roster.rate));
    CHECK(roster.store.motion()[flyer.index].path.empty());

    rm::sim::Match match{.armies = armies, .economies = {}, .passability = grids,
                         .commandersEver = {}};
    for (int tick = 0; tick < 600 && !roster.store.orders()[flyer.index].empty(); ++tick) {
        (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain, roster.rate);
    }
    CHECK(roster.store.orders()[flyer.index].empty());
    CHECK(rm::sim::fxToFloat(roster.store.transforms()[flyer.index].x) > 350.0f);
    CHECK(rm::sim::fxToFloat(roster.store.transforms()[flyer.index].z) > 350.0f);
    CHECK(roster.store.transforms()[flyer.index].y == rm::sim::kAirClearanceElmos);
}
TEST_CASE("a stop aborts a landing flyer back to loiter", "[air][stop]") {
    // `C-222`: `Stop()` puts `targetLayer` back to `LAYER_Air`, so stopping an
    // aircraft aborts the landing commit — it loiters where it is and the
    // auto-land timer re-commits the descent, instead of flying on to the
    // retired order's site.
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    rm::unitdef::UnitDef aircraft = walkerDef();
    aircraft.motion = rm::unitdef::MotionType::Air;
    const rm::UnitTypeIndex type = roster.addType(aircraft);
    const UnitId flyer = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    rm::sim::MoveState& flight = roster.motion(flyer);
    flight.canFly = true;
    flight.airborne = true;
    flight.airState = rm::sim::MoveState::AirState::Down;
    flight.moving = false;
    flight.altitudeRef = rm::sim::Fx::fromInt(80);
    flight.idleLandThreshold = 10;
    flight.destinationX = rm::sim::fxFromFloat(700.0f);
    flight.destinationZ = rm::sim::fxFromFloat(700.0f);
    roster.transform(flyer).y = rm::sim::Fx::fromInt(40);

    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    std::vector<rm::sim::Construction> building;
    const Command stop{.kind = CommandKind::Stop, .unit = flyer};
    REQUIRE(rm::sim::startCommand(stop, roster.store, roster.catalog, terrain, grid,
                                  roster.rate, &building, nullptr, nullptr, armies));

    CHECK(flight.airState == rm::sim::MoveState::AirState::Top);
    CHECK(flight.idleTicks == 0);
    const rm::sim::Transform& at = roster.transform(flyer);
    CHECK(flight.destinationX == at.x);
    CHECK(flight.destinationZ == at.z);

    // Still aloft on the next beat: the auto-land timer re-commits the descent,
    // it does not resume it immediately.
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid};
    rm::sim::Match match{.armies = armies, .economies = {}, .passability = grids,
                         .commandersEver = {}};
    (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain, roster.rate);
    CHECK(roster.motion(flyer).airState == rm::sim::MoveState::AirState::Top);
}

TEST_CASE("a winged entity attack enters head-on then tail-chase inside the 30 degree cone") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    rm::unitdef::UnitDef aircraft = fighterDef();
    aircraft.motion = rm::unitdef::MotionType::Air;
    aircraft.airWinged = true;
    const rm::UnitTypeIndex fighterType = roster.addType(aircraft);
    const rm::UnitTypeIndex targetType = roster.addType(walkerDef());
    const UnitId fighter = roster.add(fighterType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId target = roster.add(targetType, 40.0f, 120.0f, 1, 100.0f);
    rm::sim::MoveState& flight = roster.motion(fighter);
    flight.canFly = true;
    flight.airWinged = true;
    flight.airState = rm::sim::MoveState::AirState::Top;
    flight.airMaxSpeedElmosPerSec = rm::sim::Fx::fromInt(160);
    roster.motion(target).airborne = true;
    roster.transform(target).heading = rm::sim::kBradHalfTurn;
    rm::sim::RandomStream random{std::uint32_t{1}};

    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};
    Command attack = moveTo(40.0f, 120.0f, fighter);
    attack.kind = CommandKind::Attack;
    attack.target = target;
    REQUIRE(rm::sim::applyCommand(attack, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));

    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
        nullptr, nullptr, nullptr, nullptr, nullptr, {}, nullptr, nullptr, nullptr, nullptr, &random);
    CHECK(flight.airCombatState == rm::sim::MoveState::AirCombatState::HeadOn);
    CHECK(flight.makingAttackRun());
    CHECK(flight.moving);  // unlike a ground attacker already inside weapon range

    roster.transform(target).heading = 0;
    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
        nullptr, nullptr, nullptr, nullptr, nullptr, {}, nullptr, nullptr, nullptr, nullptr, &random);
    CHECK(flight.airCombatState == rm::sim::MoveState::AirCombatState::TailChase);

    flight.airSustainedTicks = 101;
    flight.airCombatDeadline = 999;
    REQUIRE(rm::sim::applyCommand(attack, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));
    CHECK(flight.airCombatState == rm::sim::MoveState::AirCombatState::None);
    CHECK(flight.airSustainedTicks == 0);
    CHECK(flight.airCombatDeadline == 0);

    roster.store.orders()[fighter.index].clear();
    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
        nullptr, nullptr, nullptr, nullptr, nullptr, {}, nullptr, nullptr, nullptr, nullptr, &random);
    CHECK(flight.airCombatState == rm::sim::MoveState::AirCombatState::None);
    CHECK_FALSE(flight.makingAttackRun());
}
TEST_CASE("a HoverOverAttack flyer holds range instead of running the winged states") {
    // `C-412` (`Air+0x79`, the UAA0310 CZAR): `HoverOverAttack` selects retail's
    // alternate `0x6c4f00` solver path — it reads the flag once and never enters
    // the eight-state machine (`updateWingedAttack`). The CZAR chases through
    // the ordinary range gate instead: out of reach it routes, in reach it
    // holds, and its combat state stays None throughout. Currently fails: the
    // flag is never consulted, so the CZAR runs head-on like a fighter.
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef czar = fighterDef();
    czar.motion = rm::unitdef::MotionType::Air;
    czar.airWinged = true;
    const rm::UnitTypeIndex czarType = roster.addType(czar);
    const rm::UnitTypeIndex targetType = roster.addType(walkerDef());
    const UnitId czarId = roster.add(czarType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId target = roster.add(targetType, 40.0f, 120.0f, 1, 100.0f);
    rm::sim::MoveState& flight = roster.motion(czarId);
    flight.canFly = true;
    flight.airWinged = true;
    flight.airHoverOverAttack = true;
    flight.airState = rm::sim::MoveState::AirState::Top;
    flight.airMaxSpeedElmosPerSec = rm::sim::Fx::fromInt(160);
    rm::sim::RandomStream random{std::uint32_t{1}};
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};
    Command attack = moveTo(40.0f, 120.0f, czarId);
    attack.kind = CommandKind::Attack;
    attack.target = target;
    REQUIRE(rm::sim::applyCommand(attack, roster.store, roster.catalog, players, armies,
                                  terrain, grid, roster.rate));
    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
        nullptr, nullptr, nullptr, nullptr, nullptr, {}, nullptr, nullptr, nullptr, nullptr, &random);
    CHECK(flight.airCombatState == rm::sim::MoveState::AirCombatState::None);
    CHECK_FALSE(flight.makingAttackRun());
}


TEST_CASE("a recycled slot does not inherit the dead unit's route") {
    // The tombstone rule applied to orders. A corpse keeps its arrays so the death blast can
    // read them, so the queue is cleared when something new moves INTO the slot rather than
    // when the old occupant dies. Without that, the next unit spawned would set off along a
    // route it was never given — the same class of bug `UnitId`'s generation exists to stop.
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid = rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId doomed = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};

    CHECK(rm::sim::applyCommand(moveTo(200.0f, 40.0f, doomed), roster.store, roster.catalog,
                                players, armies, terrain, grid, roster.rate, nullptr));
    CHECK(roster.store.orders()[doomed.index].size() == 1);

    roster.store.kill(doomed);
    const UnitId newcomer = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    REQUIRE(newcomer.index == doomed.index);  // the slot, reused
    CHECK(roster.store.orders()[newcomer.index].empty());
}

TEST_CASE("the order queue stops taking shift-clicks at retail's cap, and a plain order still lands") {
    // `kCommandQueueCap`, read out of `Sim::IssueCommand` at `0x006f7e30`-`0x006f7e48`
    // (`C-231` refining `C-214`). The BOUNDARY is the part worth a test: retail compares the
    // element count against `0x1f4` with `jbe`, so a queue already holding 500 still accepts
    // one more and 501 is the ceiling a player can reach. Off by one in either direction and
    // this passes for the wrong reason.
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid = rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);

    rm::test::Roster roster;
    const rm::UnitTypeIndex type = roster.addType(walkerDef());
    const UnitId walker = roster.add(type, 40.0f, 40.0f, 0, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(1);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};

    // Distinct destinations, so nothing is taken for a duplicate and cancelled instead.
    const auto waypoint = [walker](std::size_t nth) {
        return moveTo(60.0f + 30.0f * static_cast<float>(nth), 40.0f, walker, /*queued=*/true);
    };

    for (std::size_t nth = 0; nth < rm::sim::kCommandQueueCap; ++nth) {
        REQUIRE(rm::sim::applyCommand(waypoint(nth), roster.store, roster.catalog, players,
                                      armies, terrain, grid, roster.rate));
    }
    const CommandIssue repeated{
        .source = 0,
        .id = rm::commandId(0, static_cast<std::uint32_t>(rm::sim::kCommandQueueCap)),
        .player = 0,
        .kind = CommandKind::Move,
        .queued = true,
        .units = {walker},
        .targetX = waypoint(rm::sim::kCommandQueueCap).targetX,
        .targetZ = waypoint(rm::sim::kCommandQueueCap).targetZ,
        .count = 1000,
    };
    REQUIRE(rm::sim::applyCommand(repeated, roster.store, roster.catalog, players, armies,
                                  terrain, [&grid](UnitId) { return &grid; }, roster.rate));
    REQUIRE(roster.store.orders()[walker.index].size() == rm::sim::kCommandQueueCap + 1);

    // 501 held, so the next shift-click is refused — and refused means it changed nothing.
    CHECK_FALSE(rm::sim::applyCommand(waypoint(rm::sim::kCommandQueueCap + 1), roster.store,
                                      roster.catalog, players, armies, terrain, grid,
                                      roster.rate));
    CHECK(roster.store.orders()[walker.index].size() == rm::sim::kCommandQueueCap + 1);

    // But an order that CLEARS the queue is exempt, which is what keeps a unit at the cap from
    // becoming uncommandable: retail bypasses the whole test when the clear flag is set.
    CHECK(rm::sim::applyCommand(moveTo(300.0f, 40.0f, walker, /*queued=*/false), roster.store,
                                roster.catalog, players, armies, terrain, grid, roster.rate));
    CHECK(roster.store.orders()[walker.index].size() == 1);
}

TEST_CASE("a guarding commander chases an enemy inside its scan radius instead of assisting") {
    // C-183's ATTACK branch outranks every assist: a guard whose scan (GuardScanRadius,
    // 43 blueprints) covers a hostile acquires through the ordinary path and pursues it
    // while the Assist head stays untouched underneath — no child command, no ids.
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef guardDef;
    guardDef.name = "commander";
    guardDef.categories = {"COMMAND"};
    guardDef.buildRate = 10.0f;
    guardDef.speedElmosPerSecond = 20.0f;
    rm::unitdef::Weapon gun;
    gun.label = "commander gun";
    gun.role = rm::unitdef::WeaponRole::DirectFire;
    gun.targetPriorities = {{"LAND"}};
    gun.damage = rm::sim::magFromFloat(10.0f);
    gun.maxRange = rm::sim::fxFromFloat(100.0f);
    gun.rateOfFire = 1.0f;
    guardDef.weapons.push_back(gun);
    guardDef.guardScanRadiusElmos = rm::sim::fxFromFloat(240.0f);
    const rm::UnitTypeIndex guardType = roster.addType(guardDef);
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);
    rm::unitdef::UnitDef enemyDef;
    enemyDef.name = "enemy";
    enemyDef.categories = {"LAND"};
    const rm::UnitTypeIndex enemyType = roster.addType(enemyDef);
    const UnitId guard = roster.add(guardType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId guardee = roster.add(factoryType, 44.0f, 40.0f, 0, 100.0f);
    const UnitId enemy = roster.add(enemyType, 40.0f, 190.0f, 1, 100.0f);
    (void)enemy;
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid, &grid};
    std::vector<rm::sim::Construction> building;
    const auto apply = [&](const CommandIssue& issue) {
        return rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                     terrain, [&grid](UnitId) { return &grid; }, roster.rate,
                                     &building);
    };
    const CommandIssue assist{.source = 0, .id = rm::commandId(0, 101), .player = 0,
                              .kind = CommandKind::Assist, .units = {guard}, .target = guardee};
    REQUIRE(apply(assist));
    const rm::CommandSerial serialAfterInputs = roster.store.nextCommandSerial();
    const std::uint32_t counterAfterInputs = roster.store.nextCommandCounter(0);

    // The enemy sits 150 elmos out: inside the 240-elmo scan, outside the 100-elmo gun.
    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building, nullptr, nullptr, nullptr, nullptr, armies);

    // Pursuit, not assistance: the guard moves toward the enemy while Assist stays head.
    CHECK(roster.store.motion()[guard.index].moving);
    REQUIRE(roster.store.orders()[guard.index].active() != nullptr);
    CHECK(roster.store.orders()[guard.index].active()->kind() == CommandKind::Assist);
    CHECK(roster.store.orders()[guardee.index].empty());
    CHECK(roster.store.nextCommandSerial() == serialAfterInputs);
    CHECK(roster.store.nextCommandCounter(0) == counterAfterInputs);
}

TEST_CASE("a guarding commander ignores an enemy outside its scan radius") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef guardDef;
    guardDef.name = "commander";
    guardDef.categories = {"COMMAND"};
    guardDef.buildRate = 10.0f;
    guardDef.speedElmosPerSecond = 20.0f;
    rm::unitdef::Weapon gun;
    gun.label = "commander gun";
    gun.role = rm::unitdef::WeaponRole::DirectFire;
    gun.targetPriorities = {{"LAND"}};
    gun.damage = rm::sim::magFromFloat(10.0f);
    gun.maxRange = rm::sim::fxFromFloat(100.0f);
    gun.rateOfFire = 1.0f;
    guardDef.weapons.push_back(gun);
    guardDef.guardScanRadiusElmos = rm::sim::fxFromFloat(240.0f);
    const rm::UnitTypeIndex guardType = roster.addType(guardDef);
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.categories = {"FACTORY"};
    factoryDef.buildRate = 10.0f;
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);
    rm::unitdef::UnitDef enemyDef;
    enemyDef.name = "enemy";
    enemyDef.categories = {"LAND"};
    const rm::UnitTypeIndex enemyType = roster.addType(enemyDef);
    const UnitId guard = roster.add(guardType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId guardee = roster.add(factoryType, 44.0f, 40.0f, 0, 100.0f);
    // 300 elmos out: beyond the scan, so the guard keeps assisting and holds still —
    // the guardee is 8 elmos off, inside assist reach.
    (void)roster.add(enemyType, 40.0f, 340.0f, 1, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid, &grid};
    std::vector<rm::sim::Construction> building;
    const auto apply = [&](const CommandIssue& issue) {
        return rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                     terrain, [&grid](UnitId) { return &grid; }, roster.rate,
                                     &building);
    };
    const CommandIssue assist{.source = 0, .id = rm::commandId(0, 102), .player = 0,
                              .kind = CommandKind::Assist, .units = {guard}, .target = guardee};
    REQUIRE(apply(assist));

    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building, nullptr, nullptr, nullptr, nullptr, armies);

    CHECK_FALSE(roster.store.motion()[guard.index].moving);
    REQUIRE(roster.store.orders()[guard.index].active() != nullptr);
    CHECK(roster.store.orders()[guard.index].active()->kind() == CommandKind::Assist);
}

TEST_CASE("a bingo-fuel air guard holds instead of pursuing", "[guard][fuel]") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef guardDef;
    guardDef.name = "gunship";
    guardDef.speedElmosPerSecond = 20.0f;
    rm::unitdef::Weapon gun;
    gun.label = "gunship gun";
    gun.role = rm::unitdef::WeaponRole::DirectFire;
    gun.targetPriorities = {{"LAND"}};
    gun.damage = rm::sim::magFromFloat(10.0f);
    gun.maxRange = rm::sim::fxFromFloat(100.0f);
    gun.rateOfFire = 1.0f;
    guardDef.weapons.push_back(gun);
    guardDef.guardScanRadiusElmos = rm::sim::fxFromFloat(240.0f);
    const rm::UnitTypeIndex guardType = roster.addType(guardDef);
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.buildRate = 10.0f;
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);
    rm::unitdef::UnitDef enemyDef;
    enemyDef.name = "enemy";
    enemyDef.categories = {"LAND"};
    const rm::UnitTypeIndex enemyType = roster.addType(enemyDef);
    const UnitId guard = roster.add(guardType, 40.0f, 40.0f, 0, 100.0f);
    roster.store.motion()[guard.index].canFly = true;
    roster.store.motion()[guard.index].airborne = true;
    roster.store.motion()[guard.index].fuelRatio = rm::sim::Fx::fromRatio(1, 10);
    const UnitId guardee = roster.add(factoryType, 44.0f, 40.0f, 0, 100.0f);
    // The enemy sits 150 elmos out: inside the 240-elmo scan, outside the 100-elmo
    // gun. A fueled guard would pursue; at a tenth of a tank it holds station so
    // idleness can land it and the ground can refuel it.
    (void)roster.add(enemyType, 40.0f, 190.0f, 1, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid, &grid};
    std::vector<rm::sim::Construction> building;
    const auto apply = [&](const CommandIssue& issue) {
        return rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                     terrain, [&grid](UnitId) { return &grid; }, roster.rate,
                                     &building);
    };
    const CommandIssue guardOrder{.source = 0, .id = rm::commandId(0, 103), .player = 0,
                                  .kind = CommandKind::Guard, .units = {guard}, .target = guardee};
    REQUIRE(apply(guardOrder));

    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building, nullptr, nullptr, nullptr, nullptr, armies);

    CHECK_FALSE(roster.store.motion()[guard.index].moving);
    REQUIRE(roster.store.orders()[guard.index].active() != nullptr);
    CHECK(roster.store.orders()[guard.index].active()->kind() == CommandKind::Guard);
}

TEST_CASE("a fueled air guard pursues like its land twin", "[guard][fuel]") {
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef guardDef;
    guardDef.name = "gunship";
    guardDef.speedElmosPerSecond = 20.0f;
    rm::unitdef::Weapon gun;
    gun.label = "gunship gun";
    gun.role = rm::unitdef::WeaponRole::DirectFire;
    gun.targetPriorities = {{"LAND"}};
    gun.damage = rm::sim::magFromFloat(10.0f);
    gun.maxRange = rm::sim::fxFromFloat(100.0f);
    gun.rateOfFire = 1.0f;
    guardDef.weapons.push_back(gun);
    guardDef.guardScanRadiusElmos = rm::sim::fxFromFloat(240.0f);
    const rm::UnitTypeIndex guardType = roster.addType(guardDef);
    rm::unitdef::UnitDef factoryDef;
    factoryDef.name = "factory";
    factoryDef.buildRate = 10.0f;
    const rm::UnitTypeIndex factoryType = roster.addType(factoryDef);
    rm::unitdef::UnitDef enemyDef;
    enemyDef.name = "enemy";
    enemyDef.categories = {"LAND"};
    const rm::UnitTypeIndex enemyType = roster.addType(enemyDef);
    const UnitId guard = roster.add(guardType, 40.0f, 40.0f, 0, 100.0f);
    roster.store.motion()[guard.index].canFly = true;
    roster.store.motion()[guard.index].airborne = true;
    const UnitId guardee = roster.add(factoryType, 44.0f, 40.0f, 0, 100.0f);
    (void)roster.add(enemyType, 40.0f, 190.0f, 1, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid, &grid};
    std::vector<rm::sim::Construction> building;
    const auto apply = [&](const CommandIssue& issue) {
        return rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                     terrain, [&grid](UnitId) { return &grid; }, roster.rate,
                                     &building);
    };
    const CommandIssue guardOrder{.source = 0, .id = rm::commandId(0, 104), .player = 0,
                                  .kind = CommandKind::Guard, .units = {guard}, .target = guardee};
    REQUIRE(apply(guardOrder));

    (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids, roster.rate,
                                 &building, nullptr, nullptr, nullptr, nullptr, armies);

    CHECK(roster.store.motion()[guard.index].moving);
    REQUIRE(roster.store.orders()[guard.index].active() != nullptr);
    CHECK(roster.store.orders()[guard.index].active()->kind() == CommandKind::Guard);
}

namespace {

// A bingo-fuel guard, its guardee, and a pad: the staging-rung fixture shared by
// the tests below. The pad is a 24-elmo-radius slab of concrete offering
// `dockingSlots` attach points inside `stagingScanRadiusElmos` of itself.
struct StagingScene {
    rm::test::Roster roster;
    rm::sim::PassabilityGrid grid;
    rm::sim::Terrain terrain;
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    std::vector<const rm::sim::PassabilityGrid*> grids;
    std::vector<rm::sim::Construction> building;
    rm::UnitTypeIndex guardType{};
    rm::UnitTypeIndex padType{};
    rm::UnitTypeIndex guardeeType{};

    explicit StagingScene(rm::HeightField field)
        : grid(rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f)), terrain{field},
          grids{&grid, &grid, &grid, &grid} {
        rm::unitdef::UnitDef guardDef;
        guardDef.name = "gunship";
        guardDef.speedElmosPerSecond = 20.0f;
        guardDef.guardScanRadiusElmos = rm::sim::fxFromFloat(240.0f);
        guardType = roster.addType(guardDef);
        rm::unitdef::UnitDef padDef;
        padDef.name = "pad";
        padDef.categories = {"AIRSTAGINGPLATFORM", "STRUCTURE"};
        padDef.collisionRadiusElmos = 24.0f;
        padDef.refuelingMultiplier = 10.0f;
        padDef.stagingScanRadiusElmos = rm::sim::fxFromFloat(400.0f);
        padDef.transport.dockingSlots = 1;
        padType = roster.addType(padDef);
        rm::unitdef::UnitDef factoryDef;
        factoryDef.name = "factory";
        factoryDef.buildRate = 10.0f;
        guardeeType = roster.addType(factoryDef);
    }

    UnitId addGuard(float x, float z) {
        const UnitId guard = roster.add(guardType, x, z, 0, 100.0f);
        roster.store.motion()[guard.index].canFly = true;
        roster.store.motion()[guard.index].airborne = true;
        roster.store.motion()[guard.index].fuelRatio = rm::sim::Fx::fromRatio(1, 10);
        roster.store.motion()[guard.index].fuelDrainPerTick = rm::sim::Fx::fromRatio(1, 100);
        return guard;
    }

    rm::sim::ApplyCommandResult apply(const CommandIssue& issue) {
        rm::sim::PassabilityGrid& g = grid;
        return rm::sim::applyCommand(issue, roster.store, roster.catalog, players, armies,
                                     terrain, [&g](UnitId) { return &g; }, roster.rate,
                                     &building);
    }

    void tick() {
        (void)rm::sim::advanceOrders(roster.store, roster.catalog, terrain, grids,
                                     roster.rate, &building, nullptr, nullptr, nullptr,
                                     nullptr, armies);
    }
};

} // namespace

TEST_CASE("a bingo air guard runs to an allied staging pad in reach", "[guard][airstaging]") {
    StagingScene scene{flatField()};
    const UnitId guard = scene.addGuard(40.0f, 40.0f);
    const UnitId guardee = scene.roster.add(scene.guardeeType, 44.0f, 40.0f, 0, 100.0f);
    const UnitId pad = scene.roster.add(scene.padType, 200.0f, 40.0f, 0, 500.0f);
    REQUIRE(scene.apply(CommandIssue{.source = 0, .id = rm::commandId(0, 1), .player = 0,
                                     .kind = CommandKind::Guard, .units = {guard},
                                     .target = guardee}));

    scene.tick();

    // The C-183 refuel rung outranks the crude hold: the aircraft is MOVING,
    // and the place it is moving to is the pad.
    CHECK(scene.roster.store.motion()[guard.index].moving);
    CHECK(scene.roster.store.motion()[guard.index].destinationX
          == scene.roster.store.transforms()[pad.index].x);
}

TEST_CASE("a bingo air guard holds when every pad is out of reach", "[guard][airstaging]") {
    StagingScene scene{flatField()};
    const UnitId guard = scene.addGuard(40.0f, 40.0f);
    const UnitId guardee = scene.roster.add(scene.guardeeType, 44.0f, 40.0f, 0, 100.0f);
    // 600 elmos out — the pad's own scan radius only reaches 400.
    (void)scene.roster.add(scene.padType, 640.0f, 40.0f, 0, 500.0f);
    REQUIRE(scene.apply(CommandIssue{.source = 0, .id = rm::commandId(0, 2), .player = 0,
                                     .kind = CommandKind::Guard, .units = {guard},
                                     .target = guardee}));

    scene.tick();

    CHECK_FALSE(scene.roster.store.motion()[guard.index].moving);
}

TEST_CASE("a hostile staging pad is not a place to land", "[guard][airstaging]") {
    StagingScene scene{flatField()};
    const UnitId guard = scene.addGuard(40.0f, 40.0f);
    const UnitId guardee = scene.roster.add(scene.guardeeType, 44.0f, 40.0f, 0, 100.0f);
    // Army 1's pad, well inside reach — and useless to army 0.
    (void)scene.roster.add(scene.padType, 60.0f, 40.0f, 1, 500.0f);
    REQUIRE(scene.apply(CommandIssue{.source = 0, .id = rm::commandId(0, 3), .player = 0,
                                     .kind = CommandKind::Guard, .units = {guard},
                                     .target = guardee}));

    scene.tick();

    CHECK_FALSE(scene.roster.store.motion()[guard.index].moving);
}

TEST_CASE("a bingo air guard docks on the pad, refuels at its rate, and relaunches",
          "[guard][airstaging]") {
    StagingScene scene{flatField()};
    // Already hovering over the pad: inside its 24-elmo radius plus the dock reach.
    const UnitId guard = scene.addGuard(48.0f, 40.0f);
    const UnitId guardee = scene.roster.add(scene.guardeeType, 44.0f, 140.0f, 0, 100.0f);
    const UnitId pad = scene.roster.add(scene.padType, 40.0f, 40.0f, 0, 500.0f);
    REQUIRE(scene.apply(CommandIssue{.source = 0, .id = rm::commandId(0, 4), .player = 0,
                                     .kind = CommandKind::Guard, .units = {guard},
                                     .target = guardee}));

    scene.tick();

    // Docked: attached to the pad, inert, and refuelling at TEN TIMES the drain
    // rate — the pad's AI.RefuelingMultiplier (C-223).
    const rm::sim::UnitStore& store = scene.roster.store;
    REQUIRE(store.parentOf(guard).has_value());
    CHECK(*store.parentOf(guard) == pad);
    const rm::sim::Fx first = store.motion()[guard.index].fuelRatio;
    CHECK(first > rm::sim::Fx::fromRatio(1, 10));

    scene.tick();
    CHECK(store.motion()[guard.index].fuelRatio - first
          == rm::sim::Fx::fromRatio(1, 100) * rm::sim::fxFromFloat(10.0f));
    // The pad's 10x multiplier on the mover's own 1/100 drain.

    // Full tank: relaunch — detached, and the guard order still heads the queue.
    scene.roster.store.motion()[guard.index].fuelRatio = rm::sim::Fx::fromRatio(9, 10);
    scene.tick();
    CHECK_FALSE(store.parentOf(guard).has_value());
    REQUIRE(store.orders()[guard.index].active() != nullptr);
    CHECK(store.orders()[guard.index].active()->kind() == CommandKind::Guard);
}
TEST_CASE("C-456: a bingo guard docks on the pad's nearest free attach bone",
          "[guard][airstaging]") {
    // Retail keys pad docking on the pad's `Attachpoint` bones (`CUnitRefuel::TaskTick`
    // 0x00627f60 via IAiTransport +0x54/+0x5c): the aircraft parks ON the bone, with the
    // bone's Y as its landing-site height — not a berth-grid slot at sizeY.
    StagingScene scene{flatField()};
    // Two hooks on the pad, in model-space elmos: +x and -x of the origin, 6 up.
    const std::array<rm::sim::UnitCatalog::AttachBoneSpec, 2> bones{{
        {.bone = 7, .cargoClass = 1, .rest = {6.0f, 6.0f, 0.0f}},
        {.bone = 8, .cargoClass = 1, .rest = {-6.0f, 6.0f, 0.0f}},
    }};
    scene.roster.catalog.setAttachBones(scene.padType, bones);
    // Hovering over the pad: inside its 24-elmo radius plus the dock reach.
    const UnitId guard = scene.addGuard(48.0f, 40.0f);
    const UnitId guardee = scene.roster.add(scene.guardeeType, 44.0f, 140.0f, 0, 100.0f);
    const UnitId pad = scene.roster.add(scene.padType, 40.0f, 40.0f, 0, 500.0f);
    REQUIRE(scene.apply(CommandIssue{.source = 0, .id = rm::commandId(0, 6), .player = 0,
                                     .kind = CommandKind::Guard, .units = {guard},
                                     .target = guardee}));

    scene.tick();

    const rm::sim::UnitStore& store = scene.roster.store;
    REQUIRE(store.parentOf(guard).has_value());
    CHECK(*store.parentOf(guard) == pad);
    // Parked ON the +x hook: pad origin plus the bone rest offset, heading zero.
    CHECK(store.transforms()[guard.index].x - store.transforms()[pad.index].x
          == rm::sim::Fx::fromInt(6));
    CHECK(store.transforms()[guard.index].z - store.transforms()[pad.index].z
          == rm::sim::Fx{});
    CHECK(store.transforms()[guard.index].y - store.transforms()[pad.index].y
          == rm::sim::Fx::fromInt(6));
    // And the attachment records the real bone index, not a slot number.
    CHECK(store.attachmentBonesOf(guard).parent == 7);
}

TEST_CASE("a pad with no free slot leaves the bingo guard holding", "[guard][airstaging]") {
    StagingScene scene{flatField()};
    // One slot, already promised to nobody — but a squatting passenger fills it.
    const UnitId squatter = scene.roster.add(scene.guardeeType, 40.0f, 40.0f, 0, 100.0f);
    const UnitId pad = scene.roster.add(scene.padType, 40.0f, 40.0f, 0, 500.0f);
    REQUIRE(scene.roster.store.attach(pad, squatter));
    const UnitId guard = scene.addGuard(100.0f, 40.0f);
    const UnitId guardee = scene.roster.add(scene.guardeeType, 104.0f, 40.0f, 0, 100.0f);
    REQUIRE(scene.apply(CommandIssue{.source = 0, .id = rm::commandId(0, 5), .player = 0,
                                     .kind = CommandKind::Guard, .units = {guard},
                                     .target = guardee}));

    scene.tick();

    CHECK_FALSE(scene.roster.store.motion()[guard.index].moving);
    CHECK_FALSE(scene.roster.store.parentOf(guard).has_value());
}


// --- Predicted times -------------------------------------------------------------
//
// The labels a shift-held queue wears over its nodes: pure arithmetic over the same
// entries the decal pass walks, so a prediction can never name a node the drawing
// skipped. Straight-line speed and full build rate — a promise would need the world;
// this is a forecast.

TEST_CASE("a queue's predicted times accumulate travel along the chain") {
    CommandQueue queue;
    (void)queue.give(moveTo(100, 0, {}, true), true);
    (void)queue.give(moveTo(100, 100, {}, true), true);
    (void)queue.give(moveTo(200, 100, {}, true), true);

    rm::unitdef::UnitDef mover;
    mover.name = "test_tank";
    mover.speedElmosPerSecond = 10.0f;
    rm::test::Roster roster;
    const auto times = rm::predictedOrderTimes(roster.catalog, queue, mover,
                                                    rm::sim::Fx{}, rm::sim::Fx{});
    REQUIRE(times.size() == 3);
    // 100 elmos at 10 elmos/s, then the same again, then again — each node inherits
    // the one's before it, which is what cumulative means.
    CHECK(*times[0] == Catch::Approx(10.0f));
    CHECK(*times[1] == Catch::Approx(20.0f));
    CHECK(*times[2] == Catch::Approx(30.0f));
}

TEST_CASE("a queued building's predicted time carries its own construction") {
    // The ticket's second half: "for queued buildings cumulative time = sum of
    // previous" plus the build itself — travel to the site, then buildRate into
    // buildTime.
    rm::test::Roster roster;
    rm::unitdef::UnitDef product;
    product.name = "test_building";
    product.buildTime = rm::sim::Mag::fromInt(200);
    const rm::UnitTypeIndex productType = roster.addType(product);

    CommandQueue queue;
    (void)queue.give(moveTo(100, 0, {}, true), true);
    (void)queue.give(Command{.kind = CommandKind::Build, .queued = true,
                             .targetX = rm::sim::fxFromFloat(200),
                             .targetZ = {},
                             .buildType = productType},
                     true);

    rm::unitdef::UnitDef mover;
    mover.name = "test_engineer";
    mover.speedElmosPerSecond = 10.0f;
    mover.buildRate = 20.0f;
    const auto times = rm::predictedOrderTimes(roster.catalog, queue, mover,
                                                    rm::sim::Fx{}, rm::sim::Fx{});
    REQUIRE(times.size() == 2);
    CHECK(*times[0] == Catch::Approx(10.0f));
    // 10s travel + 100 elmos more of travel + 200/20 = 10s of construction.
    CHECK(*times[1] == Catch::Approx(30.0f));
}

TEST_CASE("a stop predicts nothing because it draws no node") {
    CommandQueue queue;
    (void)queue.give(moveTo(100, 0, {}, true), true);
    (void)queue.give(Command{.kind = CommandKind::Stop, .queued = true}, true);
    (void)queue.give(moveTo(200, 0, {}, true), true);

    rm::unitdef::UnitDef mover;
    mover.speedElmosPerSecond = 10.0f;
    rm::test::Roster roster;
    const auto times = rm::predictedOrderTimes(roster.catalog, queue, mover,
                                                    rm::sim::Fx{}, rm::sim::Fx{});
    REQUIRE(times.size() == 3);
    CHECK(times[0].has_value());
    CHECK_FALSE(times[1].has_value());
    // A stop halts the unit where it stood — the chain resumes from the first node's
    // position, so the third order is another 100 elmos from there, not from origin.
    CHECK(*times[2] == Catch::Approx(20.0f));
}

TEST_CASE("a static producer's queue is all work and no travel") {
    // A factory's production orders are Build orders that never move — the cumulative
    // time is the answer to "when does my second tank roll out". Distinct products,
    // because identical give() calls cancel one another: a repeated product arrives as
    // one entry carrying `remainingCount`, which the batch test below covers.
    rm::test::Roster roster;
    const auto product = [&](const char* name, int buildSeconds) {
        rm::unitdef::UnitDef def;
        def.name = name;
        def.buildTime = rm::sim::Mag::fromInt(buildSeconds * 30);
        return roster.addType(def);
    };
    const rm::UnitTypeIndex tank = product("test_tank", 10);
    const rm::UnitTypeIndex bot = product("test_bot", 20);
    const rm::UnitTypeIndex scout = product("test_scout", 10);

    CommandQueue queue;
    for (const rm::UnitTypeIndex type : {tank, bot, scout}) {
        (void)queue.give(Command{.kind = CommandKind::Build, .queued = true,
                                 .buildType = type},
                         true);
    }

    rm::unitdef::UnitDef factory;
    factory.name = "test_factory";
    factory.buildRate = 30.0f;
    const auto times = rm::predictedOrderTimes(roster.catalog, queue, factory,
                                                    rm::sim::fxFromFloat(500),
                                                    rm::sim::fxFromFloat(500));
    REQUIRE(times.size() == 3);
    CHECK(*times[0] == Catch::Approx(10.0f));
    CHECK(*times[1] == Catch::Approx(30.0f));
    CHECK(*times[2] == Catch::Approx(40.0f));
}

TEST_CASE("a queued batch's predicted time is every copy's build time") {
    // Shift-clicking the same product twice does not make two entries — the queue's
    // own cancel rule merges them into one SharedCommand with `remainingCount` = 2,
    // and the prediction must price the batch, not the line item.
    rm::test::Roster roster;
    rm::unitdef::UnitDef product;
    product.name = "test_tank_product";
    product.buildTime = rm::sim::Mag::fromInt(300);
    const rm::UnitTypeIndex productType = roster.addType(product);

    CommandQueue queue;
    const auto batch = std::make_shared<const rm::sim::SharedCommand>(
        rm::sim::SharedCommand{.kind = CommandKind::Build,
                               .buildType = productType,
                               .originalCount = 3,
                               .remainingCount = 3});
    (void)queue.give(rm::sim::QueuedCommand{UnitId{0, 1}, batch}, true);

    rm::unitdef::UnitDef factory;
    factory.name = "test_factory";
    factory.buildRate = 30.0f;
    const auto times = rm::predictedOrderTimes(roster.catalog, queue, factory,
                                                    rm::sim::fxFromFloat(500),
                                                    rm::sim::fxFromFloat(500));
    REQUIRE(times.size() == 1);
    CHECK(*times[0] == Catch::Approx(30.0f));
}

TEST_CASE("a guard prefers its blip-nearer prey over its truth-nearer one", "[intel][targeting]") {
    // The open automatic-targeting gap: each weapon acquires at its blip
    // (`C-277` family; 96 elmos per `LosHandler.h:322`), but `guardAttackTarget`
    // ranks its per-weapon winners at truth. Two guns that each own one prey —
    // and whose preys flip order under the wander — must chase the blip-nearer
    // one. Identity survives, rank follows the blip.
    const rm::HeightField field = flatField();
    rm::test::Roster roster;
    rm::unitdef::UnitDef guardDef;
    guardDef.name = "guard";
    guardDef.categories = {"LAND"};
    guardDef.speedElmosPerSecond = 20.0f;
    rm::unitdef::Weapon landGun;
    landGun.label = "land gun";
    landGun.role = rm::unitdef::WeaponRole::DirectFire;
    landGun.targetPriorities = {{"LAND"}};
    landGun.targetRestrictOnlyAllow = std::vector<std::string>{"LAND"};
    landGun.damage = rm::sim::magFromFloat(10.0f);
    landGun.maxRange = rm::sim::fxFromFloat(500.0f);
    landGun.rateOfFire = 1.0f;
    rm::unitdef::Weapon navalGun = landGun;
    navalGun.label = "naval gun";
    navalGun.targetPriorities = {{"NAVAL"}};
    navalGun.targetRestrictOnlyAllow = std::vector<std::string>{"NAVAL"};
    guardDef.weapons.push_back(landGun);
    guardDef.weapons.push_back(navalGun);
    guardDef.guardScanRadiusElmos = rm::sim::fxFromFloat(400.0f);
    guardDef.radarRadiusElmos = 400.0f;  // vision stays zero: every contact is radar-only
    const rm::UnitTypeIndex guardType = roster.addType(guardDef);
    rm::unitdef::UnitDef landDef;
    landDef.name = "land enemy";
    landDef.categories = {"LAND"};
    rm::unitdef::UnitDef navalDef;
    navalDef.name = "naval enemy";
    navalDef.categories = {"NAVAL"};
    const UnitId guard = roster.add(guardType, 0.0f, 0.0f, 0, 100.0f);
    const UnitId near = roster.add(roster.addType(landDef), 0.0f, 150.0f, 1, 100.0f);
    const UnitId far = roster.add(roster.addType(navalDef), 0.0f, 170.0f, 1, 100.0f);
    const std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    rm::sim::Intel intel;
    intel.configure(2, rm::sim::Fx::fromInt(512), rm::sim::Fx::fromInt(512),
                    rm::sim::VisionStyle::ForgedAlliance);
    intel.update(roster.store, roster.catalog, armies, nullptr);
    REQUIRE(rm::sim::contactKindForUnit(0, near.index, roster.store, roster.catalog,
                                        armies, intel)
            == rm::sim::ContactKind::Radar);
    REQUIRE(rm::sim::contactKindForUnit(0, far.index, roster.store, roster.catalog,
                                        armies, intel)
            == rm::sim::ContactKind::Radar);
    // Truth always ranks the nearer prey first; the blip wanders up to 96 elmos,
    // so some tick ranks them the other way round. The search is deterministic:
    // the blip is a pure function of unit, tick and rate.
    rm::TickIndex flipTick = 0;
    bool flipped = false;
    for (rm::TickIndex tick = 0; tick < 400 && !flipped; ++tick) {
        const auto [nearX, nearZ] = rm::sim::radarBlipPosition(
            near, roster.transform(near).x, roster.transform(near).z, tick, roster.rate);
        const auto [farX, farZ] = rm::sim::radarBlipPosition(
            far, roster.transform(far).x, roster.transform(far).z, tick, roster.rate);
        if (farX * farX + farZ * farZ < nearX * nearX + nearZ * nearZ) {
            flipTick = tick;
            flipped = true;
        }
    }
    REQUIRE(flipped);
    const std::optional<UnitId> prey = rm::sim::guardAttackTarget(
        guard.index, roster.store, roster.catalog, armies, &intel, nullptr, flipTick,
        roster.rate);
    REQUIRE(prey.has_value());
    CHECK(*prey == far);  // truth-nearer loses: identity survives, rank follows the blip
}
TEST_CASE("an attack-move prefers its blip-nearer prey over its truth-nearer one", "[intel][targeting]") {
    // FA-INTEL (`C-277` family; 96 elmos per `LosHandler.h:322`): each weapon
    // acquires at its deterministic blip, but `updateAggressiveOrders` ranks
    // its per-weapon winners at truth. Two guns that each own one prey — and
    // whose preys flip order under the wander — must interrupt for the
    // blip-nearer one. Identity survives, rank follows the blip.
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef moverDef;
    moverDef.name = "attacker";
    moverDef.categories = {"LAND"};
    moverDef.speedElmosPerSecond = 20.0f;
    rm::unitdef::Weapon landGun;
    landGun.label = "land gun";
    landGun.role = rm::unitdef::WeaponRole::DirectFire;
    landGun.targetPriorities = {{"LAND"}};
    landGun.targetRestrictOnlyAllow = std::vector<std::string>{"LAND"};
    landGun.damage = rm::sim::magFromFloat(10.0f);
    landGun.maxRange = rm::sim::fxFromFloat(500.0f);
    landGun.rateOfFire = 1.0f;
    rm::unitdef::Weapon navalGun = landGun;
    navalGun.label = "naval gun";
    navalGun.targetPriorities = {{"NAVAL"}};
    navalGun.targetRestrictOnlyAllow = std::vector<std::string>{"NAVAL"};
    moverDef.weapons.push_back(landGun);
    moverDef.weapons.push_back(navalGun);
    moverDef.radarRadiusElmos = 500.0f;  // vision stays zero: every contact is radar-only
    const rm::UnitTypeIndex moverType = roster.addType(moverDef);
    rm::unitdef::UnitDef landDef;
    landDef.name = "land enemy";
    landDef.categories = {"LAND"};
    rm::unitdef::UnitDef navalDef;
    navalDef.name = "naval enemy";
    navalDef.categories = {"NAVAL"};
    const UnitId mover = roster.add(moverType, 0.0f, 0.0f, 0, 100.0f);
    const UnitId near = roster.add(roster.addType(landDef), 0.0f, 150.0f, 1, 100.0f);
    const UnitId far = roster.add(roster.addType(navalDef), 0.0f, 170.0f, 1, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    rm::sim::Intel intel;
    intel.configure(2, rm::sim::Fx::fromInt(512), rm::sim::Fx::fromInt(512),
                    rm::sim::VisionStyle::ForgedAlliance);
    intel.update(roster.store, roster.catalog, armies, nullptr);
    REQUIRE(rm::sim::contactKindForUnit(0, near.index, roster.store, roster.catalog,
                                        armies, intel)
            == rm::sim::ContactKind::Radar);
    REQUIRE(rm::sim::contactKindForUnit(0, far.index, roster.store, roster.catalog,
                                        armies, intel)
            == rm::sim::ContactKind::Radar);
    // Truth always ranks the nearer prey first; the blip wanders up to 96 elmos,
    // so some tick ranks them the other way round. The search is deterministic:
    // the blip is a pure function of unit, tick and rate.
    rm::TickIndex flipTick = 0;
    bool flipped = false;
    for (rm::TickIndex tick = 0; tick < 400 && !flipped; ++tick) {
        const auto [nearX, nearZ] = rm::sim::radarBlipPosition(
            near, roster.transform(near).x, roster.transform(near).z, tick, roster.rate);
        const auto [farX, farZ] = rm::sim::radarBlipPosition(
            far, roster.transform(far).x, roster.transform(far).z, tick, roster.rate);
        if (farX * farX + farZ * farZ < nearX * nearX + nearZ * nearZ) {
            flipTick = tick;
            flipped = true;
        }
    }
    REQUIRE(flipped);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};
    Command attackMove = moveTo(500.0f, 0.0f, mover);
    attackMove.kind = CommandKind::AttackMove;
    REQUIRE(rm::sim::applyCommand(attackMove, roster.store, roster.catalog, players, armies, terrain, grid, roster.rate));
    (void)rm::sim::updateAggressiveOrders(roster.store, roster.catalog, armies, terrain, grids,
                                          roster.rate, &intel, nullptr, flipTick);
    REQUIRE(roster.store.orders()[mover.index].current() != nullptr);
    CHECK(roster.store.orders()[mover.index].current()->target() == far);
}
TEST_CASE("an attack-move holds when a radar contact's blip reads in reach", "[intel][targeting]") {
    // FA-INTEL (`C-277` family; 96 elmos per `LosHandler.h:322`): the hold/chase
    // gate must read the same deterministic blip each weapon acquires and fires
    // at — truth for sightings. A target out of reach at truth but in reach at
    // its blip holds fire instead of chasing truth.
    const rm::HeightField field = flatField();
    const rm::sim::Terrain terrain{field};
    const rm::sim::PassabilityGrid grid =
        rm::sim::buildPassability(field, 0.0f, 60.0f, 0.0f);
    rm::test::Roster roster;
    rm::unitdef::UnitDef moverDef;
    moverDef.name = "attacker";
    moverDef.categories = {"LAND"};
    moverDef.speedElmosPerSecond = 20.0f;
    rm::unitdef::Weapon gun;
    gun.label = "gun";
    gun.role = rm::unitdef::WeaponRole::DirectFire;
    gun.targetPriorities = {{"LAND"}};
    gun.targetRestrictOnlyAllow = std::vector<std::string>{"LAND"};
    gun.damage = rm::sim::magFromFloat(10.0f);
    gun.maxRange = rm::sim::fxFromFloat(40.0f);
    gun.rateOfFire = 1.0f;
    moverDef.weapons.push_back(gun);
    moverDef.radarRadiusElmos = 500.0f;  // vision stays zero: every contact is radar-only
    const rm::UnitTypeIndex moverType = roster.addType(moverDef);
    rm::unitdef::UnitDef enemyDef;
    enemyDef.name = "land enemy";
    enemyDef.categories = {"LAND"};
    const UnitId mover = roster.add(moverType, 0.0f, 0.0f, 0, 100.0f);
    const UnitId enemy = roster.add(roster.addType(enemyDef), 0.0f, 60.0f, 1, 100.0f);
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    rm::sim::Intel intel;
    intel.configure(2, rm::sim::Fx::fromInt(512), rm::sim::Fx::fromInt(512),
                    rm::sim::VisionStyle::ForgedAlliance);
    intel.update(roster.store, roster.catalog, armies, nullptr);
    REQUIRE(rm::sim::contactKindForUnit(0, enemy.index, roster.store, roster.catalog,
                                        armies, intel)
            == rm::sim::ContactKind::Radar);
    // Truth sits 60 elmos out — past the 40-elmo envelope. The blip paces the
    // full 96-elmo circle (`LosHandler.h:322`), so the error direction
    // opposite the target reads ~36 elmos out — in reach — on exactly those
    // ticks. Deterministic: the blip is a pure function of unit, tick, rate.
    rm::TickIndex holdTick = 0;
    bool inReach = false;
    for (rm::TickIndex tick = 0; tick < 4000 && !inReach; ++tick) {
        const auto [blipX, blipZ] = rm::sim::radarBlipPosition(
            enemy, rm::sim::Fx::fromInt(0), rm::sim::Fx::fromInt(60), tick, roster.rate);
        const rm::sim::Fx dx = blipX - rm::sim::Fx::fromInt(0);
        const rm::sim::Fx dz = blipZ - rm::sim::Fx::fromInt(0);
        // Squared distance against the 40-elmo envelope, in fixed point.
        if (dx * dx + dz * dz <= rm::sim::Fx::fromInt(40) * rm::sim::Fx::fromInt(40)) {
            holdTick = tick;
            inReach = true;
        }
    }
    REQUIRE(inReach);
    const std::vector<rm::sim::Player> players{rm::sim::Player{.index = 0, .army = 0}};
    const std::vector<const rm::sim::PassabilityGrid*> grids{&grid, &grid};
    Command attackMove = moveTo(500.0f, 0.0f, mover);
    attackMove.kind = CommandKind::AttackMove;
    REQUIRE(rm::sim::applyCommand(attackMove, roster.store, roster.catalog, players, armies, terrain, grid, roster.rate));
    (void)rm::sim::updateAggressiveOrders(roster.store, roster.catalog, armies, terrain, grids,
                                          roster.rate, &intel, nullptr, holdTick);
    REQUIRE(roster.store.orders()[mover.index].current() != nullptr);
    CHECK(roster.store.orders()[mover.index].current()->target() == enemy);
    CHECK_FALSE(roster.store.motion()[mover.index].moving);
}
