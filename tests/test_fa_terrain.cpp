// Player-perspective coverage for terrain claims (see docs/fa-exe-analysis-plan.md).
//
// WP-37's mutable-terrain claims: wrecks as non-obstacles (C-287), scorch as a
// visual-only write (C-291), and the water gate on impact marks (C-292). The
// claims that name machinery this engine does not have — FlattenMapRect
// (C-286), the terrain-type blocking LUT (C-288), SetTerrainTypeRect (C-289) —
// are reported as unimplemented rather than tested.

#include "app/Match.hpp"
#include "app/Scene.hpp"
#include "app/SceneBuild.hpp"
#include "core/data/MoveDef.hpp"
#include "core/map/HeightField.hpp"
#include "core/sim/Combat.hpp"
#include "core/sim/Events.hpp"
#include "core/sim/FeatureStore.hpp"
#include "core/sim/Pathfinding.hpp"
#include "core/sim/SaveState.hpp"
#include "core/sim/Skirmish.hpp"
#include "core/sim/Terrain.hpp"
#include "core/sim/StateHash.hpp"
#include "core/sim/UnitCatalog.hpp"
#include "core/sim/UnitStore.hpp"

#include "support/FxMatchers.hpp"
#include "support/TestRoster.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <vector>

namespace {

/// A flat field of `squares` squares, every corner at `height` elmos.
[[nodiscard]] rm::HeightField flatField(int squares, float height) {
    rm::HeightField field;
    field.squaresX = squares;
    field.squaresZ = squares;
    field.baseHeight = height;
    field.heightScale = 1.0f;
    field.raw.assign(field.sampleCount(), std::uint16_t{0});
    return field;
}

/// The cell index under a world position, for assertions about one cell.
[[nodiscard]] int cellOf(const rm::sim::PassabilityGrid& grid, float x, float z) {
    return grid.cellAtWorld(rm::test::fx(z)) * grid.cellsX
           + grid.cellAtWorld(rm::test::fx(x));
}

/// A scene wired the way `advanceMatch` needs it: two armies, one human player,
/// and the water plane the caller states.
[[nodiscard]] rm::app::UnitScene makeScene(bool water, float level) {
    rm::app::UnitScene scene;
    scene.hasWater = water;
    scene.waterLevelElmos = level;
    scene.armies = rm::sim::freeForAll(2);
    scene.players = rm::sim::onePlayerPerArmy(2, 0);
    scene.playerArmy = 0;
    scene.economies.resize(2);
    scene.commandersEver.assign(2, 0);
    return scene;
}

/// The first event of a kind in the queue, or nullptr — `all().front()` would
/// assert on whichever event happened to be emitted first, not the one asked for.
[[nodiscard]] const rm::sim::Event* firstOf(const rm::sim::EventQueue& events,
                                            rm::sim::EventKind kind) {
    for (const rm::sim::Event& event : events.all()) {
        if (event.kind == kind) {
            return &event;
        }
    }
    return nullptr;
}

/// An empty roster for tests that consult `blockingCells` for the prop side only.
/// `UnitStore` has a default-constructed empty state — no spawn, no reindex, the
/// store reports slot 0 as not alive — which is the `blockingCells` input the
/// footprinted-prop test wants when it has no units to claim the grid.
[[nodiscard]] rm::test::Roster rosterEmpty() {
    return rm::test::Roster{};
}

} // namespace

TEST_CASE("C-287: a wreck does not block the ground it died on", "[fa-terrain]") {
    // Retail's wrecks are footprint-less props: `DefaultWreckage_prop.bp`
    // carries no Footprint, so a death writes nothing to the occupancy grid.
    // Ours reaches the same outcome by omission — a wreck is created with
    // `footprintSquaresX == 0 && footprintSquaresZ == 0`, and `blockingCells`
    // skips a feature whose footprint axes are both zero — and this pins it at
    // the observable seam: the blocking layer the path service is handed.
    const rm::HeightField field = flatField(128, 0.0f);
    const rm::sim::PassabilityGrid grid = rm::sim::buildPassability(field, 0.0f);

    rm::test::Roster roster;
    rm::unitdef::UnitDef structure;
    structure.name = "test_structure";
    structure.wreckMass = rm::test::mag(100.0f);
    const rm::UnitTypeIndex type = roster.addType(structure);
    const rm::sim::UnitId building = roster.add(type, 512.0f, 200.0f, 0, 500.0f);
    // A building: it cannot move, and it is big enough to claim its cell.
    roster.motion(building).speedPerTick = rm::sim::Fx{};
    roster.motion(building).radiusElmos = rm::test::fx(40.0f);

    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    std::vector<rm::sim::Economy> economies(2);
    const std::vector<int> commandersEver(2, 0);
    rm::sim::FeatureStore features;
    rm::sim::Match match{.armies = armies,
                         .economies = economies,
                         .features = &features,
                         .commandersEver = commandersEver};
    const rm::sim::Terrain terrain{field};

    // While it stands, the structure claims the cells under it — the ordinary
    // blocking behaviour the wreck must NOT inherit.
    (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain);
    const int site = cellOf(grid, 512.0f, 200.0f);
    REQUIRE(rm::sim::blockingCells(roster.store, grid, nullptr)[static_cast<std::size_t>(site)]
            == 1);

    // It dies. The wreck feature exists — reclaim and the scorch decal both
    // read it — but the ground under it is free again.
    roster.health(building).current = rm::sim::Mag{};
    (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain);
    REQUIRE(features.size() == 1);

    const std::vector<std::uint8_t> blocked =
        rm::sim::blockingCells(roster.store, grid, &features);
    CHECK(std::ranges::none_of(blocked, [](std::uint8_t cell) { return cell != 0; }));

    // And a route asked for across the corpse's cell goes THROUGH it: the
    // flow field the path service would build over this blocking layer walks
    // the straight corridor rather than detouring around a grave.
    const auto shared = std::make_shared<rm::sim::PassabilityGrid>(grid);
    rm::sim::FlowField flow(shared, grid.cellAtWorld(rm::test::fx(900.0f)),
                            grid.cellAtWorld(rm::test::fx(200.0f)), blocked);
    const int start = cellOf(grid, 200.0f, 200.0f);
    const int starts[]{start};
    for (int i = 0; i < 64 && flow.reach(start) == rm::sim::FlowField::Reach::Pending;
         ++i) {
        flow.stepUntil(starts, 1000);
    }
    REQUIRE(flow.reach(start) == rm::sim::FlowField::Reach::Reached);
    const auto route = flow.route(rm::test::fx(200.0f), rm::test::fx(200.0f),
                                  rm::test::fx(900.0f), rm::test::fx(200.0f));
    REQUIRE_FALSE(route.empty());
    const bool throughWreck = std::ranges::any_of(route, [&](const auto& point) {
        return cellOf(grid, rm::test::asFloat(point[0]), rm::test::asFloat(point[1]))
               == site;
    });
    CHECK(throughWreck);
}

TEST_CASE("C-291: an impact mark is a decal write the sim cannot see", "[fa-terrain]") {
    // `CreateSplat`/`CreateDecal` write only decal-buffer state — no
    // heightfield, occupancy or pathing access. The observable form of that
    // here: noting a mark changes nothing the sim owns. The feature store is
    // the sim's record of what is on the ground, and the hash is the sim's
    // whole state; both must be identical before and after the write.
    rm::app::UnitScene scene = makeScene(false, 0.0f);

    rm::test::Roster roster;
    rm::unitdef::UnitDef tank;
    tank.name = "test_tank";
    const rm::UnitTypeIndex type = roster.addType(tank);
    (void)roster.add(type, 200.0f, 200.0f, 0, 500.0f);

    rm::sim::FeatureStore features;
    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    std::vector<rm::sim::Economy> economies(2);
    const std::vector<int> commandersEver(2, 0);
    rm::sim::Match match{.armies = armies,
                         .economies = economies,
                         .features = &features,
                         .commandersEver = commandersEver};
    const rm::StateHash before = rm::sim::hashMatch(roster.store, match);

    rm::app::noteImpactMark(scene, 300.0f, 300.0f);
    REQUIRE(scene.impactMarks.size() == 1);

    CHECK(features.size() == 0);
    CHECK(rm::sim::hashMatch(roster.store, match) == before);
}

TEST_CASE("C-292: a shot into the sea leaves no scorch", "[fa-terrain]") {
    // The gate the claim describes — scorch on `targetType=='Terrain'|'Prop'`,
    // nothing for water — lives where the app consumes `ProjectileImpact`
    // events (Match.cpp): only Terrain and Prop impacts call `noteImpactMark`.
    // Driven end to end: a projectile that expires under the water plane
    // resolves as `Underwater` and marks nothing; one that reaches dry ground
    // resolves as `Terrain` and marks it.
    rm::HeightField field = flatField(128, 0.0f);

    SECTION("underwater expiry") {
        rm::app::UnitScene scene = makeScene(true, 32.0f);
        rm::app::PassabilitySet passability{field, true, 32.0f};
        rm::vfs::Vfs content;
        rm::app::MatchRunner runner =
            rm::app::makeMatchRunner(scene, field, passability, content, {}, {});
        runner.scripts.clear();

        // One tick of lifetime, flying level at y = 10 — under the 32-elmo
        // water plane, over the seabed at 0. It runs out submerged: an
        // `Underwater` impact, which the scorch gate ignores.
        scene.projectiles.push_back(rm::sim::Projectile{
            .position = rm::test::at(500, 10, 500),
            .velocity = rm::test::at(0, 0, 10),
            .firedByArmy = 0,
            .ticksRemaining = 1,
        });
        (void)rm::app::advanceMatch(runner, 0, 0.0f);
        // C-173: the contact is detected this tick and DELIVERED at the start of
        // the next — the event lands on the second advance.
        (void)rm::app::advanceMatch(runner, 1, 0.0f);

        REQUIRE(scene.events.count(rm::sim::EventKind::ProjectileImpact) == 1);
        const rm::sim::Event* impact =
            firstOf(scene.events, rm::sim::EventKind::ProjectileImpact);
        REQUIRE(impact != nullptr);
        CHECK(impact->impactType == rm::sim::ImpactType::Underwater);
        CHECK(scene.impactMarks.empty());
    }

    SECTION("a terrain collision on the seabed cannot leave a dry crater") {
        rm::app::UnitScene scene = makeScene(true, 32.0f);
        rm::app::PassabilitySet passability{field, true, 32.0f};
        rm::vfs::Vfs content;
        auto runner = rm::app::makeMatchRunner(scene, field, passability, content, {}, {});
        runner.scripts.clear();
        auto& shot = scene.projectiles.emplace_back();
        shot.position = rm::test::at(500, 0, 500);
        shot.firedByArmy = 0;
        shot.pendingImpact = rm::sim::ImpactType::Terrain;
        shot.visualId = "/projectiles/AIFSonanceShell02/AIFSonanceShell02_proj.bp";
        (void)rm::app::advanceMatch(runner, 0, 0.0f);
        REQUIRE(scene.events.count(rm::sim::EventKind::ProjectileImpact) == 1);
        CHECK(scene.impactMarks.empty());
    }

    SECTION("dry ground impact") {
        rm::app::UnitScene scene = makeScene(false, 0.0f);
        rm::app::PassabilitySet passability{field, false, 0.0f};
        rm::vfs::Vfs content;
        rm::app::MatchRunner runner =
            rm::app::makeMatchRunner(scene, field, passability, content, {}, {});
        runner.scripts.clear();

        // The same one-tick shot, falling onto dry ground: a `Terrain` impact,
        // which is the mark's whole reason to exist.
        scene.projectiles.push_back(rm::sim::Projectile{
            .position = rm::test::at(500, 20, 500),
            .velocity = rm::test::at(0, -40, 0),
            .firedByArmy = 0,
            .ticksRemaining = 1,
        });
        (void)rm::app::advanceMatch(runner, 0, 0.0f);
        // C-173: the contact is detected this tick and DELIVERED at the start of
        // the next — the event lands on the second advance.
        (void)rm::app::advanceMatch(runner, 1, 0.0f);

        REQUIRE(scene.events.count(rm::sim::EventKind::ProjectileImpact) == 1);
        const rm::sim::Event* impact =
            firstOf(scene.events, rm::sim::EventKind::ProjectileImpact);
        REQUIRE(impact != nullptr);
        CHECK(impact->impactType == rm::sim::ImpactType::Terrain);
        CHECK(scene.impactMarks.size() == 1);
    }

    SECTION("a unit hit marks the victim, not the ground") {
        rm::app::UnitScene scene = makeScene(false, 0.0f);
        rm::unitdef::UnitDef tank;
        tank.name = "test_tank";
        scene.definitions.push_back(tank);
        const rm::UnitTypeIndex type =
            scene.catalog.add(&scene.definitions.back(), rm::app::gAppTickRate);
        scene.setTypeTraits(type, rm::data::moveDefFor(tank), 1.0f);
        const rm::sim::UnitId victim = scene.store.spawn(rm::sim::UnitStore::Spawn{
            .type = type,
            .transform = {.x = rm::test::fx(500.0f), .z = rm::test::fx(500.0f)},
            .motion = rm::app::motionFor(tank, 1),
            .health = rm::sim::initialHealth(rm::test::mag(100.0f)),
        });
        // A hittable body: the bare def derives no collision radius, and a
        // zero-radius unit is not a body the sweep can strike.
        scene.store.motion()[victim.index].radiusElmos = rm::test::fx(8.0f);

        rm::app::PassabilitySet passability{field, false, 0.0f};
        rm::vfs::Vfs content;
        rm::app::MatchRunner runner =
            rm::app::makeMatchRunner(scene, field, passability, content, {}, {});
        runner.scripts.clear();

        // A shot arriving on the victim's body: a `Unit` impact, not ground.
        scene.projectiles.push_back(rm::sim::Projectile{
            .position = rm::test::at(500, 1, 480),
            .velocity = rm::test::at(0, 0, 20),
            .damage = rm::unitdef::flatDamage(rm::test::mag(10.0f)),
            .targetLayers = rm::unitdef::TargetLayerMask::Surface,
            .firedByArmy = 0,
            .ticksRemaining = 1,
        });
        (void)rm::app::advanceMatch(runner, 0, 0.0f);
        // C-173: the contact is detected this tick and DELIVERED at the start of
        // the next — the event lands on the second advance.
        (void)rm::app::advanceMatch(runner, 1, 0.0f);

        REQUIRE(scene.events.count(rm::sim::EventKind::ProjectileImpact) == 1);
        const rm::sim::Event* impact =
            firstOf(scene.events, rm::sim::EventKind::ProjectileImpact);
        REQUIRE(impact != nullptr);
        CHECK(impact->impactType == rm::sim::ImpactType::Unit);
        CHECK(scene.impactMarks.empty());
    }
}
TEST_CASE("C-290: a beam striking terrain leaves scorch at the strike point", "[fa-terrain]") {
    // Retail's collision beams scorch through `ScorchThread`
    // (`lua/sim/collisionbeams/*_collisionbeam.lua`: `OnImpact` forks the
    // thread on a non-shield/water/air impact; the thread lays `CreateSplat`
    // marks at the beam's tracked end while it dwells). A beam is hitscan —
    // no projectile, no `ProjectileImpact` — so the `BeamFired` event is the
    // only record of where the strike landed, and the app must note the mark
    // from it. Water strikes leave nothing, matching the C-292 gate.
    SECTION("a terrain strike marks, a water strike does not") {
        rm::app::UnitScene scene = makeScene(true, 32.0f);
        rm::sim::Event land{};
        land.kind = rm::sim::EventKind::BeamFired;
        land.at = rm::test::at(500, 40, 500);
        (void)rm::app::noteBeamScorch(scene, land, 40.0f, 32.0f);
        REQUIRE(scene.impactMarks.size() == 1);
        CHECK(scene.impactMarks[0].x == Catch::Approx(500.0f));
        CHECK(scene.impactMarks[0].z == Catch::Approx(500.0f));
        CHECK(scene.impactMarks[0].blastRadiusElmos == 0.0f);
        rm::sim::Event sea{};
        sea.kind = rm::sim::EventKind::BeamFired;
        sea.at = rm::test::at(600, 10, 600);
        (void)rm::app::noteBeamScorch(scene, sea, 10.0f, 32.0f);
        CHECK(scene.impactMarks.size() == 1);
    }
    SECTION("a beam that struck a hull scorches nothing through the match drain") {
        // Retail forks `ScorchThread` only when the beam's `OnImpact` sees a
        // non-shield/water/air impact (`lua/sim/collisionbeams/*_collisionbeam.lua`
        // terrain, so the drain must note nothing for it. Same rig as before
        // — a turreted beam tank with vision vs a LAND victim in range — but
        // firing means the `BeamFired` strike landed on the victim's hull (the
        // event names it as instigator, `Combat.cpp`), so the ground stays
        // clean.
        rm::app::UnitScene scene = makeScene(false, 0.0f);
        rm::unitdef::Weapon gun;
        gun.label = "BeamGun";
        gun.beam = true;
        gun.role = rm::unitdef::WeaponRole::DirectFire;
        gun.targetPriorities = {{"LAND"}};
        gun.damage = rm::test::mag(10.0f);
        gun.maxRange = rm::test::fx(600.0f);
        gun.rateOfFire = 1.0f;
        gun.turreted = true;
        gun.muzzleVelocityElmosPerSecond = 100.0f;
        rm::unitdef::UnitDef gunner;
        gunner.name = "test_beam_tank";
        gunner.visionRadiusElmos = 600.0f;
        gunner.weapons.push_back(gun);
        rm::unitdef::UnitDef target;
        target.name = "test_target";
        target.categories = {"LAND"};
        scene.definitions.push_back(gunner);
        scene.definitions.push_back(target);
        const rm::UnitTypeIndex gunnerType =
            scene.catalog.add(&scene.definitions[scene.definitions.size() - 2],
                              rm::app::gAppTickRate);
        const rm::UnitTypeIndex targetType =
            scene.catalog.add(&scene.definitions.back(), rm::app::gAppTickRate);
        scene.setTypeTraits(gunnerType, rm::data::moveDefFor(gunner), 1.0f);
        scene.setTypeTraits(targetType, rm::data::moveDefFor(target), 1.0f);
        (void)scene.store.spawn(rm::sim::UnitStore::Spawn{
            .type = gunnerType,
            .transform = {.x = rm::test::fx(400.0f), .z = rm::test::fx(500.0f)},
            .motion = rm::app::motionFor(gunner, 0),
            .health = rm::sim::initialHealth(rm::test::mag(100.0f)),
        });
        (void)scene.store.spawn(rm::sim::UnitStore::Spawn{
            .type = targetType,
            .transform = {.x = rm::test::fx(500.0f), .z = rm::test::fx(500.0f)},
            .motion = rm::app::motionFor(target, 1),
            .health = rm::sim::initialHealth(rm::test::mag(100.0f)),
        });
        rm::HeightField field = flatField(128, 0.0f);
        rm::app::PassabilitySet passability{field, false, 0.0f};
        rm::vfs::Vfs content;
        rm::app::MatchRunner runner =
            rm::app::makeMatchRunner(scene, field, passability, content, {}, {});
        runner.scripts.clear();
        for (int tick = 0; tick < 30; ++tick) {
            (void)rm::app::advanceMatch(runner, tick, 0.0f);
        }
        CHECK(scene.impactMarks.empty());
    }
}

TEST_CASE("C-290: only ScorchThread beam classes scorch", "[fa-terrain]") {
    // Retail's scorch opt-out (`lua/sim/collisionbeams/*_collisionbeam.lua`
    // C-290): 10 exported thread bodies fork `ScorchThread` on a
    // non-shield/water/air impact (`QuantumBeamGenerator`,
    // `MicrowaveLaser01/02`, `PhasonLaser`, `UnstablePhasonLaser`,
    // `UltraChromatic/02`, `TDFHiro`, `OrbitalDeathLaser`,
    // `ExperimentalPhasonLaser` — plus the unexported
    // `LightningSmallSurfaceCollisionBeam`, same body); the rest — `Ginsu`,
    // `ParticleCannon`, `Zapper`, `DisruptorBeam`, the FX-only
    // `TractorClaw` — lay nothing. The gate is a per-class table consulted
    // from the `BeamFired` event's beam class: a scorch-less class marks
    // nothing, a scorching class marks through the same water gate as before.
    CHECK_FALSE(rm::app::beamClassScorches("GinsuCollisionBeam"));
    CHECK_FALSE(rm::app::beamClassScorches("ParticleCannonCollisionBeam"));
    CHECK_FALSE(rm::app::beamClassScorches("ZapperCollisionBeam"));
    CHECK_FALSE(rm::app::beamClassScorches("DisruptorBeamCollisionBeam"));
    CHECK_FALSE(rm::app::beamClassScorches("TractorClawCollisionBeam"));
    CHECK(rm::app::beamClassScorches("QuantumBeamGeneratorCollisionBeam"));
    CHECK(rm::app::beamClassScorches("MicrowaveLaserCollisionBeam01"));
    CHECK(rm::app::beamClassScorches("MicrowaveLaserCollisionBeam02"));
    CHECK(rm::app::beamClassScorches("PhasonLaserCollisionBeam"));
    CHECK(rm::app::beamClassScorches("ExperimentalPhasonLaserCollisionBeam"));
    CHECK(rm::app::beamClassScorches("UnstablePhasonLaserCollisionBeam"));
    CHECK(rm::app::beamClassScorches("UltraChromaticBeamGeneratorCollisionBeam"));
    CHECK(rm::app::beamClassScorches(
        "UltraChromaticBeamGeneratorCollisionBeam02"));
    CHECK(rm::app::beamClassScorches("TDFHiroCollisionBeam"));
    CHECK(rm::app::beamClassScorches("OrbitalDeathLaserCollisionBeam"));
    CHECK(rm::app::beamClassScorches("LightningSmallSurfaceCollisionBeam"));
    // Unknown classes scorch: retail's default `CollisionBeam` base lays no
    // `ScorchThread`, but an unrecognised name is a content gap, not a proved
    // opt-out — failing closed would silently drop scorch for every future
    // beam.
    CHECK(rm::app::beamClassScorches("SomeFutureCollisionBeam"));
    // End to end through the helper: a scorch-less class leaves no mark even
    // above dry ground; a scorching class marks.
    rm::app::UnitScene dry = makeScene(false, 0.0f);
    rm::sim::Event zapper{};
    zapper.kind = rm::sim::EventKind::BeamFired;
    zapper.at = rm::test::at(500, 40, 500);
    (void)rm::app::noteBeamScorch(dry, zapper, 40.0f, 0.0f, 0,
                                  "ZapperCollisionBeam");
    CHECK(dry.impactMarks.empty());
    (void)rm::app::noteBeamScorch(dry, zapper, 40.0f, 0.0f, 0,
                                  "QuantumBeamGeneratorCollisionBeam");
    CHECK(dry.impactMarks.size() == 1);
}
TEST_CASE("C-290: a dwelling beam lays a trail along its tracked end", "[fa-terrain]") {
    // Retail's `ScorchThread` (`lua/sim/collisionbeams/*_collisionbeam.lua`
    // C-290) lays one `CreateSplat` per pass at the beam's tracked end while
    // it dwells — a moving strike point draws a continuous line, not one point
    // per shot. A beam that fires twice from the same shooter with its end
    // dragged across dry ground must therefore leave marks spanning the drag,
    // not a doubled mark at one end.
    rm::app::UnitScene scene = makeScene(false, 0.0f);
    rm::sim::Event first{};
    first.kind = rm::sim::EventKind::BeamFired;
    first.unit = rm::sim::UnitId{0, 1};
    first.at = rm::test::at(500, 40, 500);
    (void)rm::app::noteBeamScorch(scene, first, 40.0f, 0.0f);
    rm::sim::Event second{};
    second.kind = rm::sim::EventKind::BeamFired;
    second.unit = first.unit;
    second.at = rm::test::at(560, 40, 500);
    (void)rm::app::noteBeamScorch(scene, second, 40.0f, 0.0f);
    REQUIRE(scene.impactMarks.size() >= 2);
    const bool spansDrag = std::ranges::any_of(scene.impactMarks, [](const auto& mark) {
        return mark.x > 505.0f && mark.x < 555.0f;
    });
    CHECK(spansDrag);
}
TEST_CASE("C-290: beam scorch retires at retail's fixed thread lifetime", "[fa-terrain]") {
    // Retail's `ScorchThread` (`lua/sim/collisionbeams/*_collisionbeam.lua`
    // C-290) lays its own `CreateSplat` at the tracked end — NOT through
    // `CreateScorchMarkSplat` — so its args are fixed per class, not the
    // explosion spread: the unnamed default reads 100 s. An explosion mark
    // must still survive that floor; a beam mark must be gone by it.
    const rm::HeightField field = flatField(128, 0.0f);
    const rm::sim::TickRate rate{};
    const rm::TickIndex floor = rate.ticks(rm::sim::seconds(100.0f));  // ticks, s (C-290)
    rm::app::UnitScene scene = makeScene(false, 0.0f);
    rm::sim::Event beam{};
    beam.kind = rm::sim::EventKind::BeamFired;
    beam.unit = rm::sim::UnitId{0, 1};
    beam.at = rm::test::at(500, 40, 500);
    (void)rm::app::noteBeamScorch(scene, beam, 40.0f, 0.0f, 0);
    rm::app::noteImpactMark(scene, 600.0f, 600.0f, 0.0f, 0);
    REQUIRE(scene.impactMarks.size() == 2);
    rm::app::refreshWreckDecals(scene, field, floor);
    CHECK(scene.impactMarks.size() == 1);
    CHECK(scene.impactMarks[0].x == Catch::Approx(600.0f));
}

TEST_CASE("C-290: beam scorch lifetimes follow the thread's own CreateSplat args", "[fa-terrain]") {
    // `lua/sim/collisionbeams/*_collisionbeam.lua` C-290: each `ScorchThread`
    // passes its own (LOD, lifetime) pair to `CreateSplat` (6th/7th args) —
    // quantum (200, 150), orbital (250, 100), microwave01 (200, 100). Each
    // class's mark must retire at its own thread's lifetime.
    const rm::HeightField field = flatField(128, 0.0f);
    const rm::sim::TickRate rate{};
    const rm::TickIndex life100 = rate.ticks(rm::sim::seconds(100.0f));  // ticks, s (C-290)
    const rm::TickIndex life150 = rate.ticks(rm::sim::seconds(150.0f));  // ticks, s (C-290)
    rm::app::UnitScene scene = makeScene(false, 0.0f);
    rm::sim::Event beam{};
    beam.kind = rm::sim::EventKind::BeamFired;
    beam.at = rm::test::at(500, 40, 500);
    beam.unit = rm::sim::UnitId{0, 1};
    (void)rm::app::noteBeamScorch(scene, beam, 40.0f, 0.0f, 0,
                                  "OrbitalDeathLaserCollisionBeam");
    beam.at = rm::test::at(520, 40, 500);
    beam.unit = rm::sim::UnitId{0, 2};
    (void)rm::app::noteBeamScorch(scene, beam, 40.0f, 0.0f, 0,
                                  "QuantumBeamGeneratorCollisionBeam");
    beam.at = rm::test::at(540, 40, 500);
    beam.unit = rm::sim::UnitId{0, 3};
    (void)rm::app::noteBeamScorch(scene, beam, 40.0f, 0.0f, 0,
                                  "MicrowaveLaserCollisionBeam01");
    REQUIRE(scene.impactMarks.size() == 3);
    rm::app::refreshWreckDecals(scene, field, life100);
    REQUIRE(scene.impactMarks.size() == 1);
    CHECK(scene.impactMarks[0].x == Catch::Approx(520.0f));
    rm::app::refreshWreckDecals(scene, field, life150);
    CHECK(scene.impactMarks.empty());
}
TEST_CASE("C-290: beam scorch LOD follows the thread's own CreateSplat args", "[fa-terrain]") {
    // `lua/sim/collisionbeams/*_collisionbeam.lua` C-290: each `ScorchThread`
    // passes its own LOD (`CreateSplat` 6th arg) — microwave01 200, quantum
    // 200, orbital 250. A beam mark must carry its own thread's LOD, not the
    // 200-350 explosion spread (`defaultexplosions.lua:613,629`).
    rm::app::UnitScene scene = makeScene(false, 0.0f);
    rm::sim::Event beam{};
    beam.kind = rm::sim::EventKind::BeamFired;
    beam.unit = rm::sim::UnitId{0, 1};
    beam.at = rm::test::at(500, 40, 500);
    (void)rm::app::noteBeamScorch(scene, beam, 40.0f, 0.0f, 0,
                                  "MicrowaveLaserCollisionBeam01");
    REQUIRE(scene.impactMarks.size() == 1);
    CHECK(scene.impactMarks[0].lod == 200);
    beam.unit = rm::sim::UnitId{1, 1};
    beam.at = rm::test::at(520, 40, 500);
    (void)rm::app::noteBeamScorch(scene, beam, 40.0f, 0.0f, 0,
                                  "QuantumBeamGeneratorCollisionBeam");
    REQUIRE(scene.impactMarks.size() == 2);
    CHECK(scene.impactMarks[1].lod == 200);
    beam.unit = rm::sim::UnitId{2, 1};
    beam.at = rm::test::at(540, 40, 500);
    (void)rm::app::noteBeamScorch(scene, beam, 40.0f, 0.0f, 0,
                                  "OrbitalDeathLaserCollisionBeam");
    REQUIRE(scene.impactMarks.size() == 3);
    CHECK(scene.impactMarks[2].lod == 250);
}
TEST_CASE("C-290: every ScorchThread class retires at its own CreateSplat args", "[fa-terrain]") {
    // Per-class corpus audit (`lua/sim/collisionbeams/*_collisionbeam.lua`
    // C-290): the LOD/lifetime pair each `ScorchThread` passes to `CreateSplat`
    // (6th/7th args) is fixed per thread body — quantum (200, 150), orbital
    // (250, 100), microwave01/02 and phason (200, 100), unstable phason
    // (250, 100), hiro (100, 70), ultra/ultra02 (70, 50), experimental phason
    // and lightning-surface (100, 100). Each class's mark must carry its own
    // pair, not one shared constant.
    CHECK(rm::app::beamClassLod("QuantumBeamGeneratorCollisionBeam") == 200);
    CHECK(rm::app::beamClassLifetimeSeconds("QuantumBeamGeneratorCollisionBeam") == 150.0f);
    CHECK(rm::app::beamClassLod("OrbitalDeathLaserCollisionBeam") == 250);
    CHECK(rm::app::beamClassLifetimeSeconds("OrbitalDeathLaserCollisionBeam") == 100.0f);
    CHECK(rm::app::beamClassLod("MicrowaveLaserCollisionBeam01") == 200);
    CHECK(rm::app::beamClassLod("MicrowaveLaserCollisionBeam02") == 200);
    CHECK(rm::app::beamClassLod("PhasonLaserCollisionBeam") == 200);
    CHECK(rm::app::beamClassLod("UnstablePhasonLaserCollisionBeam") == 250);
    CHECK(rm::app::beamClassLifetimeSeconds("UnstablePhasonLaserCollisionBeam") == 100.0f);
    CHECK(rm::app::beamClassLod("TDFHiroCollisionBeam") == 100);
    CHECK(rm::app::beamClassLifetimeSeconds("TDFHiroCollisionBeam") == 70.0f);
    CHECK(rm::app::beamClassLod("UltraChromaticBeamGeneratorCollisionBeam") == 70);
    CHECK(rm::app::beamClassLod("UltraChromaticBeamGeneratorCollisionBeam02") == 70);
    CHECK(rm::app::beamClassLifetimeSeconds("UltraChromaticBeamGeneratorCollisionBeam") == 50.0f);
    CHECK(rm::app::beamClassLod("ExperimentalPhasonLaserCollisionBeam") == 100);
    CHECK(rm::app::beamClassLifetimeSeconds("ExperimentalPhasonLaserCollisionBeam") == 100.0f);
    CHECK(rm::app::beamClassLod("LightningSmallSurfaceCollisionBeam") == 100);
    CHECK(rm::app::beamClassLifetimeSeconds("LightningSmallSurfaceCollisionBeam") == 100.0f);
}

TEST_CASE("C-290: beam scorch sizes follow the thread's own size bands", "[fa-terrain]") {
    // `lua/sim/collisionbeams/*_collisionbeam.lua` C-290: each `ScorchThread`
    // body draws its own `CreateSplat` size band — the quantum thread opens at
    // 3.5+Random*3.5 (first-pass 3.5..7), the photon-chromatic bodies at
    // 1.5+Random*1.5 (1.5..3), the experimental phason at 4+Random*1 (4..5),
    // the lightning surface at 1.1+Random*1.1 (1.1..2.2), the ultra pair at
    // 1+Random*1 (1..2), and most bodies redraw at 1.2+Random*1.5
    // (quantum/orbital 3.2+Random*3.5, experimental phason and ultra unchanged,
    // lightning-surface 1+Random*1.1) on later passes. A quantum strike must
    // draw bigger than a microwave one, and replay must draw it identically.
    rm::app::UnitScene quantum = makeScene(false, 0.0f);
    rm::app::UnitScene micro = makeScene(false, 0.0f);
    rm::sim::Event beam{};
    beam.kind = rm::sim::EventKind::BeamFired;
    beam.unit = rm::sim::UnitId{0, 1};
    beam.at = rm::test::at(500, 40, 500);
    (void)rm::app::noteBeamScorch(quantum, beam, 40.0f, 0.0f, 0,
                                  "QuantumBeamGeneratorCollisionBeam");
    (void)rm::app::noteBeamScorch(micro, beam, 40.0f, 0.0f, 0,
                                  "MicrowaveLaserCollisionBeam01");
    REQUIRE(quantum.impactMarks.size() == 1);
    REQUIRE(micro.impactMarks.size() == 1);
    const float quantumSize = quantum.impactMarks[0].beamSizeElmos;
    const float microSize = micro.impactMarks[0].beamSizeElmos;
    CHECK(quantumSize >= 3.5f);
    CHECK(quantumSize <= 7.0f);
    CHECK(microSize >= 1.5f);
    CHECK(microSize <= 3.0f);
    CHECK(quantumSize > microSize);
    rm::app::UnitScene replay = makeScene(false, 0.0f);
    (void)rm::app::noteBeamScorch(replay, beam, 40.0f, 0.0f, 0,
                                  "QuantumBeamGeneratorCollisionBeam");
    REQUIRE(replay.impactMarks.size() == 1);
    CHECK(replay.impactMarks[0].beamSizeElmos == quantumSize);
}
TEST_CASE("C-290: beam scorch textures follow the thread's own SplatTexture", "[fa-terrain]") {
    // `lua/sim/collisionbeams/*_collisionbeam.lua` C-290: every `ScorchThread`
    // body lays `czar_mark01_albedo` except the experimental phason, which
    // lays `scorch_004_albedo`.
    // A beam mark must carry its own thread's texture, not the 0..9 explosion
    // splat stream — so the FA-PRESENT projection samples what retail drew.
    rm::app::UnitScene exp = makeScene(false, 0.0f);
    rm::app::UnitScene micro = makeScene(false, 0.0f);
    rm::sim::Event beam{};
    beam.kind = rm::sim::EventKind::BeamFired;
    beam.unit = rm::sim::UnitId{0, 1};
    beam.at = rm::test::at(500, 40, 500);
    (void)rm::app::noteBeamScorch(exp, beam, 40.0f, 0.0f, 0,
                                  "ExperimentalPhasonLaserCollisionBeam");
    (void)rm::app::noteBeamScorch(micro, beam, 40.0f, 0.0f, 0,
                                  "MicrowaveLaserCollisionBeam01");
    REQUIRE(exp.impactMarks.size() == 1);
    REQUIRE(micro.impactMarks.size() == 1);
    CHECK(exp.impactMarks[0].textureIndex != micro.impactMarks[0].textureIndex);
    rm::app::UnitScene replay = makeScene(false, 0.0f);
    (void)rm::app::noteBeamScorch(replay, beam, 40.0f, 0.0f, 0,
                                  "ExperimentalPhasonLaserCollisionBeam");
    REQUIRE(replay.impactMarks.size() == 1);
    CHECK(replay.impactMarks[0].textureIndex == exp.impactMarks[0].textureIndex);
}
TEST_CASE("C-290: dwell-trail filler marks use the thread's redraw size band", "[fa-terrain]") {
    // `lua/sim/collisionbeams/*_collisionbeam.lua` C-290: each `ScorchThread`
    // redraws `size` after every pass — the quantum thread at 3.2+Random*3.5
    // (first-pass 3.5..7), the photon-chromatic bodies at 1.2+Random*1.5
    // (first-pass 1.5..3). Trail filler marks stand in for later passes, so
    // they must sample the redraw band, not the opening one.
    rm::app::UnitScene scene = makeScene(false, 0.0f);
    rm::sim::Event first{};
    first.kind = rm::sim::EventKind::BeamFired;
    first.unit = rm::sim::UnitId{0, 1};
    first.at = rm::test::at(100, 40, 500);
    (void)rm::app::noteBeamScorch(scene, first, 40.0f, 0.0f, 0,
                                  "QuantumBeamGeneratorCollisionBeam");
    rm::sim::Event second{};
    second.kind = rm::sim::EventKind::BeamFired;
    second.unit = first.unit;
    second.at = rm::test::at(400, 40, 500);
    (void)rm::app::noteBeamScorch(scene, second, 40.0f, 0.0f, 0,
                                  "QuantumBeamGeneratorCollisionBeam");
    REQUIRE(scene.impactMarks.size() > 2);
    for (const auto& mark : scene.impactMarks) {
        if (mark.x <= 100.0f || mark.x >= 400.0f) {
            continue;  // endpoints ride the opening band
        }
        CHECK(mark.beamSizeElmos >= 3.2f);
        CHECK(mark.beamSizeElmos <= 6.7f);
    }
}

TEST_CASE("C-290: a dwelling beam lays splats only past retail's move gate", "[fa-terrain]") {
    // `lua/sim/collisionbeams/quantumbeamgeneratorcollisionbeam.lua:45-47`
    // C-290: each `ScorchThread` pass lays its `CreateSplat` only when the
    // tracked end moved more than 0.25 ogrids — 2 elmos
    // (`Scmap.hpp kElmosPerOgrid` = 8). A 4-elmo drag clears retail's gate
    // but steps no 5-elmo filler disc, so the bridge must lay nothing between
    // the two endpoint marks: exactly two marks, not three.
    rm::app::UnitScene scene = makeScene(false, 0.0f);
    rm::sim::Event first{};
    first.kind = rm::sim::EventKind::BeamFired;
    first.unit = rm::sim::UnitId{0, 1};
    first.at = rm::test::at(500, 40, 500);
    (void)rm::app::noteBeamScorch(scene, first, 40.0f, 0.0f, 0,
                                  "MicrowaveLaserCollisionBeam01");
    rm::sim::Event nudge = first;
    nudge.at = rm::test::at(504, 40, 500);
    (void)rm::app::noteBeamScorch(scene, nudge, 40.0f, 0.0f, 0,
                                  "MicrowaveLaserCollisionBeam01");
    CHECK(scene.impactMarks.size() == 2);  // 4 elmos: gate eats 2, 2 left: no disc
}

TEST_CASE("C-292: only a land-layer death scorches the ground", "[fa-terrain]") {
    // Retail's `Unit::OnKilled` gates `CreateScorchableDecal` on
    // `layer == 'Land'` — a crashed gunship or a sunk hull leaves no mark.
    // The layer dies with the unit, so the gate's answer is recorded on the
    // feature at death (`Feature::marksGround`) and the decal rebuild reads it.
    const rm::HeightField field = flatField(128, 0.0f);

    rm::test::Roster roster;
    rm::unitdef::UnitDef def;
    def.name = "test_unit";
    def.wreckMass = rm::test::mag(100.0f);
    const rm::UnitTypeIndex type = roster.addType(def);
    const rm::sim::UnitId tank = roster.add(type, 512.0f, 200.0f, 0, 500.0f);
    const rm::sim::UnitId gunship = roster.add(type, 600.0f, 200.0f, 0, 500.0f);
    roster.motion(gunship).canFly = true;  // the air layer

    std::vector<rm::sim::Army> armies = rm::sim::freeForAll(2);
    std::vector<rm::sim::Economy> economies(2);
    const std::vector<int> commandersEver(2, 0);
    rm::sim::FeatureStore features;
    rm::sim::Match match{.armies = armies,
                         .economies = economies,
                         .features = &features,
                         .commandersEver = commandersEver};
    const rm::sim::Terrain terrain{field};

    roster.health(tank).current = rm::sim::Mag{};
    roster.health(gunship).current = rm::sim::Mag{};
    (void)rm::sim::tickSkirmish(roster.store, roster.catalog, match, terrain);
    REQUIRE(features.size() == 2);

    // The gate's answer, per feature: the tank's wreck marks, the gunship's
    // does not — even though both left reclaimable mass on the same ground.
    const rm::sim::Feature& tankWreck = features.all()[0];
    const rm::sim::Feature& airWreck = features.all()[1];
    CHECK(tankWreck.marksGround);
    CHECK_FALSE(airWreck.marksGround);

    // And the projection honours it: only the land wreck becomes a decal.
    rm::app::UnitScene scene;
    (void)scene.features.add(tankWreck);
    (void)scene.features.add(airWreck);
    rm::app::refreshWreckDecals(scene, field);
    CHECK(scene.wreckDecals.size() == rm::wreckVertexCount());
}

TEST_CASE("C-289: a tarmac structure stamps its pad and the stamp dies with it",
          "[fa-terrain]") {
    // Retail's `CreateTarmac` (defaultunits.lua:75) is decal-only because its
    // `SetTerrainTypeRect(self.tarmacRect, {TypeCode = factionIndex + 189})`
    // is commented out — the write never dirtied path tables anyway. Ours is
    // live: a structure carrying `Display.Tarmacs` stamps its footprint with
    // the owner's faction tarmac code (UEF 190, Aeon 191, Cybran 192,
    // Seraphim 193 — TerrainTypes.lua:1714-1746) the moment it stands, and
    // `DestroyTarmac`'s counterpart is the tick's owner sweep.
    rm::HeightField field = flatField(128, 0.0f);
    rm::app::UnitScene scene = makeScene(false, 0.0f);

    // The pad sits on Dirt09 — a `Blocking = true` code (TerrainTypes.lua:703)
    // — so the stamp's effect is observable through the C-288 LUT: the cells
    // are unwalkable until the tarmac covers them, and unwalkable again once
    // the structure is gone.
    std::vector<std::uint8_t> base(128 * 128, std::uint8_t{0});
    for (int z = 6; z <= 10; ++z) {
        for (int x = 6; x <= 10; ++x) {
            base[static_cast<std::size_t>(z) * 128 + static_cast<std::size_t>(x)] = 9;
        }
    }
    scene.terrainTypeGrid = rm::sim::TerrainTypeGrid{base, 128, 128};
    rm::app::PassabilitySet passability{field, false, 0.0f, &scene.terrainTypeGrid};

    rm::unitdef::UnitDef factory;
    factory.name = "TESTFAC";
    factory.footprintSquaresX = 2;
    factory.footprintSquaresZ = 2;
    factory.health = rm::sim::magFromFloat(1000.0f);
    // A radius, because `retireDead` reads `radiusElmos <= 0` as "already
    // retired" — without one the corpse is never reaped and the stamp's
    // owner stays alive.
    factory.collisionRadiusElmos = 1.0f;
    const rm::UnitTypeIndex type = [&] {
        scene.definitions.push_back(factory);
        const auto added =
            scene.catalog.add(&scene.definitions.back(), rm::app::gAppTickRate);
        scene.setTypeTraits(added, rm::data::moveDefFor(factory), 1.0f);
        const std::string path = "/units/TESTFAC/TESTFAC_unit.bp";
        scene.setPathForType(added, path);
        scene.typeForBlueprint.emplace(path, added);
        // `Display.Tarmacs` — the flag `CreateTarmac` gates on. A synthetic
        // def has no blueprint to read it from, so the type is marked the way
        // `ensureDrawableType` marks a real one.
        scene.tarmacForType[static_cast<std::size_t>(added)] = 1;
        return added;
    }();
    (void)type;

    rm::vfs::Vfs content;
    const auto spawned = rm::app::spawnUnit(scene, content, field,
                                            "/units/TESTFAC/TESTFAC_unit.bp",
                                            {64.0f, 0.0f, 64.0f}, scene.armies[0],
                                            rm::Brad{0});
    REQUIRE(spawned);

    // The footprint is 2x2 squares centred on (64,64): cells 7..8 each way,
    // stamped with the UEF tarmac code — army 0's faction is Uef, and retail's
    // formula is `factionIndex + 189` on the 1-based index.
    CHECK(scene.terrainTypeGrid.types()[7 * 128 + 7] == 190);
    CHECK(scene.terrainTypeGrid.types()[8 * 128 + 8] == 190);
    CHECK(scene.terrainTypeGrid.types()[6 * 128 + 6] == 9);

    // Pathing sees it through the same PassabilitySet the match routes on:
    // the stamped squares are walkable while the factory stands.
    const rm::sim::PassabilityGrid& stamped = passability.gridFor(17.0f, 12.0f);
    CHECK(stamped.passableAt(0, 0));

    rm::app::MatchRunner runner =
        rm::app::makeMatchRunner(scene, field, passability, content, {}, {});
    runner.scripts.clear();

    // The stamp is sim state: two matches differing only in it must hash
    // apart, and a save must carry it.
    const rm::StateHash withPad = rm::sim::hashMatch(scene.store, runner.match);
    scene.terrainTypeGrid.setRect(rm::test::fx(0.0f), rm::test::fx(0.0f),
                                  rm::test::fx(8.0f), rm::test::fx(8.0f),
                                  std::uint8_t{9});
    CHECK(rm::sim::hashMatch(scene.store, runner.match) != withPad);

    // The journal round-trips through SaveState: the restored grid answers
    // the same type question the live one does.
    const auto saved = rm::sim::SaveState::decode(rm::sim::SaveState::encode({
        .tick = 1,
        .random = runner.match.random.snapshot(),
        .terrainStamps = std::vector<rm::sim::TerrainStamp>{
            scene.terrainTypeGrid.journal().begin(),
            scene.terrainTypeGrid.journal().end()}}));
    REQUIRE(saved);
    REQUIRE(saved->terrainStamps.has_value());
    rm::sim::TerrainTypeGrid restored{base, 128, 128};
    restored.restoreJournal(*saved->terrainStamps);
    CHECK(std::ranges::equal(restored.types(), scene.terrainTypeGrid.types()));
    scene.store.health()[spawned->index].current = rm::sim::Mag{};
    (void)rm::app::advanceMatch(runner, 0, 0.0f);
    CHECK(scene.terrainTypeGrid.types()[7 * 128 + 7] == 9);
    CHECK(scene.terrainTypeGrid.types()[8 * 128 + 8] == 9);
    // `passableAt` is "any walkable square" — a partially blocked cell still
    // answers true. The pad's unwalkable-again is `divisorAt != 1`: not
    // pristine, which is the same bar `sitePlaceable` holds a footprint to.
    CHECK(passability.gridFor(17.0f, 12.0f).divisorAt(0, 0) != 1);
}

TEST_CASE("C-287: a footprinted prop blocks the cells under its footprint",
          "[fa-terrain]") {
    // Retail's map-placed props (trees, rocks, wrecks) take the prop's authored
    // `Footprint.SizeX/Z` and register it on the COGrid so a unit walks around
    // the prop rather than through it. A wreck has no `Footprint` block, so it
    // writes nothing — pinned by the sibling case above. This is the
    // footprinted half: a non-wreck feature whose authored footprint is > 1
    // ogrid, claimed through `blockingCells` and read by `findPath` as a hard
    // obstacle. Removed from the store, the same ground is routeable again.
    //
    // The fixture is a flat 128-square field with no units; the prop is the
    // only thing on the map. Two scenarios, both in the same grid: with the
    // prop the route detours; without, it goes straight through.
    const rm::HeightField field = flatField(128, 0.0f);
    const rm::sim::PassabilityGrid grid = rm::sim::buildPassability(field, 0.0f);
    REQUIRE(grid.cellsX > 0);
    REQUIRE(grid.cellsZ > 0);

    // A 2x2-ogrid prop (a tree, say) at the field centre, on the cell grid's
    // axis so the assertion is on whole cells rather than crossings. The
    // authored size is in ogrids — eight elmos each — so half-extents in
    // elmos are `2 * 8 / 2 = 8`. Centred on a cell boundary means cells 7
    // and 8 each way are claimed.
    constexpr float kPropCentreX = 480.0f;  // cell 7's centre is at 480 elmos
    constexpr float kPropCentreZ = 480.0f;
    constexpr int kHalfXElmos = 8;
    constexpr int kHalfZElmos = 8;

    rm::sim::FeatureStore features;
    (void)features.add(rm::sim::Feature{
        .at = {rm::test::fx(kPropCentreX), rm::test::fx(0.0f),
               rm::test::fx(kPropCentreZ)},
        .radiusElmos = rm::test::fx(8.0f),
        .footprintSquaresX = 2,
        .footprintSquaresZ = 2,
    });
    REQUIRE(features.size() == 1);

    // The prop's cells must all read as blocked — both halves of the axis,
    // because the footprint is rectangular and the test does not assume which
    // half of the rectangle a cell sits in.
    const int site00 = cellOf(grid, kPropCentreX - kHalfXElmos,
                              kPropCentreZ - kHalfZElmos);
    const int site10 = cellOf(grid, kPropCentreX + kHalfXElmos,
                              kPropCentreZ - kHalfZElmos);
    const int site01 = cellOf(grid, kPropCentreX - kHalfXElmos,
                              kPropCentreZ + kHalfZElmos);
    const int site11 = cellOf(grid, kPropCentreX + kHalfXElmos,
                              kPropCentreZ + kHalfZElmos);
    const std::vector<std::uint8_t> blocked =
        rm::sim::blockingCells(rosterEmpty().store, grid, &features);
    REQUIRE(blocked[static_cast<std::size_t>(site00)] == 1);
    REQUIRE(blocked[static_cast<std::size_t>(site10)] == 1);
    REQUIRE(blocked[static_cast<std::size_t>(site01)] == 1);
    REQUIRE(blocked[static_cast<std::size_t>(site11)] == 1);

    // A route across the prop's footprint detours around it. The straight
    // corridor would visit every prop cell; the detour walks one row south
    // (or north) and avoids them all.
    const auto shared = std::make_shared<rm::sim::PassabilityGrid>(grid);
    // Goal is past the prop, well past the prop's footprint along x.
    rm::sim::FlowField flow(shared, grid.cellAtWorld(rm::test::fx(kPropCentreX + 256.0f)),
                            grid.cellAtWorld(rm::test::fx(kPropCentreZ)), blocked);
    const int start = cellOf(grid, kPropCentreX - 256.0f, kPropCentreZ);
    const int starts[]{start};
    for (int i = 0; i < 64 && flow.reach(start) == rm::sim::FlowField::Reach::Pending;
         ++i) {
        flow.stepUntil(starts, 1000);
    }
    REQUIRE(flow.reach(start) == rm::sim::FlowField::Reach::Reached);
    const auto route = flow.route(rm::test::fx(kPropCentreX - 256.0f),
                                  rm::test::fx(kPropCentreZ),
                                  rm::test::fx(kPropCentreX + 256.0f),
                                  rm::test::fx(kPropCentreZ));
    REQUIRE_FALSE(route.empty());
    const bool anyThroughProp = std::ranges::any_of(route, [&](const auto& point) {
        const int cell = cellOf(grid, rm::test::asFloat(point[0]),
                                rm::test::asFloat(point[1]));
        return cell == site00 || cell == site10 || cell == site01 || cell == site11;
    });
    CHECK_FALSE(anyThroughProp);

    // Remove the prop — same grid, empty store — and the route is straight
    // through. The "with prop" overlay has been retired and the field is
    // free again, which is the path-side analogue of the wreck case
    // (reclaiming a wreck does the same for a unit-spawned feature).
    rm::sim::FeatureStore cleared;
    const std::vector<std::uint8_t> unblocked =
        rm::sim::blockingCells(rosterEmpty().store, grid, &cleared);
    CHECK(std::ranges::none_of(unblocked,
                               [](std::uint8_t cell) { return cell != 0; }));

    const auto sharedOpen = std::make_shared<rm::sim::PassabilityGrid>(grid);
    rm::sim::FlowField flowOpen(sharedOpen,
                                grid.cellAtWorld(rm::test::fx(kPropCentreX + 256.0f)),
                                grid.cellAtWorld(rm::test::fx(kPropCentreZ)),
                                unblocked);
    const int startsOpen[]{start};
    for (int i = 0; i < 64
         && flowOpen.reach(start) == rm::sim::FlowField::Reach::Pending;
         ++i) {
        flowOpen.stepUntil(startsOpen, 1000);
    }
    REQUIRE(flowOpen.reach(start) == rm::sim::FlowField::Reach::Reached);
    const auto routeOpen = flowOpen.route(rm::test::fx(kPropCentreX - 256.0f),
                                          rm::test::fx(kPropCentreZ),
                                          rm::test::fx(kPropCentreX + 256.0f),
                                          rm::test::fx(kPropCentreZ));
    REQUIRE_FALSE(routeOpen.empty());
    const bool throughOpen = std::ranges::any_of(routeOpen, [&](const auto& point) {
        const int cell = cellOf(grid, rm::test::asFloat(point[0]),
                                rm::test::asFloat(point[1]));
        return cell == site00 || cell == site10 || cell == site01 || cell == site11;
    });
    CHECK(throughOpen);
}
TEST_CASE("C-484: a scripted shell that hits a hull still lays its decal", "[fa-terrain]") {
    // Retail's per-weapon `OnImpact` writers gate wider than the drain does:
    // `AIFSonanceShell02_script.lua` lays its crater pair unconditionally,
    // `SIFSuthanusArtilleryShell02_script.lua` lays it on anything but
    // Shield/Water/UnitAir, `TIFNapalmCarpetBomb01/02_script.lua` on anything
    // but Water, `AIFFragmentationSensorShell03_script.lua` unconditionally —
    // so a hull strike still scorches the ground beneath it. The drain only
    // notes Terrain/Prop impacts, so a sonance shell that kills a tank leaves
    // no mark. The mark must land at the victim's ground position.
    rm::HeightField field = flatField(128, 0.0f);
    rm::app::UnitScene scene = makeScene(false, 0.0f);
    rm::unitdef::UnitDef tank;
    tank.name = "test_tank";
    scene.definitions.push_back(tank);
    const rm::UnitTypeIndex type =
        scene.catalog.add(&scene.definitions.back(), rm::app::gAppTickRate);
    scene.setTypeTraits(type, rm::data::moveDefFor(tank), 1.0f);
    const rm::sim::UnitId victim = scene.store.spawn(rm::sim::UnitStore::Spawn{
        .type = type,
        .transform = {.x = rm::test::fx(500.0f), .z = rm::test::fx(500.0f)},
        .motion = rm::app::motionFor(tank, 1),
        .health = rm::sim::initialHealth(rm::test::mag(100.0f)),
    });
    scene.store.motion()[victim.index].radiusElmos = rm::test::fx(8.0f);

    rm::app::PassabilitySet passability{field, false, 0.0f};
    rm::vfs::Vfs content;
    rm::app::MatchRunner runner =
        rm::app::makeMatchRunner(scene, field, passability, content, {}, {});
    runner.scripts.clear();

    scene.projectiles.push_back(rm::sim::Projectile{
        .position = rm::test::at(500, 1, 480),
        .velocity = rm::test::at(0, 0, 20),
        .damage = rm::unitdef::flatDamage(rm::test::mag(10.0f)),
        .targetLayers = rm::unitdef::TargetLayerMask::Surface,
        .firedByArmy = 0,
        .ticksRemaining = 1,
        .visualId = "/projectiles/AIFSonanceShell02/AIFSonanceShell02_proj.bp",
    });
    (void)rm::app::advanceMatch(runner, 0, 0.0f);
    (void)rm::app::advanceMatch(runner, 1, 0.0f);

    REQUIRE(scene.events.count(rm::sim::EventKind::ProjectileImpact) == 1);
    const rm::sim::Event* impact =
        firstOf(scene.events, rm::sim::EventKind::ProjectileImpact);
    REQUIRE(impact != nullptr);
    REQUIRE(impact->impactType == rm::sim::ImpactType::Unit);
    REQUIRE(scene.impactMarks.size() == 1);
    CHECK(scene.impactMarks[0].script
          == rm::app::UnitScene::ImpactMarkScript::SonanceCrater);
}
TEST_CASE("C-484: a commander's death blast leaves its crater scorch", "[fa-terrain]") {
    // Retail's commander/SCU death weapons detonate through their scripted
    // controllers (`UEFNukeEffectController01_script.lua:50-52`,
    // `SCUDeath01_script.lua`), which lay their own crater decals beside the
    // blast — a `UnitDestroyed` the drain ignores leaves that ground clean.
    // Driven end to end: a unit whose `DeathWeapon` fires the UEF nuke
    // controller must leave a `StrategicNukeCrater` mark at the death site.
    rm::app::UnitScene scene = makeScene(false, 0.0f);
    rm::unitdef::Weapon death;
    death.label = "DeathWeapon";
    death.role = rm::unitdef::WeaponRole::Death;
    death.damage = rm::test::mag(1000.0f);
    death.damageRadius = rm::test::fx(10.0f);
    death.fireOnDeath = true;
    death.damageFriendly = true;
    death.projectileId =
        "/effects/Entities/UEFNukeEffectController01/UEFNukeEffectController01_proj.bp";
    rm::unitdef::UnitDef commander;
    commander.name = "test_commander";
    commander.weapons.push_back(death);
    scene.definitions.push_back(commander);
    const rm::UnitTypeIndex type =
        scene.catalog.add(&scene.definitions.back(), rm::app::gAppTickRate);
    scene.setTypeTraits(type, rm::data::moveDefFor(commander), 1.0f);
    const rm::sim::UnitId victim = scene.store.spawn(rm::sim::UnitStore::Spawn{
        .type = type,
        .transform = {.x = rm::test::fx(500.0f), .z = rm::test::fx(500.0f)},
        .motion = rm::app::motionFor(commander, 1),
        .health = rm::sim::initialHealth(rm::test::mag(100.0f)),
    });
    scene.store.motion()[victim.index].radiusElmos = rm::test::fx(8.0f);
    rm::HeightField field = flatField(128, 0.0f);
    rm::app::PassabilitySet passability{field, false, 0.0f};
    rm::vfs::Vfs content;
    rm::app::MatchRunner runner =
        rm::app::makeMatchRunner(scene, field, passability, content, {}, {});
    runner.scripts.clear();
    scene.store.health()[victim.index].current = rm::sim::Mag{};
    (void)rm::app::advanceMatch(runner, 0, 0.0f);
    REQUIRE(scene.events.count(rm::sim::EventKind::UnitDestroyed) == 1);
    REQUIRE(scene.impactMarks.size() == 1);
    CHECK(scene.impactMarks[0].script
          == rm::app::UnitScene::ImpactMarkScript::StrategicNukeCrater);
    // The SCU death controller tags its own crater beside the UEF one:
    // `SCUDeath01_script.lua` lays a `Crater01_*` pair at 20, permanent —
    // not the blast-derived split, not the sonance 12-elmo pair either.
    CHECK(rm::app::scriptTagForProjectile(
              "/effects/Entities/SCUDeath01/SCUDeath01_proj.bp")
          == rm::app::UnitScene::ImpactMarkScript::ScuDeathCrater);
    CHECK(rm::app::scriptTagForProjectile(
              "/effects/Entities/UEFNukeEffectController01/UEFNukeEffectController01_proj.bp")
          == rm::app::UnitScene::ImpactMarkScript::StrategicNukeCrater);
    rm::app::UnitScene sizes;
    rm::app::noteImpactMark(sizes, 10.0f, 20.0f, 0.0f, 0,
                            rm::app::UnitScene::ImpactMarkScript::ScuDeathCrater);
    REQUIRE(sizes.impactMarks.size() == 1);
    CHECK(sizes.impactMarks[0].textureIndex == 16);
}
