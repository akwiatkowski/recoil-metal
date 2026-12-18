// Save-state v1 must restore the simulation's time and its deterministic random sequence.
#include <catch2/catch_test_macros.hpp>

#include "core/sim/RandomStream.hpp"
#include "core/sim/PathService.hpp"
#include "core/sim/SaveState.hpp"

#include "core/sim/UnitStore.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

using rm::sim::RandomStream;
using rm::sim::SaveState;
using rm::sim::UnitStore;

TEST_CASE("enhancement resource credit and pending progress survive save load", "[enhancement][save]") {
    using namespace rm::sim;
    SaveState state;
    state.enhancements = {{
        .owner={.index=0,.generation=1}, .name="AdvancedEngineering",
        .cost={Mag::fromInt(8),Mag::fromInt(80)},
        .totalBuildTime=Mag::fromInt(8), .buildTimeRemaining=Mag::fromInt(4),
        .buildPerTick=Mag::fromInt(1), .allocated={Mag{},Mag::fromInt(2)},
        .fundedLastTick=Fx::fromRatio(1,2), .paused=false,
    }};
    const auto saved = SaveState::encode(state);
    const auto restored = SaveState::decode(saved);
    REQUIRE(restored);
    REQUIRE(restored->enhancements.size() == 1);
    auto resumed = restored->enhancements[0];
    CHECK(resumed.owner == state.enhancements[0].owner);
    CHECK(resumed.name == "AdvancedEngineering");
    CHECK(resumed.allocated.energy == Mag::fromInt(2));
    CHECK(resumed.fundedLastTick == Fx::fromRatio(1,2));
    advanceEnhancement(resumed);
    advanceEnhancement(state.enhancements[0]);
    CHECK(resumed.buildTimeRemaining == state.enhancements[0].buildTimeRemaining);
    CHECK(SaveState::encode(*restored) == saved);
}

namespace {

void writeU32(std::vector<std::byte>& bytes, std::size_t offset, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
        bytes[offset++] = std::byte{static_cast<unsigned char>(value >> shift)};
    }
}

[[nodiscard]] std::uint32_t readU32(const std::vector<std::byte>& bytes, std::size_t offset) {
    std::uint32_t value = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        value |= static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[offset++])) << shift;
    }
    return value;
}

} // namespace

TEST_CASE("a pending factory advance keeps its target across save and load",
          "[save-state][factory-advance]") {
    SaveState state;
    state.pendingInput = std::vector<rm::sim::CommandIssue>{{
        .tick = 5, .source = 0, .id = rm::commandId(0, 9),
        .kind = rm::sim::CommandKind::AdvanceFactoryBuild,
        .units = {rm::sim::UnitId{0, 1}}, .cancelCommandId = rm::commandId(0, 8),
    }};
    const auto restored = SaveState::decode(SaveState::encode(state));
    REQUIRE(restored);
    CHECK(restored->pendingInput == state.pendingInput);
    state.pendingInput->front().cancelCommandId = rm::kInvalidCommandId;
    CHECK_FALSE(SaveState::decode(SaveState::encode(state)));
}

TEST_CASE("a save preserves economy carry and pending army lifecycle", "[save-state][economy-save]") {
    rm::sim::EconomyArmyState state;
    state.armies = rm::sim::freeForAll(3);
    state.armies[1].alliance = 0;
    state.armies[2].defeated = true;
    state.economies.resize(3);
    state.economies[1].sharedIn = {rm::sim::Mag::fromInt(7), rm::sim::Mag::fromInt(11)};
    state.economies[1].upkeepAllocated = {rm::sim::Mag::fromInt(2), rm::sim::Mag::fromInt(3)};
    state.economies[1].requestedLastTick.mass = rm::sim::Mag::fromInt(19);
    state.economies[1].usageLastTick.mass = rm::sim::Mag::fromInt(13);
    state.commandersEver = {1, 1, 1};
    state.winnerPending = true;
    state.pendingWinner = 0;
    state.winnerStableTicks = 43;
    state.defeatPollElapsedTicks = 17;
    state.defeatCleanupRemainingTicks = {0, 0, 81};
    state.building.push_back({.armyIndex = 1,
        .buildTimeRemaining = rm::sim::Mag::fromInt(5),
        .totalBuildTime = rm::sim::Mag::fromInt(10),
        .retainedCommandId = 123,
        .allocated = {rm::sim::Mag::fromInt(2), rm::sim::Mag::fromInt(4)},
        .fundedLastTick = rm::sim::kFxOne / rm::sim::Fx::fromInt(2)});
    RandomStream random{std::uint32_t{1}};
    const auto bytes = SaveState::encode({.random = random.snapshot(), .economyArmies = state});
    const auto decoded = SaveState::decode(bytes);
    REQUIRE(decoded);
    REQUIRE(decoded->economyArmies);
    const auto& saved = *decoded->economyArmies;
    REQUIRE(saved.armies.size() == 3);
    CHECK(saved.armies[1].alliance == 0);
    CHECK(saved.armies[2].defeated);
    REQUIRE(saved.economies.size() == 3);
    CHECK(saved.economies[1].sharedIn.mass == rm::sim::Mag::fromInt(7));
    CHECK(saved.economies[1].upkeepAllocated.energy == rm::sim::Mag::fromInt(3));
    CHECK(saved.economies[1].requestedLastTick.mass == rm::sim::Mag::fromInt(19));
    CHECK(saved.economies[1].usageLastTick.mass == rm::sim::Mag::fromInt(13));
    CHECK(saved.commandersEver == state.commandersEver);
    CHECK(saved.winnerPending);
    CHECK(saved.pendingWinner == 0);
    CHECK(saved.winnerStableTicks == 43);
    CHECK(saved.defeatPollElapsedTicks == 17);
    CHECK(saved.defeatCleanupRemainingTicks == state.defeatCleanupRemainingTicks);
    REQUIRE(saved.building.size() == 1);
    CHECK(saved.building.front().retainedCommandId == 123);
    CHECK(saved.building.front().allocated.energy == rm::sim::Mag::fromInt(4));
    CHECK(saved.building.front().fundedLastTick == rm::sim::kFxOne / rm::sim::Fx::fromInt(2));
    CHECK(SaveState::encode(*decoded) == bytes);
}
TEST_CASE("a v73 save round-trips the civilian and cap-bypass army flags", "[save-state]") {
    // `C-210`'s `NEUTRAL_CIVILIAN` mark and `C-383`'s `SetIgnoreArmyUnitCap`
    // gate the victory poll and the creation gate (`0x0074fda0`), but the army
    // record drops them: a mid-combat save resumes a civilian as a belligerent
    // and a cap-bypassed army as capped. Both ride v73; pre-v73 decodes clear
    // them, as before.
    rm::sim::EconomyArmyState state;
    state.armies = rm::sim::freeForAll(3);
    state.armies[2].civilian = true;
    state.armies[1].ignoreUnitCap = true;
    state.economies.resize(3);
    state.commandersEver = {1, 1, 1};
    RandomStream random{std::uint32_t{1}};
    const auto saved =
        SaveState::decode(SaveState::encode({.random = random.snapshot(), .economyArmies = state}));
    REQUIRE(saved);
    REQUIRE(saved->economyArmies);
    REQUIRE(saved->economyArmies->armies.size() == 3);
    CHECK(saved->economyArmies->armies[2].civilian);
    CHECK(saved->economyArmies->armies[1].ignoreUnitCap);
    const auto legacy = SaveState::decode(
        SaveState::encodeAtVersion({.random = random.snapshot(), .economyArmies = state}, 72));
    REQUIRE(legacy);
    REQUIRE(legacy->economyArmies);
    REQUIRE(legacy->economyArmies->armies.size() == 3);
    CHECK_FALSE(legacy->economyArmies->armies[2].civilian);
    CHECK_FALSE(legacy->economyArmies->armies[1].ignoreUnitCap);
}

TEST_CASE("a save state random stream resumes at exactly its saved MT state", "[save-state]") {
    RandomStream original{std::uint32_t{1}};
    (void)original.next();
    (void)original.next();

    RandomStream restored{original.snapshot()};
    CHECK(restored.next() == original.next());
    CHECK(restored.next() == original.next());
}

TEST_CASE("a v1 save state round-trips its tick and random stream", "[save-state]") {
    RandomStream random{std::uint32_t{1}};
    (void)random.next();

    const auto bytes = SaveState::encodeV1({.tick = 42, .random = random.snapshot()});
    const auto restored = SaveState::decodeV1(bytes);

    REQUIRE(restored.has_value());
    CHECK(restored->tick == 42);

    RandomStream resumed{restored->random};
    // A complete recurrence cycle proves that the codec preserved all 624 state words and the
    // stream index, not merely the next generated value.
    for (std::size_t draw = 0; draw <= RandomStream::Snapshot::state_size; ++draw) {
        CHECK(resumed.next() == random.next());
    }
    CHECK(SaveState::encodeV1(*restored) == bytes);
}

TEST_CASE("a v1 save state round-trips a unit store snapshot", "[save-state]") {
    UnitStore original;
    UnitStore::Spawn moving;
    moving.type = 7;
    moving.transform.x = rm::sim::Fx::fromInt(12);
    moving.transform.y = rm::sim::Fx::fromInt(13);
    moving.transform.z = rm::sim::Fx::fromInt(34);
    moving.transform.heading = 1234;
    moving.motion.armyIndex = 2;
    moving.motion.destinationX = rm::sim::Fx::fromInt(56);
    moving.motion.destinationZ = rm::sim::Fx::fromInt(78);
    moving.motion.moving = true;
    moving.motion.distanceTravelledElmos = rm::sim::Fx::fromInt(90);
    moving.motion.path.push_back({rm::sim::Fx::fromInt(56), rm::sim::Fx::fromInt(78)});
    moving.health.current = rm::sim::Mag::fromInt(123);
    moving.health.maximum = rm::sim::Mag::fromInt(500);
    const auto live = original.spawn(moving);
    const auto child = original.spawn({});

    const auto olderDead = original.spawn({});
    const auto newerDead = original.spawn({});
    original.kill(olderDead);
    original.kill(newerDead);
    REQUIRE(original.attach(live, child));

    RandomStream random{std::uint32_t{1}};
    const auto bytes = SaveState::encodeV1(
        {.tick = 42, .random = random.snapshot(), .units = original.snapshot()});
    const auto saved = SaveState::decodeV1(bytes);

    REQUIRE(saved.has_value());
    UnitStore restored{saved->units};
    REQUIRE(restored.alive(live));
    REQUIRE(restored.alive(child));
    REQUIRE_FALSE(restored.alive(olderDead));
    REQUIRE_FALSE(restored.alive(newerDead));
    CHECK(restored.transforms()[live.index].x == rm::sim::Fx::fromInt(12));
    CHECK(restored.transforms()[live.index].y == rm::sim::Fx::fromInt(13));
    CHECK(restored.transforms()[live.index].z == rm::sim::Fx::fromInt(34));
    CHECK(restored.transforms()[live.index].heading == 1234);
    CHECK(restored.health()[live.index].current == rm::sim::Mag::fromInt(123));
    CHECK(restored.health()[live.index].maximum == rm::sim::Mag::fromInt(500));
    CHECK(restored.motion()[live.index].armyIndex == 2);
    CHECK(restored.motion()[live.index].destinationX == rm::sim::Fx::fromInt(56));
    CHECK(restored.motion()[live.index].destinationZ == rm::sim::Fx::fromInt(78));
    CHECK(restored.motion()[live.index].moving);
    CHECK(restored.motion()[live.index].distanceTravelledElmos == rm::sim::Fx::fromInt(90));
    REQUIRE(restored.motion()[live.index].path.size() == 1);
    CHECK(restored.motion()[live.index].path[0]
          == std::array<rm::sim::Fx, 2>{rm::sim::Fx::fromInt(56), rm::sim::Fx::fromInt(78)});
    CHECK(restored.parentOf(child) == live);
    CHECK(restored.childrenOf(live) == std::vector<rm::sim::UnitId>{child});

    CHECK(restored.spawn({}) == original.spawn({}));
}

TEST_CASE("save-state versions preserve route phase and versioned factory repeat state", "[save-state]") {
    UnitStore original;
    UnitStore::Spawn moving;
    moving.motion.path.push_back({rm::sim::Fx::fromInt(56), rm::sim::Fx::fromInt(78)});
    moving.motion.pathPhaseStartX = 3;
    moving.motion.pathPhaseStartZ = 5;
    moving.motion.pathPhaseCellsX = 128;
    const auto unit = original.spawn(moving);
    REQUIRE(original.setFactoryRepeat(unit, true));

    RandomStream random{std::uint32_t{1}};
    const SaveState state{.tick = 42, .random = random.snapshot(), .pathServiceBeats = 91,
                          .units = original.snapshot()};
    const auto v3 = SaveState::encode(state);
    const auto restored = SaveState::decode(v3);

    REQUIRE(restored.has_value());
    CHECK(restored->pathServiceBeats == 91);
    rm::sim::PathService resumedPaths;
    resumedPaths.restoreServiceBeats(restored->pathServiceBeats);
    CHECK(resumedPaths.lastServiceBeat() == 90);
    const auto& motion = restored->units.motion[unit.index];
    CHECK(motion.pathPhaseStartX == 3);
    CHECK(motion.pathPhaseStartZ == 5);
    CHECK(motion.pathPhaseCellsX == 128);
    CHECK(restored->units.factoryRepeat[unit.index]);
    CHECK(SaveState::encode(*restored) == v3);

    // v2 was published before factory repeat. It must remain decodable and default the new
    // state to disabled rather than interpreting a different v2 payload shape.
    const auto v2 = SaveState::encodeV2(state);
    const auto published = SaveState::decodeV2(v2);
    REQUIRE(published.has_value());
    CHECK(published->units.motion[unit.index].pathPhaseCellsX == 128);
    CHECK_FALSE(published->units.factoryRepeat[unit.index]);
    CHECK(SaveState::encodeV2(*published) == v2);
    REQUIRE(SaveState::decode(v2).has_value());

    const auto v1 = SaveState::encodeV1({.tick = 42, .random = random.snapshot(),
                                          .units = original.snapshot()});
    const auto old = SaveState::decode(v1);
    REQUIRE(old.has_value());
    CHECK(old->units.motion[unit.index].pathPhaseCellsX == 0);
    CHECK_FALSE(old->units.factoryRepeat[unit.index]);
}

TEST_CASE("the current save state preserves captured attachment offsets", "[save-state]") {
    UnitStore original;
    UnitStore::Spawn parent;
    parent.transform.x = rm::sim::Fx::fromInt(10);
    parent.transform.y = rm::sim::Fx::fromInt(20);
    parent.transform.z = rm::sim::Fx::fromInt(20);
    const auto parentId = original.spawn(parent);
    UnitStore::Spawn child;
    child.transform.x = rm::sim::Fx::fromInt(13);
    child.transform.y = rm::sim::Fx::fromInt(27);
    child.transform.z = rm::sim::Fx::fromInt(25);
    child.motion.moving = true;
    const auto childId = original.spawn(child);
    REQUIRE(original.attach(parentId, childId));

    RandomStream random{std::uint32_t{1}};
    const auto saved = SaveState::decode(
        SaveState::encode({.tick = 42, .random = random.snapshot(), .units = original.snapshot()}));
    REQUIRE(saved.has_value());
    REQUIRE(saved->units.attachmentOffsets[childId.index]
            == std::array<rm::sim::Fx, 2>{rm::sim::Fx::fromInt(3), rm::sim::Fx::fromInt(5)});
    REQUIRE(saved->units.attachmentHeights[childId.index] == rm::sim::Fx::fromInt(7));
    REQUIRE(saved->units.motion[childId.index].attached);

    UnitStore restored{saved->units};
    restored.transforms()[parentId.index].x = rm::sim::Fx::fromInt(30);
    restored.transforms()[parentId.index].y = rm::sim::Fx::fromInt(40);
    restored.transforms()[parentId.index].z = rm::sim::Fx::fromInt(40);
    restored.propagateAttachments();
    CHECK(restored.transforms()[childId.index].x == rm::sim::Fx::fromInt(33));
    CHECK(restored.transforms()[childId.index].y == rm::sim::Fx::fromInt(47));
    CHECK(restored.transforms()[childId.index].z == rm::sim::Fx::fromInt(45));
}

TEST_CASE("the current save state preserves DoNotTarget", "[save-state]") {
    UnitStore original;
    const auto unit = original.spawn({});
    REQUIRE(original.setDoNotTarget(unit, true));

    RandomStream random{std::uint32_t{1}};
    const auto saved = SaveState::decode(
        SaveState::encode({.tick = 42, .random = random.snapshot(), .units = original.snapshot()}));
    REQUIRE(saved.has_value());
    const UnitStore restored{saved->units};
    CHECK(restored.doNotTarget(unit));
}

TEST_CASE("the current save state preserves generation-safe automatic weapon incumbents", "[save-state]") {
    UnitStore original;
    const auto gunner = original.spawn({});
    const auto target = original.spawn({});
    original.health()[gunner.index].automaticTargets = {target};

    RandomStream random{std::uint32_t{1}};
    const auto saved = SaveState::decode(
        SaveState::encode({.tick = 42, .random = random.snapshot(), .units = original.snapshot()}));
    REQUIRE(saved.has_value());
    REQUIRE(saved->units.health[gunner.index].automaticTargets == std::vector<rm::sim::UnitId>{target});
}

TEST_CASE("the current save state restores shared queued commands and their allocators", "[save-state]") {
    UnitStore original;
    const auto first = original.spawn({});
    const auto second = original.spawn({});
    constexpr rm::CommandSource source = 7;
    const auto id = original.allocateCommandId(source);
    REQUIRE(id.has_value());

    auto command = std::make_shared<rm::sim::SharedCommand>();
    command->source = source;
    command->id = *id;
    command->kind = rm::sim::CommandKind::Move;
    command->units = {first, second};
    command->creationSerial = original.allocateCommandSerial();
    REQUIRE(original.registerCommand(command));
    original.orders()[first.index].append(rm::sim::QueuedCommand{first, command});
    original.orders()[first.index].markCurrentActive();
    original.orders()[second.index].append(rm::sim::QueuedCommand{second, command});
    original.orders()[first.index].currentMutable()->setTargetPosition(rm::sim::Fx::fromInt(12),
                                                                        rm::sim::Fx::fromInt(34));
    original.orders()[second.index].currentMutable()->setTargetPosition(rm::sim::Fx::fromInt(56),
                                                                         rm::sim::Fx::fromInt(78));
    command.reset();

    RandomStream random{std::uint32_t{1}};
    const auto saved = SaveState::decode(
        SaveState::encode({.tick = 42, .random = random.snapshot(), .units = original.snapshot()}));
    REQUIRE(saved.has_value());
    UnitStore restored{saved->units};

    REQUIRE(restored.orders()[first.index].size() == 1);
    REQUIRE(restored.orders()[second.index].size() == 1);
    const auto& firstEntry = restored.orders()[first.index].entries().front();
    const auto& secondEntry = restored.orders()[second.index].entries().front();
    CHECK(&firstEntry.payload() == &secondEntry.payload());
    CHECK(restored.orders()[first.index].activeEntry() == &firstEntry);
    CHECK(firstEntry.targetX() == rm::sim::Fx::fromInt(12));
    CHECK(firstEntry.targetZ() == rm::sim::Fx::fromInt(34));
    CHECK(secondEntry.targetX() == rm::sim::Fx::fromInt(56));
    CHECK(secondEntry.targetZ() == rm::sim::Fx::fromInt(78));
    CHECK(restored.liveCommand(*id).get() == &firstEntry.payload());
    CHECK(restored.allocateCommandSerial() == 1);
    CHECK(restored.allocateCommandId(source) == rm::commandId(source, 1));
}

TEST_CASE("the turret pose survives a save round-trip", "[save-state]") {
    using namespace rm::sim;
    UnitStore original;
    const auto unit = original.spawn({});
    original.motion()[unit.index].turretYaw = static_cast<rm::Brad>(40000);
    original.motion()[unit.index].turretPitch = static_cast<rm::Brad>(12345);
    original.motion()[unit.index].turretYaw2 = static_cast<rm::Brad>(50000);
    original.motion()[unit.index].turretPitch2 = static_cast<rm::Brad>(54321);
    original.motion()[unit.index].turretMuzzlePhase = 1;

    RandomStream random{std::uint32_t{7}};
    const SaveState state{.tick = 9, .random = random.snapshot(),
                          .units = original.snapshot()};
    const auto bytes = SaveState::encode(state);
    const auto restored = SaveState::decode(bytes);
    REQUIRE(restored);
    REQUIRE(restored->units.motion.size() == 1);
    CHECK(restored->units.motion[0].turretYaw == static_cast<rm::Brad>(40000));
    CHECK(restored->units.motion[0].turretPitch == static_cast<rm::Brad>(12345));
    CHECK(restored->units.motion[0].turretYaw2 == static_cast<rm::Brad>(50000));
    CHECK(restored->units.motion[0].turretPitch2 == static_cast<rm::Brad>(54321));
    CHECK(restored->units.motion[0].turretMuzzlePhase == 1);
    CHECK(SaveState::encode(*restored) == bytes);
}

TEST_CASE("historic attachment saves derive offsets from their transforms", "[save-state]") {
    UnitStore original;
    const auto parent = original.spawn({.transform = {.x = rm::sim::Fx::fromInt(10),
                                                       .z = rm::sim::Fx::fromInt(20)}});
    const auto child = original.spawn({.transform = {.x = rm::sim::Fx::fromInt(13),
                                                      .z = rm::sim::Fx::fromInt(25)}});
    REQUIRE(original.attach(parent, child));
    original.health()[parent.index].veterancy.kills = 7;

    RandomStream random{std::uint32_t{1}};
    const SaveState state{.tick = 42, .random = random.snapshot(), .units = original.snapshot()};

    // Every published version must decode and derive the child's attachment
    // offset from the parent's transform — the pre-v4 streams stored the
    // graph but no offsets, so the loader recomputes them.
    const auto checkDerivedOffset = [&](const std::vector<std::byte>& bytes) {
        const auto saved = SaveState::decode(bytes);
        REQUIRE(saved.has_value());
        CHECK(saved->units.health[parent.index].automaticTargets.empty());
        CHECK(saved->units.health[parent.index].veterancy.kills == 7);
        UnitStore restored{saved->units};
        CHECK(restored.attachmentOffsetOf(child)
              == std::array<rm::sim::Fx, 2>{rm::sim::Fx::fromInt(3), rm::sim::Fx::fromInt(5)});
        restored.transforms()[parent.index].x = rm::sim::Fx::fromInt(30);
        restored.transforms()[parent.index].z = rm::sim::Fx::fromInt(40);
        restored.propagateAttachments();
        CHECK(restored.transforms()[child.index].x == rm::sim::Fx::fromInt(33));
        CHECK(restored.transforms()[child.index].z == rm::sim::Fx::fromInt(45));
    };

    // v1 and v2 have pinned encoders; v3 through v7 exercise the same
    // historical decode paths via the version-parameterized test hook.
    checkDerivedOffset(SaveState::encodeV1(state));
    checkDerivedOffset(SaveState::encodeV2(state));
    for (std::uint32_t version = 3; version <= 7; ++version) {
        checkDerivedOffset(SaveState::encodeAtVersion(state, version));
    }
}

TEST_CASE("a v9 save round-trips silo ammunition state", "[save-state]") {
    RandomStream random{std::uint32_t{1}};
    const SaveState state{
        .tick = 42,
        .random = random.snapshot(),
        .siloAmmo = {{.owner = {.index = 3, .generation = 2},
                      .weapon = 1,
                      .slot = 1,  // the nuke slot — a v9 field this test must prove survives
                      .stored = 4,
                      .capacity = 7,
                      .totalTicks = 2400,
                      .elapsedTicks = 17,
                      .costPerTick = {.mass = rm::sim::Mag::fromInt(1),
                                      .energy = rm::sim::Mag::fromInt(150)},
                      .delivered = {.mass = rm::sim::Mag::fromInt(1),
                                    .energy = rm::sim::Mag::fromInt(75)}}},
    };
    const auto bytes = SaveState::encode(state);
    const auto restored = SaveState::decode(bytes);
    REQUIRE(restored.has_value());
    REQUIRE(restored->siloAmmo.size() == 1);
    CHECK(restored->siloAmmo.front().slot == 1);
    CHECK(restored->siloAmmo.front().stored == 4);
    CHECK(restored->siloAmmo.front().elapsedTicks == 17);
    CHECK(SaveState::encode(*restored) == bytes);
}

TEST_CASE("a v10 save round-trips redirector state", "[save-state]") {
    RandomStream random{std::uint32_t{1}};
    const SaveState state{
        .tick = 42,
        .random = random.snapshot(),
        .redirects = {{.owner = {.index = 5, .generation = 1},
                       .radiusElmos = rm::sim::fxFromFloat(40.0f),
                       .cooldownTicks = 10,
                       .remaining = 4}},
    };
    const auto bytes = SaveState::encode(state);
    const auto restored = SaveState::decode(bytes);
    REQUIRE(restored.has_value());
    REQUIRE(restored->redirects.size() == 1);
    CHECK(restored->redirects.front().remaining == 4);
    CHECK(restored->redirects.front().cooldownTicks == 10);
    CHECK(SaveState::encode(*restored) == bytes);
}
TEST_CASE("a v68 save round-trips the redirector exclusion serial", "[save-state]") {
    // `C-088`'s `other != self.EnemyProj`: a turned shot loitering inside the
    // radius must not be re-caught after a save, so the serial rides v68 and
    // pre-v68 decodes exclude nothing, as before.
    RandomStream random{std::uint32_t{1}};
    const SaveState state{
        .tick = 42,
        .random = random.snapshot(),
        .redirects = {{.owner = {.index = 5, .generation = 1},
                       .radiusElmos = rm::sim::fxFromFloat(40.0f),
                       .cooldownTicks = 10,
                       .remaining = 4,
                       .lastRedirectedSerial = 77}},
    };
    const auto bytes = SaveState::encode(state);
    const auto restored = SaveState::decode(bytes);
    REQUIRE(restored.has_value());
    REQUIRE(restored->redirects.size() == 1);
    CHECK(restored->redirects.front().lastRedirectedSerial == 77);
    CHECK(SaveState::encode(*restored) == bytes);
    const auto legacy = SaveState::decode(SaveState::encodeAtVersion(state, 67));
    REQUIRE(legacy.has_value());
    REQUIRE(legacy->redirects.size() == 1);
    CHECK(legacy->redirects.front().lastRedirectedSerial == 0);
}

TEST_CASE("a v1 save state refuses invalid and truncated input", "[save-state]") {
    RandomStream random{std::uint32_t{1}};
    const auto bytes = SaveState::encodeV1({.tick = 42, .random = random.snapshot()});

    // One byte cannot describe a v1 save state, regardless of its value.
    const std::vector<std::byte> invalid{std::byte{0}};
    CHECK_FALSE(SaveState::decodeV1(invalid).has_value());

    REQUIRE(bytes.size() > 1);
    for (std::size_t size = 0; size < bytes.size(); ++size) {
        CHECK_FALSE(SaveState::decodeV1({bytes.data(), size}).has_value());
    }

    std::vector<std::byte> malformed = bytes;
    // v1's header is magic (4) + version (4) + tick (8) + payload length (4).
    constexpr std::size_t kPayloadOffset = 20;
    REQUIRE(malformed.size() > kPayloadOffset);
    malformed[kPayloadOffset] = std::byte{static_cast<unsigned char>('x')};
    CHECK_FALSE(SaveState::decodeV1(malformed).has_value());

    // Altering the framing length to include noncanonical whitespace must not make a distinct
    // byte stream an accepted equivalent of the original save.
    malformed = bytes;
    malformed.push_back(std::byte{static_cast<unsigned char>(' ')});
    writeU32(malformed, 16, static_cast<std::uint32_t>(malformed.size() - kPayloadOffset));
    CHECK_FALSE(SaveState::decodeV1(malformed).has_value());

    // An MT19937 snapshot has 624 words plus an index, at most ten digits each and one space
    // between values. One extra byte exceeds the decoder's v1 allocation limit.
    constexpr std::size_t kOversizedPayload =
        (RandomStream::Snapshot::state_size + 1)
            * (std::numeric_limits<std::uint32_t>::digits10 + 1)
        + RandomStream::Snapshot::state_size + 1;
    malformed.resize(kPayloadOffset + kOversizedPayload, std::byte{});
    writeU32(malformed, 16, static_cast<std::uint32_t>(kOversizedPayload));
    CHECK_FALSE(SaveState::decodeV1(malformed).has_value());
}

TEST_CASE("a v1 save state refuses invalid unit allocator and attachment state", "[save-state]") {
    UnitStore store;
    const auto parent = store.spawn({});
    const auto child = store.spawn({});
    const auto dead = store.spawn({});
    store.kill(dead);
    REQUIRE(store.attach(parent, child));

    RandomStream random{std::uint32_t{1}};
    const auto bytes = SaveState::encodeV1(
        {.tick = 42, .random = random.snapshot(), .units = store.snapshot()});
    constexpr std::size_t kPayloadOffset = 20;
    const std::size_t units = kPayloadOffset + sizeof(std::uint32_t) + readU32(bytes, kPayloadOffset);

    // IdPool starts with three generations, followed by one free-list entry for `dead`.
    std::vector<std::byte> malformed = bytes;
    const std::size_t freeIndex = units + sizeof(std::uint32_t) + 3 * sizeof(std::uint32_t)
                                  + sizeof(std::uint32_t);
    writeU32(malformed, freeIndex, std::numeric_limits<std::uint32_t>::max());
    CHECK_FALSE(SaveState::decodeV1(malformed).has_value());

    // The parent list follows the fixed-size arrays in this all-default three-slot snapshot.
    malformed = bytes;
    constexpr std::size_t kTransformBytes = 18;
    constexpr std::size_t kMotionBytes = 43;
    constexpr std::size_t kHealthBytes = 64;
    const std::size_t parents = units
                                + sizeof(std::uint32_t) + 3 * sizeof(std::uint32_t)
                                + sizeof(std::uint32_t) + sizeof(std::uint32_t)
                                + sizeof(std::uint64_t)
                                + sizeof(std::uint32_t) + 3 * sizeof(std::uint32_t)
                                + sizeof(std::uint32_t) + 3 * kTransformBytes
                                + sizeof(std::uint32_t) + 3 * kMotionBytes
                                + sizeof(std::uint32_t) + 3 * kHealthBytes
                                + sizeof(std::uint32_t) + 3 * sizeof(std::uint16_t);
    // Parent slot zero is absent; slot one names `parent` immediately after its presence flag.
    writeU32(malformed, parents + sizeof(std::uint32_t) + 2, std::numeric_limits<std::uint32_t>::max());
    CHECK_FALSE(SaveState::decodeV1(malformed).has_value());
}

TEST_CASE("a current save retains the hover motion layer and clearance", "[save-state]") {
    rm::sim::UnitStore original;
    const auto unit = original.spawn({});
    original.motion()[unit.index].hovering = true;
    original.motion()[unit.index].hoverElevation = rm::sim::Fx::fromInt(2);
    RandomStream random{std::uint32_t{1}};
    const auto bytes = SaveState::encode({.random = random.snapshot(), .units = original.snapshot()});
    const auto restored = SaveState::decode(bytes);
    REQUIRE(restored);
    REQUIRE(restored->units.motion.size() == 1);
    CHECK(restored->units.motion.front().hovering);
    CHECK(restored->units.motion.front().hoverElevation == rm::sim::Fx::fromInt(2));
    CHECK(SaveState::encode(*restored) == bytes);
}

TEST_CASE("a current save round-trips winged-flight state", "[save-state]") {
    rm::sim::UnitStore original;
    const auto flyer = original.spawn({});
    rm::sim::MoveState& motion = original.motion()[flyer.index];
    motion.canFly = true;
    motion.airState = rm::sim::MoveState::AirState::Up;
    motion.airCombatState = rm::sim::MoveState::AirCombatState::TailChase;
    motion.velocity = {rm::sim::Fx::fromInt(10), rm::sim::Fx::fromInt(1),
                       rm::sim::Fx::fromInt(-3)};
    motion.altitudeRef = rm::sim::Fx::fromInt(80);
    motion.fuelRatio = rm::sim::Fx::fromRatio(1, 2);
    motion.idleTicks = 7;
    motion.airMaxSpeedElmosPerSec = rm::sim::Fx::fromInt(160);
    motion.airCombatDeadline = 57;
    motion.airSustainedTicks = 12;
    motion.airYawVelocity = rm::sim::Fx::fromRatio(1, 3);
    motion.airWinged = true;
    motion.airKTurn = rm::sim::kFxOne;
    motion.airKMove = rm::sim::kFxOne;
    motion.airBreakOffDistance = rm::sim::Fx::fromInt(40);
    motion.airKRoll = rm::sim::Fx::fromInt(2);
    motion.airBankFactor = rm::sim::Fx::fromInt(3);
    motion.airKRollDamping = rm::sim::Fx::fromInt(1);
    motion.airCirclingTurnMult = rm::sim::Fx::fromInt(3);
    motion.airTightTurnMultiplier = rm::sim::Fx::fromRatio(51, 50);

    RandomStream random{std::uint32_t{1}};
    const auto bytes =
        SaveState::encode({.tick = 42, .random = random.snapshot(), .units = original.snapshot()});
    const auto restored = SaveState::decode(bytes);
    REQUIRE(restored.has_value());
    REQUIRE(restored->units.motion.size() == original.motion().size());
    const rm::sim::MoveState& back = restored->units.motion[flyer.index];
    CHECK(back.airState == rm::sim::MoveState::AirState::Up);
    CHECK(back.airCombatState == rm::sim::MoveState::AirCombatState::TailChase);
    CHECK(back.canFly);
    CHECK(back.velocity[0] == rm::sim::Fx::fromInt(10));
    CHECK(back.altitudeRef == rm::sim::Fx::fromInt(80));
    CHECK(back.idleTicks == 7);
    CHECK(back.airMaxSpeedElmosPerSec == rm::sim::Fx::fromInt(160));
    CHECK(back.airCombatDeadline == 57);
    CHECK(back.airSustainedTicks == 12);
    CHECK(back.airYawVelocity == motion.airYawVelocity);
    CHECK(back.airWinged);
    CHECK(back.airKTurn == motion.airKTurn);
    CHECK(back.airKMove == motion.airKMove);
    CHECK(back.airBreakOffDistance == motion.airBreakOffDistance);
    CHECK(back.airKRoll == motion.airKRoll);
    CHECK(back.airBankFactor == motion.airBankFactor);
    CHECK(back.airKRollDamping == motion.airKRollDamping);
    CHECK(back.airCirclingTurnMult == motion.airCirclingTurnMult);
    CHECK(back.airTightTurnMultiplier == motion.airTightTurnMultiplier);
    CHECK(SaveState::encode(*restored) == bytes);
}
TEST_CASE("a current save round-trips the hover-attack flag", "[save-state]") {
    // `C-412` (`Air+0x79`, SaveState v57): the CZAR's hover-attack flag is
    // spawn-copied controller state, so a mid-attack save must carry it or a
    // restored CZAR runs the winged states. Pre-v57 decodes false — the
    // unauthored default retail implies anyway.
    rm::sim::UnitStore original;
    const auto czar = original.spawn({});
    original.motion()[czar.index].canFly = true;
    original.motion()[czar.index].airHoverOverAttack = true;
    RandomStream random{std::uint32_t{1}};
    const auto bytes =
        SaveState::encode({.tick = 42, .random = random.snapshot(), .units = original.snapshot()});
    const auto restored = SaveState::decode(bytes);
    REQUIRE(restored.has_value());
    CHECK(restored->units.motion[czar.index].airHoverOverAttack);
    CHECK(SaveState::encode(*restored) == bytes);
}
TEST_CASE("a current save round-trips the FlyInWater flag", "[save-state]") {
    // `C-499`/`C-510` (`Air+0x36a`, SaveState v61): the seaplane's surface
    // datum select is spawn-copied controller state, so a mid-flight save
    // must carry it or a restored seaplane clears the waterline. Pre-v61
    // decodes false — the unauthored default retail implies anyway.
    rm::sim::UnitStore original;
    const auto plane = original.spawn({});
    original.motion()[plane.index].canFly = true;
    original.motion()[plane.index].airFlyInWater = true;
    RandomStream random{std::uint32_t{1}};
    const auto bytes =
        SaveState::encode({.tick = 42, .random = random.snapshot(), .units = original.snapshot()});
    const auto restored = SaveState::decode(bytes);
    REQUIRE(restored.has_value());
    CHECK(restored->units.motion[plane.index].airFlyInWater);
    CHECK(SaveState::encode(*restored) == bytes);
}

TEST_CASE("a current save round-trips attachment bones", "[save-state]") {
    rm::sim::UnitStore original;
    const auto parent = original.spawn({});
    const auto child = original.spawn({});
    REQUIRE(original.attach(parent, child,
                            {.parent = 3,
                             .self = 5,
                             .parentRest = {rm::sim::Fx::fromInt(10), rm::sim::Fx::fromInt(-2)},
                             .parentRestHeight = rm::sim::Fx::fromInt(4),
                             .selfRest = {rm::sim::Fx::fromInt(2), rm::sim::Fx::fromInt(1)},
                             .selfRestHeight = rm::sim::Fx::fromInt(-1)}));

    RandomStream random{std::uint32_t{1}};
    const auto bytes =
        SaveState::encode({.tick = 42, .random = random.snapshot(), .units = original.snapshot()});
    const auto restored = SaveState::decode(bytes);
    REQUIRE(restored.has_value());
    const rm::sim::UnitStore back{restored->units};
    const auto bones = back.attachmentBonesOf(child);
    CHECK(bones.parent == 3);
    CHECK(bones.self == 5);
    CHECK(bones.parentRest[0] == rm::sim::Fx::fromInt(10));
    CHECK(bones.parentRest[1] == rm::sim::Fx::fromInt(-2));
    CHECK(bones.parentRestHeight == rm::sim::Fx::fromInt(4));
    CHECK(bones.selfRest[0] == rm::sim::Fx::fromInt(2));
    CHECK(bones.selfRest[1] == rm::sim::Fx::fromInt(1));
    CHECK(bones.selfRestHeight == rm::sim::Fx::fromInt(-1));
    CHECK(SaveState::encode(*restored) == bytes);
}

TEST_CASE("a current save round-trips the wreck pool", "[save-state]") {
    // One drained wreck, one removed (tombstone plus slot reuse), and the revision
    // the decal rebuild watches — all three must survive, and the re-encode must
    // match byte for byte.
    rm::sim::FeatureStore original;
    const auto first = original.add(rm::sim::Feature{
        .at = {rm::sim::Fx::fromInt(10), rm::sim::Fx{}, rm::sim::Fx::fromInt(20)},
        .radiusElmos = rm::sim::Fx::fromInt(4),
        .fromType = 2,
        .armyIndex = 1,
        .health = rm::sim::Mag::fromInt(100),
        .maximumHealth = rm::sim::Mag::fromInt(100),
        .maximumMassReclaim = rm::sim::Mag::fromInt(90),
        .maximumEnergyReclaim = rm::sim::Mag{},
        .massRemaining = rm::sim::Mag::fromInt(50),
        .energyRemaining = rm::sim::Mag{},
        .reclaimWorkRemaining = rm::sim::Mag::fromInt(50),
        .reclaimWorkTotal = rm::sim::Mag::fromInt(90),
        .reclaimFraction = rm::sim::Fx::fromRatio(5, 9),
        .maximumReclaimPerBuildRate = rm::sim::Fx::fromInt(10),
        .reclaimPerBuildRate = rm::sim::Fx::fromInt(10)});
    const auto second = original.add(rm::sim::Feature{.radiusElmos = rm::sim::Fx::fromInt(2)});
    original.remove(second);
    const auto third = original.add(rm::sim::Feature{.radiusElmos = rm::sim::Fx::fromInt(6)});
    REQUIRE(third.index == second.index);
    REQUIRE(original.revision() == 4);

    RandomStream random{std::uint32_t{1}};
    const auto bytes = SaveState::encode({.tick = 42,
                                          .random = random.snapshot(),
                                          .units = rm::sim::UnitStore{}.snapshot(),
                                          .features = original.snapshot()});
    const auto restored = SaveState::decode(bytes);
    REQUIRE(restored.has_value());
    REQUIRE(restored->features.has_value());
    const rm::sim::FeatureStore back{*restored->features};
    REQUIRE(back.slotAlive(first.index));
    const rm::sim::Feature* wreck = back.find(first);
    REQUIRE(wreck != nullptr);
    CHECK(wreck->at[0] == rm::sim::Fx::fromInt(10));
    CHECK(wreck->at[2] == rm::sim::Fx::fromInt(20));
    CHECK(wreck->radiusElmos == rm::sim::Fx::fromInt(4));
    CHECK(wreck->fromType == 2);
    CHECK(wreck->armyIndex == 1);
    CHECK(wreck->massRemaining == rm::sim::Mag::fromInt(50));
    CHECK(wreck->reclaimWorkTotal == rm::sim::Mag::fromInt(90));
    CHECK(wreck->reclaimFraction == rm::sim::Fx::fromRatio(5, 9));
    CHECK(wreck->maximumReclaimPerBuildRate == rm::sim::Fx::fromInt(10));
    CHECK(back.find(second) == nullptr);
    REQUIRE(back.slotAlive(third.index));
    CHECK(back.find(third)->radiusElmos == rm::sim::Fx::fromInt(6));
    CHECK(back.revision() == 4);
    CHECK(SaveState::encode(*restored) == bytes);
}

TEST_CASE("a save without wrecks keeps null features", "[save-state]") {
    RandomStream random{std::uint32_t{1}};
    const auto bytes = SaveState::encode(
        {.tick = 42, .random = random.snapshot(), .units = rm::sim::UnitStore{}.snapshot()});
    const auto restored = SaveState::decode(bytes);
    REQUIRE(restored.has_value());
    CHECK_FALSE(restored->features.has_value());
    CHECK(SaveState::encode(*restored) == bytes);
}

TEST_CASE("a current save round-trips the projectile pool", "[save-state]") {
    // The v35 section carries every field the state hash walks, so a shot
    // saved mid-flight restores byte-identical — and a scene with no
    // projectile list keeps the null-vs-empty distinction `features` made.
    RandomStream random{std::uint32_t{1}};
    SaveState state{.tick = 42,
                    .random = random.snapshot(),
                    .units = rm::sim::UnitStore{}.snapshot()};
    state.projectiles = std::vector<rm::sim::Projectile>{{
        .position = {rm::sim::Fx::fromInt(10), rm::sim::Fx::fromInt(3),
                     rm::sim::Fx::fromInt(-7)},
        .velocity = {rm::sim::Fx::fromInt(4), rm::sim::Fx::fromInt(-1),
                     rm::sim::Fx::fromInt(2)},
        .damage = rm::unitdef::flatDamage(rm::sim::Mag::fromInt(40)),
        .damageRadiusElmos = rm::sim::Fx::fromInt(2),
        .targetLayers = rm::unitdef::TargetLayerMask::Both,
        .firedBy = rm::sim::UnitId{.index = 5, .generation = 3},
        .guidanceTarget = rm::sim::UnitId{.index = 9, .generation = 1},
        .turnPerTick = 512,
        .accelerationPerTickSquared = rm::sim::Fx::fromRatio(1, 4),
        .maxSpeedPerTick = rm::sim::Fx::fromInt(8),
        .firedByArmy = 1,
        .interceptor = true,
        .arc = rm::unitdef::BallisticArc::High,
        .ticksRemaining = 17,
        .pendingImpact = rm::sim::ImpactType::Unit,
        .maxHealth = rm::sim::Mag::fromInt(25),
        .health = rm::sim::Mag::fromInt(11),
        .categories = {"MISSILE", "TACTICAL"},
        .impactTarget = rm::sim::UnitId{.index = 9, .generation = 1},
        .desiredShooterCap = 2,
        .hitAssignedTarget = true,
    }};
    const auto bytes = SaveState::encode(state);
    const auto restored = SaveState::decode(bytes);
    REQUIRE(restored.has_value());
    REQUIRE(restored->projectiles.has_value());
    REQUIRE(restored->projectiles->size() == 1);
    const rm::sim::Projectile& shot = restored->projectiles->front();
    CHECK(shot.position[0] == rm::sim::Fx::fromInt(10));
    CHECK(shot.velocity[2] == rm::sim::Fx::fromInt(2));
    CHECK(shot.damage.base == rm::sim::Mag::fromInt(40));
    CHECK(shot.guidanceTarget == rm::sim::UnitId{.index = 9, .generation = 1});
    CHECK(shot.turnPerTick == 512);
    CHECK(shot.interceptor);
    CHECK(shot.arc == rm::unitdef::BallisticArc::High);
    CHECK(shot.pendingImpact == rm::sim::ImpactType::Unit);
    CHECK(shot.maxHealth == rm::sim::Mag::fromInt(25));
    CHECK(shot.health == rm::sim::Mag::fromInt(11));
    CHECK(shot.categories == std::vector<std::string>{"MISSILE", "TACTICAL"});
    CHECK(shot.impactTarget == rm::sim::UnitId{.index = 9, .generation = 1});
    CHECK(shot.desiredShooterCap == 2);
    CHECK(shot.hitAssignedTarget);
    CHECK(SaveState::encode(*restored) == bytes);
}

TEST_CASE("a save without projectiles keeps the null pool", "[save-state]") {
    RandomStream random{std::uint32_t{1}};
    const auto bytes = SaveState::encode(
        {.tick = 42, .random = random.snapshot(), .units = rm::sim::UnitStore{}.snapshot()});
    const auto restored = SaveState::decode(bytes);
    REQUIRE(restored.has_value());
    CHECK_FALSE(restored->projectiles.has_value());
    CHECK(SaveState::encode(*restored) == bytes);
}
