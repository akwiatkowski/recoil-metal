// Turret aim end to end: a turreted unit with a live target draws with its
// yaw/pitch bones deflected, and returns to rest when the target dies.
//
// The synthetic tests use a batch carrying a rig resolved
// from a four-bone model, the sim supplies the per-weapon target, and gather reads
// the same path the frame loop does. Nonzero frame time exercises visible slew;
// independently specified barrel points measure alignment after settling.
#include "app/Match.hpp"

#include "core/data/MoveDef.hpp"
#include "core/map/HeightField.hpp"
#include "core/log/Log.hpp"
#include "core/model/Scm.hpp"
#include "core/unit/UnitBlueprint.hpp"
#include <catch2/catch_test_macros.hpp>

#include "support/FxMatchers.hpp"

#include <cstdlib>
#include <numbers>
#include <filesystem>
#include <fstream>
#include <iterator>

using Catch::Approx;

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

[[nodiscard]] rm::unitdef::UnitDef turretTank() {
    rm::unitdef::UnitDef tank;
    tank.name = "test_turret_tank";
    tank.motion = rm::unitdef::MotionType::Land;
    tank.speedElmosPerSecond = 10.0f;
    tank.health = rm::sim::Mag::fromInt(100);
    tank.categories = {"LAND"};
    rm::unitdef::Weapon gun;
    gun.label = "test turret gun";
    gun.role = rm::unitdef::WeaponRole::DirectFire;
    gun.targetPriorities = {{"LAND"}};
    gun.damage = rm::test::mag(10.0f);
    gun.maxRange = rm::test::fx(200.0f);
    gun.rateOfFire = 1.0f;
    gun.muzzleVelocityElmosPerSecond = 100.0f;
    gun.turreted = true;
    gun.turretYawBone = "Turret";
    gun.turretPitchBone = "Barrel";
    gun.muzzleBone = "Muzzle";
    gun.turretYawSpeedRadPerSecond = 2.0f;
    gun.turretPitchSpeedRadPerSecond = 1.5f;
    tank.weapons.push_back(gun);
    return tank;
}

[[nodiscard]] rm::Model turretModel() {
    rm::Model model;
    model.family = rm::Family::SupremeCommander;
    model.bones = {
        rm::ModelBone{.name = "Hull", .parent = -1},
        rm::ModelBone{.name = "Turret", .parent = 0, .offset = {{0.0f, 1.0f, 0.0f}},
                      .globalOffset = {{0.0f, 1.0f, 0.0f}}},
        rm::ModelBone{.name = "Barrel", .parent = 1, .globalOffset = {{0.0f, 1.0f, 0.0f}}},
        rm::ModelBone{.name = "Muzzle", .parent = 2, .offset = {{0.0f, 0.0f, 3.0f}},
                      .globalOffset = {{0.0f, 1.0f, 3.0f}}},
    };
    return model;
}

} // namespace

TEST_CASE("a lofted launch raises the drawn barrel, flash and ribbon without changing the sim",
          "[turret][trial-aim]") {
    rm::app::UnitScene scene;
    auto& tank = scene.definitions.emplace_back(turretTank());
    auto& gun = tank.weapons.front();
    gun.arc = rm::unitdef::BallisticArc::Low;
    gun.projectileId = "test_shell";
    tank.meshToElmos = 1;
    auto& model = scene.models.emplace_back(turretModel());
    rm::app::resolveMuzzleBones(tank, model);
    const auto type = scene.catalog.add(&tank);
    scene.setTypeTraits(type, rm::data::moveDefFor(tank), 1.0f);
    auto rig = rm::app::resolveTurretRig(model, &tank);
    scene.batches.push_back({.model=&model, .turretAim=rig.rig, .turretWeapon=0});
    scene.setBatchForType(type, 0);
    rm::app::publishTurretMount(scene, type, 1);
    const auto shooter = scene.store.spawn({.type=type, .health=rm::sim::initialHealth(tank.health)});
    scene.publish(0);
    const rm::sim::Event shot{.kind=rm::sim::EventKind::WeaponFired, .unit=shooter,
        .visualWeaponIndex=0, .launchVelocity=rm::test::at(0, 3, 4),
        .visualBarrel=rm::test::at(0, 0, 3)};
    scene.events.emit(shot);
    scene.publish(1);
    scene.advanceSecondaryTurrets(0);
    scene.publish(1); // The capture path re-publishes its final tick.
    scene.gatherForDrawing();
    REQUIRE(scene.batches[0].instances.size() == 1);
    const auto& drawn = scene.batches[0].instances.front();
    const auto error = drawn.barrelAlignmentErrorDegrees(
        rig.rig, 2, {0, 1, 0}, {0, 1, 3}, {0, 3, 4});
    REQUIRE(error);
    CHECK(*error < 0.05f);
    CHECK(scene.store.motion()[shooter.index].turretPitch == 0);
    const auto flash = scene.combatVisualEvent(shot);
    const auto trail = scene.trailOrigin(shooter, gun.projectileId, 0);
    REQUIRE(trail);
    // A three-elmo barrel one elmo above the ground along a 3:4 tangent.
    CHECK(rm::sim::fxToFloat(flash.at2[1]) == Approx(2.8f).margin(0.001f));
    CHECK((*trail)[2] == Approx(2.4f).margin(0.001f));
    scene.events.beginFrame(1);
    scene.publish(2);
    scene.advanceSecondaryTurrets(1);
    const auto recovering = scene.primaryPose(shooter);
    CHECK(std::abs(recovering.pitch) == Approx(std::atan2(3.0f, 4.0f)
        - gun.turretPitchSpeedRadPerSecond * rm::app::gAppTickRate.secondsPerTick()).margin(0.001f));
    scene.store.kill(shooter);
    const auto replacement = scene.store.spawn({.type=type, .health=rm::sim::initialHealth(tank.health)});
    REQUIRE(replacement.index == shooter.index);
    CHECK(scene.primaryPose(replacement).pitch == 0.0f);
}

TEST_CASE("independent mounts slew by weapon and pose the matching flash and mesh",
          "[turret][multi-mount]") {
    rm::app::UnitScene scene;
    scene.interpolate = true;
    auto& tank = scene.definitions.emplace_back(turretTank());
    auto& model = scene.models.emplace_back(turretModel());
    tank.meshToElmos = 2.0f;
    model.bones.insert(model.bones.end(), {
        {.name = "PortRing", .parent = 0, .globalOffset = {2, 1, 0}},
        {.name = "PortBarrel", .parent = 4, .globalOffset = {2, 1, 0}},
        {.name = "PortTip", .parent = 5, .globalOffset = {2, 1, 3}},
        {.name = "AftRing", .parent = 0, .globalOffset = {-2, 1, 0}},
        {.name = "AftBarrel", .parent = 7, .globalOffset = {-2, 1, 0}},
        {.name = "AftTip", .parent = 8, .globalOffset = {-2, 1, 3}},
        {.name = "HighBarrel", .parent = 4, .globalOffset = {2, 2, 0}},
        {.name = "HighTip", .parent = 10, .globalOffset = {2, 2, 3}},
        {.name = "Linked", .parent = 4, .globalOffset = {3, 0, 1}},
        {.name = "LinkedTip", .parent = 12, .globalOffset = {3, 0, 4}},
    });
    const float dt = rm::app::gAppTickRate.secondsPerTick();
    auto gun = tank.weapons.front();
    gun.label = "Port";
    gun.turretYawBone = "PortRing";
    gun.turretPitchBone = "PortBarrel";
    gun.muzzleBone = "PortTip";
    gun.turretYawSpeedRadPerSecond = 0.2f / dt;
    tank.weapons.push_back(gun);
    gun.label = "Alias";
    gun.turretYawBone = "portring";
    gun.turretPitchBone = "PORTBARREL";
    tank.weapons.push_back(gun);
    gun.label = "High";
    gun.turretPitchBone = "HighBarrel";
    gun.muzzleBone = "HighTip";
    gun.turretPitchSpeedRadPerSecond = 0.1f / dt;
    tank.weapons.push_back(gun);
    auto& highGun = tank.weapons.back();
    highGun.rackSlavedToTurret = true;
    highGun.racks = {{{.name = "HighBarrel"}, {{.name = "HighTip"}}},
                     {{.name = "Linked"}, {{.name = "LinkedTip"}}}};
    gun.label = "Aft";
    gun.turretYawBone = "AftRing";
    gun.turretPitchBone = "AftBarrel";
    gun.muzzleBone = "AftTip";
    gun.turretYawSpeedRadPerSecond = 0.3f / dt;
    tank.weapons.push_back(gun);

    rm::app::resolveMuzzleBones(tank, model);
    const auto type = scene.catalog.add(&tank, rm::app::gAppTickRate);
    scene.setTypeTraits(type, rm::data::moveDefFor(tank), tank.meshToElmos);
    auto rig = rm::app::resolveTurretRig(model, &tank);
    auto& batch = scene.batches.emplace_back(rm::UnitBatch{
        .model = &model, .turretAim = std::move(rig.rig), .turretWeapon = rig.weapon,
        .secondaryTurrets = std::move(rig.secondaryTurrets),
    });
    scene.setBatchForType(type, 0);
    rm::app::publishTurretMount(scene, type, tank.meshToElmos);

    const auto spawn = [&](int x, int y, int z) {
        return scene.store.spawn({.type = type,
            .transform = {.x = rm::sim::Fx::fromInt(x), .y = rm::sim::Fx::fromInt(y),
                          .z = rm::sim::Fx::fromInt(z)},
            .health = rm::sim::initialHealth(tank.health)});
    };
    const auto shooter = spawn(100, 0, 100);
    // The simulated projectile crosses the target two elmos above its feet,
    // level with these scaled trunnions.
    const auto west = spawn(50, 0, 100);
    const auto east = spawn(150, 0, 100);
    const auto high = spawn(104, 54, 150);
    scene.store.motion()[shooter.index].turretYaw = rm::sim::kBradQuarterTurn;
    scene.store.health()[shooter.index].automaticTargets = {east, west, east, high, east};
    scene.store.health()[east.index].automaticTargets = {west, high};
    scene.publish(0);
    scene.publish(1);
    scene.advanceSecondaryTurrets(0);

    // No gather yet: events need the tick pose, including the off-centre
    // pivot and mesh scale. The alias shares the port gun, not its target.
    const auto tip = scene.weaponMuzzle(shooter, "test_turret_tank:Port");
    REQUIRE(tip);
    CHECK((*tip)[0] == Approx(104 - 6 * std::sin(0.2f)));
    CHECK((*tip)[2] == Approx(100 + 6 * std::cos(0.2f)));
    CHECK(scene.weaponMuzzle(shooter, "test_turret_tank:Alias") == tip);
    const auto aft = scene.weaponMuzzle(shooter, "test_turret_tank:Aft");
    REQUIRE(aft);
    CHECK((*aft)[0] == Approx(96 + 6 * std::sin(0.3f)));

    scene.gatherForDrawing(0.5f);
    const auto& instance = batch.instances[scene.drawIndexOf[shooter.index].instance];
    const auto flash = scene.weaponMuzzle(shooter, "test_turret_tank:High", 0, &instance);
    REQUIRE(flash);
    // Shared yaw (-0.1), independent pitch (-0.05), neither applied twice.
    CHECK((*flash)[0] == Approx(104 - 6 * std::cos(0.05f) * std::sin(0.1f)));
    CHECK((*flash)[1] == Approx(4 + 6 * std::sin(0.05f)));
    CHECK((*flash)[2] == Approx(100 + 6 * std::cos(0.05f) * std::cos(0.1f)));
    const auto joint = batch.secondaryTurrets.boneJoints.at(11);
    REQUIRE(joint != 0);
    const auto& palette = batch.secondaryPoses;
    const auto stride = batch.secondaryTurrets.joints.size();
    const auto& posed = palette.at(scene.drawIndexOf[shooter.index].instance * stride + joint - 1);
    const auto rotated = rm::rotateByQuaternion(posed.rotation, model.bones[11].globalOffset);
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const auto vertex = instance.position[axis]
            + instance.scale * (rotated[axis] + posed.translation[axis]);
        CHECK(vertex == Approx((*flash)[axis]));
    }
    const auto& idle = palette.at(scene.drawIndexOf[west.index].instance * stride + joint - 1);
    CHECK(idle.rotation[0] == Approx(1.0f));
    CHECK(instance.turretYaw == Approx(std::numbers::pi_v<float> / 2));
    // Linked to High in elevation, but sharing Port's yaw. The barrel
    // starts one unit forward and two below the elevation controller.
    const auto linked = scene.weaponMuzzle(shooter, "test_turret_tank:High", 1, &instance);
    REQUIRE(linked);
    CHECK((*linked)[1] == Approx(6 * std::sin(0.05f)));
    CHECK((*linked)[0] == Approx(104 + 2 * std::cos(0.1f)
                                 - (2 + 6 * std::cos(0.05f)) * std::sin(0.1f)));
    CHECK(scene.weaponMuzzle(shooter, "test_turret_tank:Port") == tip);

    // A render without another tick does not advance the slew. A recycled
    // target slot must not be tracked; the unassigned gun returns to rest.
    scene.gatherForDrawing(1.0f);
    CHECK(scene.weaponMuzzle(shooter, "test_turret_tank:Port") == tip);
    scene.store.kill(west);
    const auto replacement = spawn(30, 2, 100);
    REQUIRE(replacement.index == west.index);
    scene.publish(2);
    scene.advanceSecondaryTurrets(1);
    const auto rest = scene.weaponMuzzle(shooter, "test_turret_tank:Port");
    REQUIRE(rest);
    CHECK((*rest)[0] == Approx(104.0f));
    CHECK((*rest)[2] == Approx(106.0f));
}

TEST_CASE("two tubes on one trunnion elevate once and stay parallel", "[turret][trial-aim]") {
    auto model = turretModel();
    model.bones.push_back({.name="Other", .parent=2, .globalOffset={2,1,3}});
    const auto rig = rm::resolveTurretAim(model, {
        .yawBone={.name="Turret"}, .pitchBone={.name="Barrel"}, .muzzleBone={.name="Muzzle"},
        .pitch2Bone={.name="Barrel"}, .muzzle2Bone={.name="Other"}});
    rm::UnitInstance pose{};
    pose.scale = 1;
    pose.turretPitch = -std::numbers::pi_v<float> / 4;
    pose.turretPitch2 = pose.turretPitch;
    pose.turretYaw2 = 0.1f;
    // The second controller may carry a different solution, but a rigid
    // assembly cannot yaw or pitch one tube relative to its neighbour.
    for (std::size_t exit : {3U, 4U}) {
        const auto tip = model.bones[exit].globalOffset;
        const auto error = pose.barrelAlignmentErrorDegrees(rig, exit, {tip[0],1,0}, tip, {0,1,1});
        REQUIRE(error);
        CHECK(*error < 0.001f);
    }
}

TEST_CASE("a dwelling beam points from the moving gun to its live endpoint", "[turret][trial-aim]") {
    rm::app::UnitScene scene;
    auto& tank = scene.definitions.emplace_back(turretTank());
    auto& gun = tank.weapons.front();
    gun.beam = true;
    tank.meshToElmos = 1;
    auto& model = scene.models.emplace_back(turretModel());
    // Offset the gun six elmos above the hull and make it longer than
    // the distance it must travel along the floor to meet the target.
    model.bones[1].globalOffset = model.bones[2].globalOffset = {0,6,0};
    model.bones[3].globalOffset = {0,6,8};
    rm::app::resolveMuzzleBones(tank, model);
    const auto type = scene.catalog.add(&tank);
    scene.setTypeTraits(type, rm::data::moveDefFor(tank), 1.0f);
    auto rig = rm::app::resolveTurretRig(model, &tank);
    scene.batches.push_back({.model=&model, .turretAim=rig.rig, .turretWeapon=0});
    scene.setBatchForType(type, 0);
    rm::app::publishTurretMount(scene, type, 1);
    const auto shooter = scene.store.spawn({.type=type, .health=rm::sim::initialHealth(tank.health)});
    const auto target = scene.store.spawn({.type=type, .transform={.z=rm::sim::Fx::fromInt(8)},
                                           .health=rm::sim::initialHealth(tank.health)});
    rm::sim::Event shot{.kind=rm::sim::EventKind::BeamFired, .unit=shooter, .instigator=target,
                         .at=rm::test::at(0,0,8), .visualWeaponIndex=0};
    scene.events.emit(shot);
    scene.publish(1);
    scene.advanceSecondaryTurrets(0);
    scene.gatherForDrawing();
    auto tip = scene.combatVisualEvent(shot).at2;
    // 6:8:10 triangle, with the tip 80% of the way along the ray.
    CHECK(rm::sim::fxToFloat(tip[1]) == Approx(1.2f).margin(0.001f));
    CHECK(rm::sim::fxToFloat(tip[2]) == Approx(6.4f).margin(0.001f));
    scene.combatEffectState.beams.push_back({.owner=shooter, .target=target, .weaponIndex=0});
    scene.store.transforms()[target.index].z = {};
    scene.store.transforms()[target.index].x = rm::sim::Fx::fromInt(8);
    scene.events.beginFrame(1);
    scene.publish(2);
    scene.advanceSecondaryTurrets(1);
    scene.updateCombatAttachments();
    scene.gatherForDrawing();
    const auto& beam = scene.combatEffectState.beams.front();
    CHECK(beam.from[0] == Approx(6.4f).margin(0.001f));
    CHECK(beam.from[1] == Approx(1.2f).margin(0.001f));
    CHECK(beam.to[0] == Approx(8));
    const auto& instance = scene.batches.front().instances.front();
    const auto error = instance.barrelAlignmentErrorDegrees(
        rig.rig, 2, {0,6,0}, {0,6,8}, {8,-6,0});
    REQUIRE(error);
    CHECK(*error < 0.05f);
}

TEST_CASE("a secondary under a turned torso fires down the drawn bore on its first tick",
          "[turret][trial-aim]") {
    rm::app::UnitScene scene;
    auto& tank = scene.definitions.emplace_back(turretTank());
    auto& model = scene.models.emplace_back(turretModel());
    // The parent ring has already yawed east. Its child's barrel must
    // counter-rotate in the parent frame to fire back toward -Z.
    model.bones.insert(model.bones.end(), {
        {.name="Arm", .parent=1, .globalOffset={2,1,0}},
        {.name="Exit", .parent=4, .globalOffset={2,1,3}},
    });
    auto side = tank.weapons.front();
    side.turretYawBone = side.turretPitchBone = "Arm";
    side.muzzleBone = "Exit";
    tank.weapons.push_back(side);
    tank.meshToElmos = 1;
    rm::app::resolveMuzzleBones(tank, model);
    const auto type = scene.catalog.add(&tank);
    scene.setTypeTraits(type, rm::data::moveDefFor(tank), 1.0f);
    auto rig = rm::app::resolveTurretRig(model, &tank);
    auto& batch = scene.batches.emplace_back(rm::UnitBatch{
        .model=&model, .turretAim=rig.rig, .turretWeapon=0,
        .secondaryTurrets=std::move(rig.secondaryTurrets)});
    scene.setBatchForType(type, 0);
    const auto shooter = scene.store.spawn({.type=type, .health=rm::sim::initialHealth(tank.health)});
    scene.store.motion()[shooter.index].turretYaw = rm::sim::kBradQuarterTurn;
    const rm::sim::Event shot{.kind=rm::sim::EventKind::WeaponFired, .unit=shooter,
        .visualWeaponIndex=1, .launchVelocity=rm::test::at(0,0,-10)};
    scene.events.emit(shot);
    scene.publish(1);
    scene.advanceSecondaryTurrets(0);
    scene.gatherForDrawing();
    REQUIRE(batch.instances.size() == 1);
    const auto& instance = batch.instances.front();
    CHECK(instance.turretYaw == Approx(std::numbers::pi_v<float> / 2));
    // Check the GPU palette directly, independently of trialAlignment.
    const auto joint = batch.secondaryTurrets.boneJoints.at(5);
    REQUIRE(joint != 0);
    const auto& arm = batch.secondaryPoses.at(joint - 1);
    const auto direction = rm::rotateByQuaternion(arm.rotation, {0,0,1});
    CHECK(direction[0] == Approx(1.0f).margin(0.001f));
    const auto muzzle = scene.weaponMuzzle(shooter, {}, 0, &instance, 1);
    REQUIRE(muzzle);
    CHECK((*muzzle)[2] == Approx(-5.0f).margin(0.001f));
    auto sideways = shot;
    sideways.launchVelocity = rm::test::at(1,0,0);
    REQUIRE(scene.trialAlignment(sideways));
    CHECK(*scene.trialAlignment(sideways) == Approx(90).margin(0.01));
}

TEST_CASE("secondary guns track the simulated shot through a moving contact",
          "[turret][multi-mount][tracking]") {
    using rm::sim::Fx;
    rm::app::UnitScene scene;
    scene.armies = rm::sim::freeForAll(2);
    auto& tank = scene.definitions.emplace_back(turretTank());
    auto& model = scene.models.emplace_back(turretModel());
    tank.meshToElmos = 1.0f;
    model.bones.insert(model.bones.end(), {
        {.name = "Ring", .parent = 0, .globalOffset = {0, 1, 0}},
        {.name = "Gun", .parent = 4, .globalOffset = {0, 1, 0}},
        {.name = "Tip", .parent = 5, .globalOffset = {0, 1, 3}},
    });
    auto gun = tank.weapons.front();
    gun.label = "Secondary";
    gun.turretYawBone = "Ring";
    gun.turretPitchBone = "Gun";
    gun.muzzleBone = "Tip";
    gun.turretYawSpeedRadPerSecond = gun.turretPitchSpeedRadPerSecond =
        std::numbers::pi_v<float> / rm::app::gAppTickRate.secondsPerTick();
    SECTION("a slower shell leads even when both hulls travel together") {
        gun.muzzleVelocityElmosPerSecond = 65.f;
    }
    SECTION("a zero flight-time weapon does not lead") { gun.muzzleVelocityElmosPerSecond = 0.f; }
    SECTION("an arced shot elevates the bore above the moving target") {
        gun.arc = rm::unitdef::BallisticArc::Low;
    }
    SECTION("a beam lands now, at the unled endpoint") { gun.beam = true; }
    SECTION("the authored lead opt-out is respected") { gun.leadTarget = false; }
    SECTION("the radar track leads from the blip, not the hull") {
        tank.radarRadiusElmos = 400.0f;
        gun.maxRange = Fx::fromInt(400);
        scene.intel.configure(2, Fx::fromInt(512), Fx::fromInt(512),
                              rm::sim::VisionStyle::ForgedAlliance);
    }
    tank.weapons.push_back(gun);
    rm::app::resolveMuzzleBones(tank, model);
    const auto type = scene.catalog.add(&tank, rm::app::gAppTickRate);
    scene.setTypeTraits(type, rm::data::moveDefFor(tank), tank.meshToElmos);
    auto rig = rm::app::resolveTurretRig(model, &tank);
    scene.batches.emplace_back(rm::UnitBatch{
        .model = &model, .turretAim = std::move(rig.rig), .turretWeapon = rig.weapon,
        .secondaryTurrets = std::move(rig.secondaryTurrets),
    });
    scene.setBatchForType(type, 0);
    rm::app::publishTurretMount(scene, type, tank.meshToElmos);
    const auto spawn = [&](int army, int z) {
        return scene.store.spawn({.type = type,
            .transform = {.x = Fx::fromInt(200), .z = Fx::fromInt(z)},
            .motion = rm::app::motionFor(tank, army), .health = rm::sim::initialHealth(tank.health)});
    };
    const auto shooter = spawn(0, 200);
    const auto target = spawn(1, 300);
    scene.store.motion()[shooter.index].stepX = Fx::fromInt(4);
    scene.store.motion()[target.index].stepX = Fx::fromInt(4);
    if (scene.intel.active()) {
        scene.intel.update(scene.store, scene.catalog, scene.armies, nullptr);
        REQUIRE(rm::sim::contactKindForUnit(0, target.index, scene.store, scene.catalog,
                                            scene.armies, scene.intel) == rm::sim::ContactKind::Radar);
    }

    // Predict before a shot exists, then use fireWeapons as the independent
    // reference, including its muzzle height, flight time and radar error.
    constexpr rm::TickIndex tick = 3;
    scene.store.health()[shooter.index].automaticTargets = {{}, target};
    scene.publish(tick);
    scene.advanceSecondaryTurrets(tick);
    const auto predicted = scene.weaponMuzzle(shooter, {}, 0, nullptr, 1);
    REQUIRE(predicted);
    scene.events.beginFrame(tick);
    rm::sim::fireWeapons(scene.store, scene.catalog, scene.armies, scene.projectiles,
                         rm::app::gAppTickRate, &scene.events,
                         scene.intel.active() ? &scene.intel : nullptr, nullptr, tick);
    const auto shots = scene.events.all();
    const auto fired = std::ranges::find_if(shots, [&](const auto& shot) {
        return shot.unit == shooter && shot.visualWeaponIndex == 1;
    });
    REQUIRE(fired != shots.end());
    const auto& direction = gun.beam ? fired->at : fired->launchVelocity;
    const float dx = rm::sim::fxToFloat(direction[0]) - (gun.beam ? 200.f : 0.f);
    const float dy = rm::sim::fxToFloat(direction[1]) - (gun.beam ? 1.f : 0.f);
    const float dz = rm::sim::fxToFloat(direction[2]) - (gun.beam ? 200.f : 0.f);
    const float scale = 3.f / std::hypot(dx, dy, dz);
    CHECK((*predicted)[0] == Approx(200.f + dx * scale).margin(0.001f));
    CHECK((*predicted)[1] == Approx(1.f + dy * scale).margin(0.001f));
    CHECK((*predicted)[2] == Approx(200.f + dz * scale).margin(0.001f));

    // A kill in the same tick retires the target, not the launch solution.
    scene.store.kill(target);
    scene.publish(tick + 1);
    scene.advanceSecondaryTurrets(tick);
    const auto launched = scene.weaponMuzzle(shooter, {}, 0, nullptr, 1);
    REQUIRE(launched);
    for (std::size_t axis = 0; axis < 3; ++axis)
        CHECK((*launched)[axis] == Approx((*predicted)[axis]).margin(0.001f));
    scene.events.beginFrame(tick + 1);
    scene.publish(tick + 2);
    scene.advanceSecondaryTurrets(tick + 1);
    const auto idle = scene.weaponMuzzle(shooter, {}, 0, nullptr, 1);
    REQUIRE(idle);
    CHECK((*idle)[0] == Approx(200.f));
    CHECK((*idle)[1] == Approx(1.f));
    CHECK((*idle)[2] == Approx(203.f));
}

TEST_CASE("authored firing branches pose independently of the aim marker", "[turret][corpus]") {
    const auto* env = std::getenv("RM_UNIT_CORPUS");
    const auto* home = std::getenv("HOME");
    const auto root = env ? std::filesystem::path{env}
        : std::filesystem::path{home ? home : ""} / "projects/llm/input/faf/units";
    if (!std::filesystem::is_directory(root)) SKIP("no unit corpus at " + root.string());

    for (const std::string id : {"URS0302", "XRA0305", "URL0203", "DRA0202", "URB2302"}) {
        CAPTURE(id);
        const auto path = root / id / (id + "_unit.bp");
        auto def = rm::unitbp::loadFile(path);
        REQUIRE(def);
        const auto model = rm::scm::loadFile(rm::unitbp::resolveMesh(*def, path, root.parent_path()));
        REQUIRE(model);
        rm::app::resolveWeaponBones(*def, *model);
        rm::app::resolveMuzzleBones(*def, *model);
        auto rig = rm::app::resolveTurretRig(*model, &*def);
        rm::app::UnitScene scene;
        auto& unit = scene.definitions.emplace_back(std::move(*def));
        const auto type = scene.catalog.add(&unit, rm::app::gAppTickRate);
        const auto scale = unit.meshToElmos;
        scene.setTypeTraits(type, rm::data::moveDefFor(unit), scale);
        auto& batch = scene.batches.emplace_back(rm::UnitBatch{
            .model = &*model, .turretAim = std::move(rig.rig), .turretWeapon = rig.weapon,
            .secondaryTurrets = std::move(rig.secondaryTurrets),
            .recoilFlags = std::move(rig.recoilFlags), .recoilDistanceElmos = rig.recoilDistanceElmos,
        });
        scene.setBatchForType(type, 0);
        rm::app::publishTurretMount(scene, type, scale);
        const auto shooter = scene.store.spawn({.type = type, .health = rm::sim::initialHealth(unit.health)});
        auto& motion = scene.store.motion()[shooter.index];
        if (id == "URS0302") {
            motion.turretPitch = rm::sim::kBradQuarterTurn;
        } else if (id == "XRA0305") {
            motion.turretYaw = motion.turretYaw2 = rm::sim::kBradQuarterTurn / 2;
        } else {
            motion.turretYaw = rm::sim::kBradQuarterTurn;
        }
        scene.publish(0);
        scene.publish(1);
        scene.gatherForDrawing(1.0f);
        REQUIRE(batch.instances.size() == 1);
        auto pose = batch.instances.front();
        const auto bone = [&](std::string_view name) {
            const auto found = std::ranges::find(model->bones, name, &rm::ModelBone::name);
            REQUIRE(found != model->bones.end());
            return static_cast<std::size_t>(found - model->bones.begin());
        };
        const auto drawn = [&](std::size_t index) {
            const auto joint = batch.secondaryTurrets.boneJoints.at(index);
            REQUIRE(joint != 0);
            const auto& transform = batch.secondaryPoses.at(joint - 1);
            auto point = rm::rotateByQuaternion(transform.rotation, model->bones[index].globalOffset);
            for (std::size_t axis = 0; axis < 3; ++axis) point[axis] += transform.translation[axis];
            return point;
        };
        const auto checkExit = [&](int weapon, int barrel, std::array<float, 3> expected) {
            const auto tip = scene.weaponMuzzle(shooter, {}, barrel, &pose, weapon);
            REQUIRE(tip);
            for (std::size_t axis = 0; axis < 3; ++axis) {
                CHECK((*tip)[axis] == Approx(scale * expected[axis]).margin(0.0001f));
            }
        };
        if (id == "URS0302") {
            int barrel = 0;
            for (const auto* name : {"Front_Muzzle01", "Front_Muzzle03"}) {
                const auto index = bone(name);
                const auto& exit = model->bones[index];
                const auto& pivot = model->bones.at(static_cast<std::size_t>(exit.parent)).globalOffset;
                const auto tip = drawn(index);
                CHECK(tip[1] == Approx(pivot[1] - exit.offset[2]).margin(0.0001f));
                CHECK(tip[2] == Approx(pivot[2] + exit.offset[1]).margin(0.0001f));
                checkExit(0, ++barrel, tip);
            }
        } else if (id == "XRA0305") {
            const auto ring = bone("Turret_Down_02");
            const auto& pivot = model->bones[ring].globalOffset;
            const auto index = bone("Turret_Down_Muzzle_02");
            const auto& rest = model->bones[index].globalOffset;
            const std::array<float, 3> expected{pivot[0] + rest[2] - pivot[2], rest[1],
                                                pivot[2] - rest[0] + pivot[0]};
            const auto tip = drawn(index);
            for (std::size_t axis = 0; axis < 3; ++axis) {
                CHECK(tip[axis] == Approx(expected[axis]).margin(0.0001f));
            }
            checkExit(0, 1, expected);
        } else if (id == "URL0203") {
            const auto& pivot = model->bones[bone("Turret02")].globalOffset;
            const auto& exit = model->bones[bone("Turret03_Muzzle")].offset;
            for (int weapon : {0, 2}) {
                checkExit(weapon, 0, {pivot[0] + exit[2], pivot[1] + exit[1], pivot[2] - exit[0]});
            }
            const auto& mount = scene.catalog.turretMount(type);
            const auto& aim = model->bones[bone("Turret02_Muzzle")].globalOffset;
            CHECK(mount.muzzle[2] == rm::sim::fxFromFloat(aim[2] * scale));
            // The simulation still aims with its original marker, but the
            // ribbon must start at the visible exit, exactly like the flash.
            const auto origin = scene.trailOrigin(shooter, unit.weapons[0].projectileId, 0);
            REQUIRE(origin);
            CHECK(origin == scene.weaponMuzzle(shooter, {}, 0, nullptr, 0));
        } else if (id == "DRA0202") {
            for (int weapon : {0, 1}) {
                checkExit(weapon, 0, model->bones[bone("Projectile")].globalOffset);
                checkExit(weapon, 1, model->bones[bone("Projectile01")].globalOffset);
            }
            // The AA rack alternates tubes within a burst, the ground
            // launcher fires its two racks together. Neither uses the aim marker.
            const auto& aa = unit.weapons[0];
            const auto second = aa.salvoExit(aa.burstSize - 1, 0);
            const auto origin = scene.trailOrigin(shooter, aa.projectileId, 0, second);
            REQUIRE(origin);
            CHECK(origin == scene.weaponMuzzle(shooter, {}, 1, nullptr, 0));
            std::vector<rm::sim::Event> flashes;
            for (int wi : {0, 1}) {
                flashes.push_back(scene.combatVisualEvent({.kind=rm::sim::EventKind::WeaponFired,
                    .unit=shooter, .visualWeaponIndex=wi}));
            }
            scene.appendLinkedFlashes(flashes);
            REQUIRE(flashes.size() == 3);
            CHECK(flashes[2].visualWeaponIndex == 1);
            CHECK(flashes[1].at2 != flashes[2].at2);
            for (std::size_t axis = 0; axis < 3; ++axis)
                CHECK(flashes[2].at2[axis] == rm::sim::fxFromFloat((*origin)[axis]));
        } else {
            pose.recoil = 1;
            const auto& pivot = model->bones[bone("Turret")].globalOffset;
            const auto& rest = model->bones[bone("Turret_Muzzle")].globalOffset;
            checkExit(0, 0, {pivot[0] + rest[2] - pivot[2], rest[1], pivot[2] - rest[0] + pivot[0]});
        }
    }
}

TEST_CASE("a turreted unit aims its drawn turret at its live target", "[turret]") {
    const rm::HeightField field = flatField();
    rm::app::UnitScene scene;
    scene.armies = rm::sim::freeForAll(2);
    scene.players = rm::sim::onePlayerPerArmy(2, 0);
    scene.economies.assign(2, rm::sim::Economy{});

    const rm::unitdef::UnitDef tank = turretTank();
    scene.definitions.push_back(tank);
    const rm::UnitTypeIndex type =
        scene.catalog.add(&scene.definitions.back(), rm::app::gAppTickRate);
    scene.setTypeTraits(type, rm::data::moveDefFor(tank), 1.0f);

    scene.models.push_back(turretModel());
    const rm::TurretAimSpec spec{
        .yawBone = {.name = "Turret"},
        .pitchBone = {.name = "Barrel"},
        .muzzleBone = {.name = "Muzzle"},
        .yawSlew = 2.0f,
        .pitchSlew = 1.5f,
    };
    scene.batches.push_back(rm::UnitBatch{
        .model = &scene.models.back(),
        .turretAim = rm::resolveTurretAim(scene.models.back(), spec),
        .turretWeapon = 0,
    });
    REQUIRE(scene.batches.back().turretAim.exists());
    scene.setBatchForType(type, 0);
    // The sim's own mount: slew, gate and launch origin all read the catalog,
    // not the drawn rig. The muzzle offset is what resolveMuzzleBones would
    // write — the Muzzle bone's rest position in elmos.
    scene.definitions.back().weapons[0].visualMuzzleOffset = {0.0f, 1.0f, 3.0f};
    rm::app::publishTurretMount(scene, type, 1.0f);
    REQUIRE(scene.catalog.turretMount(type).present);

    // Shooter faces +Z; the target stands off to +X, so an aiming turret shows yaw.
    const rm::sim::UnitId shooter = scene.store.spawn(rm::sim::UnitStore::Spawn{
        .type = type,
        .transform = {.x = rm::sim::fxFromFloat(0.0f), .z = rm::sim::fxFromFloat(0.0f)},
        .motion = rm::app::motionFor(tank, 0),
        .health = rm::sim::initialHealth(rm::sim::Mag::fromInt(100)),
    });
    const rm::sim::UnitId target = scene.store.spawn(rm::sim::UnitStore::Spawn{
        .type = type,
        .transform = {.x = rm::sim::fxFromFloat(50.0f), .z = rm::sim::fxFromFloat(0.0f)},
        .motion = rm::app::motionFor(tank, 1),
        .health = rm::sim::initialHealth(rm::sim::Mag::fromInt(100)),
    });

    rm::app::PassabilitySet passability{field, false, 0.0f};
    rm::vfs::Vfs content;
    rm::app::MatchRunner runner =
        rm::app::makeMatchRunner(scene, field, passability, content, {}, {});
    runner.scripts.clear();
    for (int tick = 0; tick < 5; ++tick) {
        (void)rm::app::advanceMatch(runner, tick, 0.0f);
    }
    // The sim acquired the target for the turreted weapon.
    REQUIRE(scene.store.health()[shooter.index].automaticTargets.size() == 1);
    CHECK(scene.store.health()[shooter.index].automaticTargets[0] == target);
    // The SIM slews the ring now: 2 rad/s at ten ticks a second lands the
    // quarter turn in ~8 ticks, and the fire gate holds shots until it does.
    for (int tick = 5; tick < 20; ++tick) {
        (void)rm::app::advanceMatch(runner, tick, 0.0f);
    }

    scene.publish(19);
    scene.publish(19);
    scene.gatherForDrawing(1.0f, nullptr, {}, 0.0f);
    REQUIRE(scene.batches[0].instances.size() == 2);
    for (const rm::UnitInstance& instance : scene.batches[0].instances) {
        // Both shooters have a barrel pivot one unit above ground. Their enemies
        // are 50 units away, at ground level: this expectation never calls aimAt.
        const float dx = instance.position[0] < 25.0f ? 50.0f : -50.0f;
        const auto error = instance.barrelAlignmentErrorDegrees(
            scene.batches[0].turretAim, 2, {0, 1, 0}, {0, 1, 3}, {dx, -1, 0});
        REQUIRE(error.has_value());
        INFO("barrel alignment error (degrees): " << *error);
        // Sub-degree, not zero: the solve aims the MUZZLE at the target while
        // this measures the pitch bone's own axis — a bone base an elmo off the
        // muzzle keeps ~0.2 degrees of parallax no solve can remove.
        CHECK(*error < 0.5f);
    }

    const auto logPath = std::filesystem::temp_directory_path() / "rm-trial-alignment.log";
    std::filesystem::remove(logPath);
    REQUIRE(rm::log::configure({.filePath = logPath.string(), .stderrEnabled = false}));
    struct RestoreLogging {
        ~RestoreLogging() { (void)rm::log::configure({}); }
    } restoreLogging;
    // The metric reads the bore and the launch off the EVENT now — no drawn
    // frame required — so a test shot states both explicitly: a barrel on +X
    // against a +Z launch is a right angle by construction.
    scene.events.beginFrame(7);
    scene.events.emit(rm::sim::Event{
        .kind = rm::sim::EventKind::WeaponFired, .unit = shooter,
        .visualId = "test_turret_tank:test turret gun", .visualWeaponIndex = 0,
        .launchVelocity = {rm::sim::Fx{}, rm::sim::Fx{}, rm::sim::Fx::fromInt(1)},
        .visualBarrel = {rm::sim::Fx::fromInt(1), rm::sim::Fx{}, rm::sim::Fx{}}});
    scene.logTrialAlignment();
    scene.gatherForDrawing(1.0f, nullptr, {}, 1.0f / 60.0f);
    // A deliberately sideways launch must print 90, not a success flag.
    std::ifstream logInput(logPath);
    const std::string logged{std::istreambuf_iterator<char>{logInput}, {}};
    CHECK(logged.find("[trial-aim]") != std::string::npos);
    CHECK(logged.find("[trial-aim]") == logged.rfind("[trial-aim]"));
    // Exactly ninety degrees: perpendicular by construction. And the tick the
    // record carried is the one the log names — the attribution the headless
    // pre-run used to flatten to zero.
    const auto degreePos = logged.find("error_deg=");
    REQUIRE(degreePos != std::string::npos);
    CHECK(std::strtof(logged.c_str() + degreePos + 10, nullptr) > 89.0f);
    CHECK(logged.find("draw_tick=7") != std::string::npos);
    CHECK(logged.find("weapon=test_turret_tank:test turret gun") != std::string::npos);
    CHECK(logged.find('\033') == std::string::npos);
    std::filesystem::remove(logPath);
}

TEST_CASE("trial aim measures the firing joint, not the last drawn pose or the intended target",
          "[turret][trial-aim]") {
    rm::app::UnitScene scene;
    auto tank = turretTank();
    auto model = turretModel();
    model.bones.insert(model.bones.end(), {
        {.name = "SideRing", .parent = 0, .globalOffset = {2, 1, 0}},
        {.name = "SidePitch", .parent = 4, .globalOffset = {2, 1, 0}},
        {.name = "SideTip", .parent = 5, .globalOffset = {2, 1, 3}},
    });
    // The label alone is ambiguous. Slot 1 is the gun aimed broadside.
    auto side = tank.weapons.front();
    side.turretYawBone = "SideRing";
    side.turretPitchBone = "SidePitch";
    side.muzzleBone = "SideTip";
    tank.weapons.push_back(side);
    side.turreted = false;
    tank.weapons.push_back(side);
    tank.meshToElmos = 2.0f;
    rm::app::resolveMuzzleBones(tank, model);
    const auto type = scene.catalog.add(&tank, rm::app::gAppTickRate);
    scene.setTypeTraits(type, rm::data::moveDefFor(tank), tank.meshToElmos);
    auto rig = rm::app::resolveTurretRig(model, &tank);
    scene.batches.push_back({.model = &model, .turretAim = std::move(rig.rig),
                             .turretWeapon = rig.weapon,
                             .secondaryTurrets = std::move(rig.secondaryTurrets)});
    scene.setBatchForType(type, 0);
    const auto id = scene.store.spawn({.type = type, .health = rm::sim::initialHealth(tank.health)});
    auto& poses = scene.secondaryAim[id.index];
    poses.id = id;
    poses.byWeapon.resize(2);
    poses.byWeapon[1].current.yaw = std::numbers::pi_v<float> / 2;
    rm::sim::Event shot{.kind = rm::sim::EventKind::WeaponFired, .unit = id,
                        .visualId = "test_turret_tank:test turret gun", .visualWeaponIndex = 1,
                        .visualDirection = rm::test::at(1, 0, 0),
                        .launchVelocity = rm::test::at(0, 0, 5)};
    const auto sideways = scene.trialAlignment(shot);
    REQUIRE(sideways);
    CHECK(*sideways == Approx(90).margin(0.001));
    shot.launchVelocity = rm::test::at(5, 0, 0);
    const auto aligned = scene.trialAlignment(shot);
    REQUIRE(aligned);
    CHECK(*aligned < 0.001f);
    shot.launchVelocity = {};
    const auto stopped = scene.trialAlignment(shot);
    REQUIRE_FALSE(stopped);
    CHECK(std::string_view{stopped.error()} == "zero-direction");

    // The beam starts at the posed tip (10,2,0), not the sim's hull
    // placeholder. Its direction is unrelated to the projectile velocity.
    shot.kind = rm::sim::EventKind::BeamFired;
    shot.at = rm::test::at(10, 2, 8);
    const auto beam = scene.trialAlignment(shot);
    REQUIRE(beam);
    CHECK(*beam == Approx(90).margin(0.001));
    shot.visualWeaponIndex = 2;
    const auto fixed = scene.trialAlignment(shot);
    REQUIRE_FALSE(fixed);
    CHECK(std::string_view{fixed.error()} == "fixed");
    shot.visualWeaponIndex = 1;
    model.bones[6].globalOffset = model.bones[5].globalOffset;
    const auto point = scene.trialAlignment(shot);
    REQUIRE_FALSE(point);
    CHECK(std::string_view{point.error()} == "point-muzzle");
}
