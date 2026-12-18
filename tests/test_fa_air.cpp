#include "app/AircraftEffects.hpp"
#include "app/SceneBuild.hpp"
#include "core/unit/UnitBlueprint.hpp"
#include "support/FxMatchers.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using Catch::Approx;
using rm::test::fx;

TEST_CASE("a banking fighter carries its guns and exhaust but leaves its contrails behind",
          "[air-presentation]") {
    auto def = rm::unitbp::load(R"(
        UnitBlueprint {
            Physics = { MotionType = 'RULEUMT_Air', MaxSpeed = 1 },
            Air = { Winged = true, BankFactor = 2, KRoll = 3, MaxAirspeed = 10 },
            Display = { UniformScale = 0.25, MovementEffects = {
                BeamExhaust = { Bones = { 'Nozzle' }, Cruise = true },
                Air = {
                    Effects = { { Type = 'AirMoveExhaust01', Bones = { 'Nozzle' } } },
                    Contrails = { Bones = { 'Tip', 'Missing' } },
                },
            } },
        })", "/units/Fighter/Fighter_unit.bp");
    REQUIRE(def);
    rm::Model model;
    model.bones = {{.name = "nozzle", .globalOffset = {1, 0, -2}},
                   {.name = "Tip", .globalOffset = {3, 0, 0}}};
    auto& gun = def->weapons.emplace_back();
    gun.label = "Wing";
    gun.muzzleBone = "Tip";
    gun.projectileId = "bolt";
    rm::app::resolveMuzzleBones(*def, model);

    rm::app::UnitScene scene;
    scene.interpolate = true;
    const auto type = scene.catalog.add(&*def);
    scene.setTypeTraits(type, rm::data::moveDefFor(*def), def->meshToElmos);
    scene.batches.push_back({.model = &model});
    scene.setBatchForType(type, 0);
    auto motion = rm::app::motionFor(*def, 0);
    motion.moving = true;
    motion.velocity = {{fx(0), fx(8), fx(70)}};
    const auto id = scene.store.spawn({.type = type, .transform = {.y = fx(80), .heading = 65000},
                                       .motion = motion});
    scene.publish(1);
    auto& hull = scene.store.transforms()[id.index];
    hull.heading = 500; // a small positive turn across north, not a full left roll
    hull.z = fx(7);
    scene.publish(2);
    std::vector<rm::Particle> particles;
    rm::app::emitAircraftEffects(particles, scene, id, *def, model, {}, 2);
    REQUIRE(particles.size() == 2);
    const auto& jet = particles[0];
    const auto& trail = particles[1];
    CHECK(jet.origin[2] < 4.0f);
    CHECK(jet.axis[2] < 0.0f);
    CHECK(jet.axis[1] < 0.0f);
    CHECK(trail.origin[1] < 80.0f);
    CHECK(trail.origin[0] > 5.0f);
    CHECK(trail.origin[1] + trail.axis[1] * trail.length == Approx(80));
    const float previousTipZ = -6.0f * std::sin(rm::sim::radiansFromBrad(65000));
    CHECK(trail.origin[2] + trail.axis[2] * trail.length == Approx(previousTipZ).margin(0.001));
    CHECK(hull.pitch == 0);
    CHECK(hull.roll == 0);
    REQUIRE(scene.trailOrigin(id, "bolt", 0) == trail.origin);

    SECTION("frame interpolation moves only the head of the new strip") {
        scene.gatherForDrawing(0.5f);
        const auto& pose = scene.batches.front().instances.front();
        auto frame = particles;
        scene.poseCombatParticles(frame);
        const auto muzzle = scene.weaponMuzzle(id, {}, 0, &pose, 0);
        REQUIRE(muzzle);
        CHECK(frame[1].origin == *muzzle);
        CHECK(frame[1].origin[2] < trail.origin[2]);
        CHECK(frame[0].origin[2] < jet.origin[2]);
        for (std::size_t i = 0; i < 3; ++i)
            CHECK(frame[1].origin[i] + frame[1].axis[i] * frame[1].length
                  == Approx(trail.origin[i] + trail.axis[i] * trail.length).margin(0.001));
        scene.publish(2); // a headless capture republishes its final tick
        scene.gatherForDrawing(1.0f);
        CHECK(scene.weaponMuzzle(id, {}, 0, &scene.batches.front().instances.front(), 0) == trail.origin);
        rm::advanceParticles(particles, rm::app::gAppTickRate.secondsPerTick());
        REQUIRE(particles.size() == 1);
        CHECK(particles.front().origin == *scene.trailOrigin(id, "bolt", 0));
    }
    SECTION("a reversed turn banks the other way and straight flight levels the wings") {
        hull.heading = 63000;
        scene.publish(3);
        hull.heading = 60000;
        scene.publish(4);
        REQUIRE(scene.weaponMuzzle(id, {}, 0, nullptr, 0).value()[1] > 80.0f);
        for (rm::TickIndex tick = 5; tick < 20; ++tick) scene.publish(tick);
        CHECK(scene.weaponMuzzle(id, {}, 0, nullptr, 0).value()[1] == Approx(80));
    }
    SECTION("parked, carried and slow aircraft do not leave cruise trails") {
        auto& state = scene.store.motion()[id.index];
        particles.clear();
        state.airborne = false;
        rm::app::emitAircraftEffects(particles, scene, id, *def, model, {}, 2);
        state.airborne = true;
        state.attached = true;
        rm::app::emitAircraftEffects(particles, scene, id, *def, model, {}, 2);
        state.attached = false;
        state.velocity = {};
        rm::app::emitAircraftEffects(particles, scene, id, *def, model, {}, 2);
        CHECK(particles.empty());
        state.velocity[2] = fx(15);
        rm::app::emitAircraftEffects(particles, scene, id, *def, model, {}, 2);
        REQUIRE(particles.size() == 1);
        CHECK(particles.front().lifetime == rm::app::gAppTickRate.secondsPerTick());
    }
    SECTION("a recycled slot never trails back to its previous occupant") {
        scene.store.kill(id);
        const auto replacement = scene.store.spawn({.type = type, .transform = {.x = fx(500)},
                                                    .motion = motion});
        scene.publish(3);
        particles.clear();
        rm::app::emitAircraftEffects(particles, scene, replacement, *def, model, {}, 3);
        REQUIRE(particles.size() == 1);
        CHECK(particles.front().origin[0] == Approx(502));
    }
}
