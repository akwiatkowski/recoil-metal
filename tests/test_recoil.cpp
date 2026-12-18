// Recoil slides: a barrel kicks back along its aim axis when its weapon fires,
// then runs home at the authored return speed.
//
// Physical racks use the secondary joint palette. A batch without rack
// bindings can still use the primary instance's two scalar channels.
#include "core/model/BuilderAim.hpp"

#include "app/Match.hpp"
#include "core/data/MoveDef.hpp"
#include "core/map/HeightField.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "support/FxMatchers.hpp"
#include "app/SceneBuild.hpp"
#include "core/unit/UnitBlueprint.hpp"
#include "core/vfs/Vfs.hpp"

#include <cstdlib>
#include <filesystem>

using Catch::Approx;
#include <cstdint>

namespace {

[[nodiscard]] rm::Model gunModel() {
    rm::Model model;
    model.family = rm::Family::SupremeCommander;
    model.bones = {
        rm::ModelBone{.name = "Hull", .parent = -1},
        rm::ModelBone{.name = "Turret", .parent = 0, .offset = {{0.0f, 1.0f, 0.0f}},
                      .globalOffset = {{0.0f, 1.0f, 0.0f}}},
        rm::ModelBone{.name = "Barrel", .parent = 1, .globalOffset = {{0.0f, 1.0f, 0.0f}}},
        rm::ModelBone{.name = "Muzzle", .parent = 2, .offset = {{0.0f, 0.0f, 3.0f}},
                      .globalOffset = {{0.0f, 1.0f, 3.0f}}},
        rm::ModelBone{.name = "Rack", .parent = 2, .offset = {{0.5f, 0.0f, 1.0f}},
                      .globalOffset = {{0.5f, 1.0f, 1.0f}}},
        rm::ModelBone{.name = "Tele", .parent = 4, .offset = {{0.0f, 0.0f, 0.5f}},
                      .globalOffset = {{0.5f, 1.0f, 1.5f}}},
    };
    return model;
}

} // namespace

TEST_CASE("beam and flash use the interpolated hull and turret", "[weapon-visuals][recoil]") {
    rm::app::UnitScene scene;
    scene.interpolate = true;
    rm::unitdef::UnitDef def;
    def.name = "Tank";
    auto& gun = def.weapons.emplace_back();
    gun.label = "Gun";
    gun.muzzleBone = "Muzzle";
    scene.models.push_back(gunModel());
    const auto& model = scene.models.back();
    gun.visualMuzzleOffset = model.bones[3].globalOffset;
    const auto type = scene.catalog.add(&def);
    scene.setTypeTraits(type, rm::data::moveDefFor(def), 1.0f);
    scene.batches.push_back(rm::UnitBatch{.model=&model,
        .turretAim=rm::resolveTurretAim(model, rm::TurretAimSpec{
            .yawBone={.name="Turret"}, .pitchBone={.name="Barrel"}, .muzzleBone={.name="Muzzle"}}),
        .turretWeapon=0});
    scene.setBatchForType(type, 0);
    const auto shooter = scene.store.spawn({.type=type});
    const auto target = scene.store.spawn({.type=type, .transform={.x=rm::test::fx(40)}});
    scene.publish(1);
    scene.store.motion()[shooter.index].turretYaw = rm::sim::kBradQuarterTurn;
    scene.store.transforms()[shooter.index].x = rm::test::fx(10);
    scene.store.transforms()[target.index].x = rm::test::fx(60);
    scene.publish(2);
    scene.gatherForDrawing(0.5f);
    REQUIRE(scene.drawnAt(shooter));
    const auto where = *scene.drawnAt(shooter);
    const auto& pose = scene.drawScratch[where.batch][where.instance];
    const auto muzzle = scene.weaponMuzzle(shooter, "Tank:Gun", 0, &pose);
    REQUIRE(muzzle);
    // Halfway through a quarter turn, the three-elmo barrel projects equally onto X and Z.
    const float reach = 3.0f / std::sqrt(2.0f);
    CHECK((*muzzle)[0] == Approx(5 + reach));
    CHECK((*muzzle)[2] == Approx(reach));

    auto& visuals = scene.weaponVisuals;
    visuals.materials.emplace_back().width = 1.0f;
    visuals.definitions["tank:gun"] = {0};
    const rm::sim::Event shot{.kind=rm::sim::EventKind::WeaponFired, .unit=shooter,
        .at2={rm::test::fx(13), rm::test::fx(1), {}}, .visualId="Tank:Gun"};
    auto beam = shot;
    beam.kind = rm::sim::EventKind::BeamFired;
    beam.instigator = target;
    beam.at[0] = rm::test::fx(60);
    beam.visualDuration = rm::test::fx(1);
    std::vector<rm::Particle> particles;
    rm::emitCombatEffects(particles, std::array{shot, beam}, &visuals, &scene.combatEffectState);
    REQUIRE_FALSE(particles.empty());
    auto frame = particles;
    scene.poseCombatParticles(frame);
    CHECK(frame.front().origin[0] == Approx((*muzzle)[0]));
    CHECK(frame.front().origin[2] == Approx((*muzzle)[2]));
    const auto& strip = frame.back();
    CHECK(strip.origin[0] == Approx((*muzzle)[0]));
    CHECK(strip.origin[2] == Approx((*muzzle)[2]));
    CHECK(strip.origin[0] + strip.length * strip.axis[0] == Approx(50));
    // The next frame reuses the same tick without dragging the old particles.
    scene.gatherForDrawing(1.0f);
    frame = particles;
    scene.poseCombatParticles(frame);
    CHECK(frame.front().origin[0] == Approx(13));
    CHECK(frame.back().origin[0] + frame.back().length * frame.back().axis[0] == Approx(60));
}

TEST_CASE("a recoil rig marks only the rack subtree", "[recoil]") {
    const std::vector<std::uint32_t> flags = rm::resolveRecoilFlags(gunModel(), "Rack");
    REQUIRE(flags.size() == 6);
    CHECK(flags[0] == 0U);
    CHECK(flags[1] == 0U);
    CHECK(flags[2] == 0U);
    CHECK(flags[3] == 0U);
    CHECK(flags[4] == rm::kBuilderRecoilBone);
    // The telescope descends from the rack: it rides the rack's slide AND
    // carries its own channel — retail's two stacked manipulators.
    CHECK(flags[5] == rm::kBuilderRecoilBone);
}

TEST_CASE("recoil bone names match case-insensitively", "[recoil]") {
    CHECK(rm::resolveRecoilFlags(gunModel(), "NoSuchBone").empty());
    rm::Model model = gunModel();
    model.bones[4].name = "rack";
    const std::vector<std::uint32_t> flags = rm::resolveRecoilFlags(model, "Rack");
    REQUIRE(flags.size() == 6);
    CHECK(flags[4] == rm::kBuilderRecoilBone);
}

TEST_CASE("recoil decays linearly home and never goes negative", "[recoil]") {
    // A quarter of the travel per step: four steps home from a full kick.
    CHECK(rm::stepRecoil(1.0f, 0.25f) == Approx(0.75f));
    CHECK(rm::stepRecoil(0.75f, 0.25f) == Approx(0.5f));
    CHECK(rm::stepRecoil(0.1f, 0.25f) == 0.0f);
    CHECK(rm::stepRecoil(0.0f, 0.25f) == 0.0f);
}

TEST_CASE("a telescope rig marks its own subtree with its own bit", "[recoil]") {
    // The telescope is a second CSlideManipulator in retail, not a second
    // distance on the rack's — its subtree carries bit 7 beside the rack's
    // bit 2, and a bone inside both subtrees slides by the sum.
    const std::vector<std::uint32_t> flags =
        rm::resolveTelescopeFlags(gunModel(), "Rack");
    REQUIRE(flags.size() == 6);
    CHECK(flags[4] == rm::kBuilderTelescopeBone);
    CHECK(flags[5] == rm::kBuilderTelescopeBone);
    CHECK(rm::resolveTelescopeFlags(gunModel(), "NoSuchBone").empty());
    CHECK(rm::resolveTelescopeFlags(gunModel(), "").empty());
}

TEST_CASE("the default return speed finishes the slide inside the firing interval",
          "[recoil]") {
    // defaultweapons.lua:62 — only 6 of ~206 recoil weapons author
    // RackRecoilReturnSpeed; the rest ride
    //   abs(dist / ((1/RateOfFire) - MuzzleChargeDelay)) * 1.25
    // "so that it finishes returning just as the next shot is ready".
    //
    // UEL0201's Striker: dist 2 mesh, RoF 1, no charge delay → 2.5 mesh/s,
    // which is 1.25 of the 2-mesh travel per second → 0.125 of travel per
    // 10 Hz tick (home in 8 ticks, 80% of the 1 s interval).
    rm::unitdef::Weapon striker;
    striker.recoilDistanceMesh = -2.0f;
    striker.rateOfFire = 1.0f;
    const rm::RecoilSpec strikerSpec =
        rm::resolveRecoilSpec(striker, 1.0f, 10.0f);
    CHECK(strikerSpec.rackDistanceElmos == Approx(-2.0f));  // SIGNED, as authored
    CHECK(strikerSpec.rackReturnPerTick == Approx(0.125f));
    CHECK(strikerSpec.telescopeDistanceElmos == 0.0f);      // no telescope bone

    // XSL0111's missile rack: dist 1, RoF 0.15, charge delay 0.1 →
    // 1/(6.667-0.1)*1.25 = 0.1903 mesh/s → 0.019 of travel per tick.
    rm::unitdef::Weapon rack;
    rack.recoilDistanceMesh = -1.0f;
    rack.rateOfFire = 0.15f;
    rack.muzzleChargeDelaySeconds = 0.1f;
    const rm::RecoilSpec rackSpec = rm::resolveRecoilSpec(rack, 1.0f, 10.0f);
    CHECK(rackSpec.rackReturnPerTick == Approx(0.019034f).epsilon(0.001));

    // An authored speed wins over the formula (the 6 weapons that state one).
    rm::unitdef::Weapon authored = striker;
    authored.recoilReturnSpeedMeshPerSecond = 10.0f;
    CHECK(rm::resolveRecoilSpec(authored, 1.0f, 10.0f).rackReturnPerTick
          == Approx(0.5f));  // 10 mesh/s over 2 mesh of travel, per 10 Hz tick

    // Lua edge cases: RateOfFire 0 divides by zero and yields speed 0 — the
    // slide stays kicked forever; a charge delay past the interval yields inf
    // — the slide snaps home in one step.
    rm::unitdef::Weapon frozen = striker;
    frozen.rateOfFire = 0.0f;
    CHECK(rm::resolveRecoilSpec(frozen, 1.0f, 10.0f).rackReturnPerTick == 0.0f);
    rm::unitdef::Weapon instant = striker;
    instant.muzzleChargeDelaySeconds = 1.0f;  // window 0 → inf speed
    CHECK(rm::resolveRecoilSpec(instant, 1.0f, 10.0f).rackReturnPerTick == 1.0f);
}

TEST_CASE("the telescope channel takes the rack distance when unstated", "[recoil]") {
    // `v.TelescopeRecoilDistance or bp.RackRecoilDistance` (defaultweapons.lua:283):
    // absent falls back to the rack's goal; authored stands on its own — and
    // both channels run home at the SAME speed, so the longer travel takes
    // proportionally longer per tick.
    rm::unitdef::Weapon gun;
    gun.recoilDistanceMesh = -15.0f;
    gun.rateOfFire = 0.1f;
    gun.telescopeBone = "Barrel_B02";
    const rm::RecoilSpec fallback = rm::resolveRecoilSpec(gun, 1.0f, 10.0f);
    CHECK(fallback.telescopeDistanceElmos == Approx(-15.0f));
    CHECK(fallback.telescopeReturnPerTick == Approx(fallback.rackReturnPerTick));

    gun.telescopeDistanceMesh = -20.0f;  // UEB2302's authored telescope
    const rm::RecoilSpec spec = rm::resolveRecoilSpec(gun, 1.0f, 10.0f);
    CHECK(spec.telescopeDistanceElmos == Approx(-20.0f));
    // The formula uses the LARGER travel: dist = max(15,20) = 20 →
    // 20/(10-0)*1.25 = 2.5 mesh/s for BOTH sliders. Per tick: rack returns
    // 2.5/15/10 of its travel, the telescope 2.5/20/10 — the longer travel
    // takes proportionally longer, exactly like retail's shared SetSpeed.
    CHECK(spec.rackReturnPerTick == Approx(0.016667f).epsilon(0.001));
    CHECK(spec.telescopeReturnPerTick == Approx(0.0125f));
}

TEST_CASE("a positive recoil distance keeps its sign — the slide goes forwards",
          "[recoil]") {
    // UEL0203 authors +0.1: the sign is data, not a convention. The old
    // magnitude-only path would have kicked it backwards like every other gun.
    rm::unitdef::Weapon gun;
    gun.recoilDistanceMesh = 0.1f;
    gun.rateOfFire = 3.0f;
    const rm::RecoilSpec spec = rm::resolveRecoilSpec(gun, 0.56f, 10.0f);
    CHECK(spec.rackDistanceElmos == Approx(0.056f));
    CHECK(spec.rackDistanceElmos > 0.0f);
}

TEST_CASE("a fired gun draws its barrel back, then runs it home", "[recoil]") {
    // End to end through the match: two enemies in range, the shots kick the
    // slide to full and the ticks run it home. Fully synthetic like the turret
    // scene test — the batch carries a resolved rack, the sim fires the gun.
    rm::HeightField field;
    field.squaresX = 128;
    field.squaresZ = 128;
    field.baseHeight = 0.0f;
    field.heightScale = 1.0f;
    field.raw.assign(field.sampleCount(), std::uint16_t{0});
    rm::app::UnitScene scene;
    scene.armies = rm::sim::freeForAll(2);
    scene.players = rm::sim::onePlayerPerArmy(2, 0);
    scene.economies.assign(2, rm::sim::Economy{});

    rm::unitdef::UnitDef tank;
    tank.name = "test_recoil_tank";
    tank.motion = rm::unitdef::MotionType::Land;
    tank.speedElmosPerSecond = 10.0f;
    tank.health = rm::sim::Mag::fromInt(100);
    tank.categories = {"LAND"};
    rm::unitdef::Weapon gun;
    gun.label = "test recoil gun";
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
    gun.recoilBone = "Rack";
    gun.recoilDistanceMesh = -2.0f;   // signed, as the corpus authors it
    gun.recoilReturnSpeedMeshPerSecond = 2.0f;
    gun.telescopeBone = "Tele";
    gun.telescopeDistanceMesh = -4.0f;
    tank.weapons.push_back(gun);
    scene.definitions.push_back(tank);
    const rm::UnitTypeIndex type =
        scene.catalog.add(&scene.definitions.back(), rm::app::gAppTickRate);
    scene.setTypeTraits(type, rm::data::moveDefFor(tank), 1.0f);

    scene.models.push_back(gunModel());
    scene.batches.push_back(rm::UnitBatch{
        .model = &scene.models.back(),
        .turretAim = rm::resolveTurretAim(scene.models.back(),
                                          rm::TurretAimSpec{
                                              .yawBone = {.name = "Turret"},
                                              .pitchBone = {.name = "Barrel"},
                                              .muzzleBone = {.name = "Muzzle"},
                                              .yawSlew = 2.0f,
                                              .pitchSlew = 1.5f,
                                          }),
        .turretWeapon = 0,
        .recoilFlags = [&] {
            // Rack AND telescope channels, OR'd like resolveTurretRig does.
            std::vector<std::uint32_t> flags =
                rm::resolveRecoilFlags(scene.models.back(), "Rack");
            const std::vector<std::uint32_t> tele =
                rm::resolveTelescopeFlags(scene.models.back(), "Tele");
            for (std::size_t bone = 0; bone < tele.size(); ++bone) {
                flags[bone] |= tele[bone];
            }
            return flags;
        }(),
        .recoilDistanceElmos = -2.0f,   // signed, as authored
        .recoilReturnPerTick = 0.1f,
        .telescopeDistanceElmos = -4.0f,
        .telescopeReturnPerTick = 0.05f,  // same speed, twice the travel
    });
    REQUIRE(!scene.batches.back().recoilFlags.empty());
    scene.setBatchForType(type, 0);

    (void)scene.store.spawn(rm::sim::UnitStore::Spawn{
        .type = type,
        .transform = {.x = rm::sim::fxFromFloat(0.0f), .z = rm::sim::fxFromFloat(0.0f)},
        .motion = rm::app::motionFor(tank, 0),
        .health = rm::sim::initialHealth(rm::sim::Mag::fromInt(100)),
    });
    (void)scene.store.spawn(rm::sim::UnitStore::Spawn{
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
    // Sample the slide EVERY tick: retail's law is kick-to-full on the fire
    // tick (`SetSpeed(-1)`), one tick held (`WaitTicks(1)`), then the run home
    // — the decay-then-kick order in advanceMatch is what makes a slide
    // kicked this tick read exactly 1.0 before it starts back.
    float firstKick = -1.0f;
    float afterHold = -1.0f;
    float teleKick = -1.0f;
    for (int tick = 0; tick < 8; ++tick) {
        (void)rm::app::advanceMatch(runner, tick, 0.0f);
        for (const auto& kv : scene.recoilShown) {
            const rm::RecoilSlide& slide = kv.second;
            if (slide.rack > 0.0f && firstKick < 0.0f) {
                firstKick = slide.rack;
                teleKick = slide.telescope;
            } else if (firstKick >= 0.0f && afterHold < 0.0f
                       && slide.rack < firstKick) {
                afterHold = slide.rack;
            }
        }
    }
    REQUIRE(runner.shotsFired > 0);
    // The instant kick: full travel the tick the shot leaves, both channels.
    CHECK(firstKick == Approx(1.0f));
    CHECK(teleKick == Approx(1.0f));
    // The run home at the authored rate: 0.1 of travel per tick, so the first
    // decayed sample reads 0.9 — the one-tick hold is the 1.0 above surviving
    // its own tick's decay pass.
    CHECK(afterHold == Approx(0.9f));

    scene.publish(7);
    scene.publish(7);
    scene.gatherForDrawing(1.0f, nullptr, {}, 0.0f);
    REQUIRE(scene.batches[0].instances.size() == 2);
    // Kicked but not yet home: a shot left within the last second and the
    // return takes a full one. The telescope channel rides beside the rack's.
    bool kicked = false;
    bool teleKicked = false;
    for (const rm::UnitInstance& instance : scene.batches[0].instances) {
        if (instance.recoil > 0.0f) {
            kicked = true;
        }
        if (instance.recoilTelescope > 0.0f) {
            teleKicked = true;
        }
    }
    CHECK(kicked);
    CHECK(teleKicked);
}

TEST_CASE("recoil follows the firing exit through dual arms and linked secondary racks",
          "[recoil][turret]") {
    // Both weapons have the same effect label, and both list the non-aim
    // barrel first. The secondary's telescope is the muzzle itself.
    const auto weapons = rm::lua::parseTable(R"({
        { Label='Gun', Turreted=true, TurretBoneYaw='Turret', TurretBonePitch='Barrel',
          TurretBoneMuzzle='Muzzle', TurretDualManipulators=true,
          TurretBoneDualPitch='Left', TurretBoneDualMuzzle='LeftTip',
          RackRecoilDistance=-1, RackRecoilReturnSpeed=2.5, RackBones={
              { RackBone='Left', MuzzleBones={'LeftTip'} },
              { RackBone='Barrel', MuzzleBones={'Muzzle'} },
          } },
        { Label='Gun', Turreted=true, TurretBoneYaw='Rear', TurretBonePitch='Centre',
          TurretBoneMuzzle='CentreTip', RackSlavedToTurret=true, RackFireTogether=true,
          RackRecoilDistance=-1, RackRecoilReturnSpeed=5, RackBones={
              { RackBone='Port', MuzzleBones={'PortTip'}, TelescopeBone='PortTip',
                TelescopeRecoilDistance=-2 },
              { RackBone='Centre', MuzzleBones={'CentreTip'}, TelescopeBone='CentreTip',
                TelescopeRecoilDistance=0 },
          } },
    })");
    REQUIRE(weapons);
    rm::app::UnitScene scene;
    scene.armies = rm::sim::freeForAll(2);
    scene.players = rm::sim::onePlayerPerArmy(2, 0);
    scene.economies.resize(2);
    auto& tank = scene.definitions.emplace_back();
    tank.name = "twin";
    tank.health = rm::test::mag(100);
    tank.meshToElmos = 2;
    tank.weapons = rm::unitdef::weaponsFrom(*weapons);
    auto model = gunModel();
    model.bones.insert(model.bones.end(), {
        {.name="Left", .parent=1, .globalOffset={-1, 1, 0}},
        {.name="LeftTip", .parent=6, .globalOffset={-1, 1, 3}},
        {.name="Rear", .parent=0, .globalOffset={0, 1, 0}},
        {.name="Centre", .parent=8, .globalOffset={0, 1, 0}},
        {.name="CentreTip", .parent=9, .globalOffset={0, 1, 5}},
        {.name="Port", .parent=8, .globalOffset={-1, 1, 0}},
        {.name="PortTip", .parent=11, .globalOffset={-1, 1, 5}},
    });
    rm::app::resolveWeaponBones(tank, model);
    rm::app::resolveMuzzleBones(tank, model);
    const auto type = scene.catalog.add(&tank, rm::app::gAppTickRate);
    scene.setTypeTraits(type, rm::data::moveDefFor(tank), tank.meshToElmos);
    auto rig = rm::app::resolveTurretRig(model, &tank);
    auto& batch = scene.batches.emplace_back(rm::UnitBatch{
        .model=&model, .turretAim=std::move(rig.rig), .turretWeapon=rig.weapon,
        .secondaryTurrets=std::move(rig.secondaryTurrets),
        .recoilFlags=std::move(rig.recoilFlags), .recoilDistanceElmos=rig.recoilDistanceElmos});
    scene.setBatchForType(type, 0);
    rm::app::publishTurretMount(scene, type, tank.meshToElmos);
    const auto shooter = scene.store.spawn({.type=type, .health=rm::sim::initialHealth(tank.health)});
    rm::HeightField field;
    field.squaresX = field.squaresZ = 32;
    field.raw.resize(field.sampleCount());
    rm::app::PassabilitySet passability{field, false, 0.0f};
    rm::vfs::Vfs content;
    auto runner = rm::app::makeMatchRunner(scene, field, passability, content, {}, {});
    runner.scripts.clear();
    const auto fire = [&](int tick, int weapon, std::uint8_t muzzle) {
        const rm::sim::Event shot{.kind=rm::sim::EventKind::WeaponFired, .unit=shooter,
            .visualId="twin:Gun", .visualWeaponIndex=weapon, .visualMuzzleIndex=muzzle};
        scene.events.beginFrame(static_cast<rm::TickIndex>(tick));
        scene.events.emit(shot);
        (void)rm::app::advanceMatch(runner, tick, 0.0f);
        return scene.combatVisualEvent(shot);
    };
    const auto tipZ = [&](int weapon, int muzzle) {
        return scene.weaponMuzzle(shooter, {}, muzzle, nullptr, weapon).value()[2];
    };
    const float dt = rm::app::gAppTickRate.secondsPerTick();

    SECTION("alternating arms return independently while the other arm fires") {
        const auto left = fire(1, 0, 1);
        CHECK(rm::sim::fxToFloat(left.at2[2]) == Approx(4));
        CHECK(tipZ(0, 0) == Approx(6));
        CHECK(tipZ(1, 0) == Approx(10));
        fire(2, 0, 0);
        CHECK(tipZ(0, 0) == Approx(4));
        CHECK(tipZ(0, 1) == Approx(4 + 5 * dt));
        scene.gatherForDrawing(1.0f);
        const auto& pose = batch.instances.front();
        const auto leftTip = scene.weaponMuzzle(shooter, {}, 1, &pose, 0).value();
        CHECK(leftTip[2] == Approx(tipZ(0, 1)));
    }

    SECTION("linked tips ride their own tilted rack and telescope, not the primary") {
        fire(1, 1, 0);
        CHECK(tipZ(0, 0) == Approx(6));
        CHECK(tipZ(1, 0) == Approx(8));
        CHECK(tipZ(1, 1) == Approx(4));
        auto& rear = scene.secondaryAim.at(shooter.index).byWeapon.at(1);
        rear.current.yaw = rm::sim::radiansFromBrad(rm::sim::kBradQuarterTurn);
        scene.gatherForDrawing(1.0f);
        std::vector<rm::sim::Event> shots{scene.combatVisualEvent({
            .kind=rm::sim::EventKind::WeaponFired, .unit=shooter, .visualWeaponIndex=1})};
        scene.appendLinkedFlashes(shots);
        REQUIRE(shots.size() == 2);
        CHECK(rm::sim::fxToFloat(shots[0].at2[0]) == Approx(8));
        CHECK(rm::sim::fxToFloat(shots[1].at2[0]) == Approx(4));
        const auto joint = batch.secondaryTurrets.boneJoints.at(12);
        const auto& posed = batch.secondaryPoses.at(joint - 1);
        const auto vertex = rm::rotateByQuaternion(posed.rotation, model.bones[12].globalOffset);
        const auto tip = scene.weaponMuzzle(shooter, {}, 1, &batch.instances.front(), 1).value();
        for (std::size_t axis = 0; axis < 3; ++axis)
            CHECK(tip[axis] == Approx(2 * (vertex[axis] + posed.translation[axis])).margin(1e-5));
        rear.current.yaw = 0;
        (void)rm::app::advanceMatch(runner, 2, 0.0f);
        CHECK(tipZ(1, 0) == Approx(8 + 10 * dt));
        CHECK(tipZ(1, 1) == Approx(4 + 20 * dt));
    }

    SECTION("one notification for a simultaneous volley kicks and flashes both arms") {
        tank.weapons[0].burstSize = 2;
        std::vector<rm::sim::Event> shots{fire(1, 0, 1)};
        scene.appendLinkedFlashes(shots);
        REQUIRE(shots.size() == 2);
        CHECK(shots[0].at2[0] != shots[1].at2[0]);
        for (const auto& shot : shots) CHECK(rm::sim::fxToFloat(shot.at2[2]) == Approx(4));
        CHECK(tipZ(1, 0) == Approx(10));
    }

    SECTION("unlinked single shots cycle and a recycled slot starts at rest") {
        tank.weapons[1].rackFireTogether = false;
        fire(1, 1, 0);
        CHECK(tipZ(1, 0) == Approx(8));
        CHECK(tipZ(1, 1) == Approx(10));
        const auto port = fire(2, 1, 0);
        CHECK(port.visualMuzzleIndex == 1);
        CHECK(rm::sim::fxToFloat(port.at2[2]) == Approx(4));
        CHECK(tipZ(1, 0) == Approx(8 + 10 * dt));
        scene.store.kill(shooter);
        const auto next = scene.store.spawn({.type=type});
        REQUIRE(next.index == shooter.index);
        CHECK(scene.weaponMuzzle(next, {}, 1, nullptr, 1).value()[2] == Approx(10));
    }
}

TEST_CASE("a fired rack plays its authored reload clip", "[recoil]") {
    // `defaultweapons.lua:202-210` (`PlayFxRackSalvoReloadSequence`): a weapon
    // whose blueprint names `AnimationReload` plays that clip on the unit's
    // animator when the rack salvo reloads. The corpus proves the shape — 2
    // shipped weapons name one (`XSL0111`, `XEL0306`) — and the parse already
    // lands in `Weapon::animationReload`; the draw path must load it the way
    // it loads the walk and unpack clips.
    const char* home = std::getenv("HOME");
    const std::filesystem::path root =
        home ? std::filesystem::path{home} / "projects/llm/input/faf" : std::filesystem::path{};
    if (!std::filesystem::is_directory(root / "units/XSL0111")) SKIP("retail corpus unavailable");
    rm::vfs::Vfs content;
    content.mountDirectory(root);
    rm::app::UnitScene scene;
    const auto launcher = rm::unitbp::loadFile(root / "units/XSL0111/XSL0111_unit.bp");
    REQUIRE(launcher.has_value());
    REQUIRE(!launcher->weapons.empty());
    const rm::sca::Animation* resolved =
        rm::app::loadReloadAnimation(scene, content, *launcher);
    REQUIRE(resolved != nullptr);
    // The Laanse rack's reload is a real clip: nonzero duration, nonzero bones.
    CHECK(resolved->duration > 0.0f);
    CHECK(!resolved->boneNames.empty());
    // A gun with no authored reload draws with none.
    const rm::unitdef::UnitDef plain{};
    CHECK(rm::app::loadReloadAnimation(scene, content, plain) == nullptr);
}
TEST_CASE("registering the Laanse wires its reload clip into the batch", "[recoil]") {
    // `loadReloadAnimation` exists and loads (the case above), but no spawn
    // path ever calls it — unpack and walk ride every batch, the reload clip
    // rides none. `ensureDrawableType` must wire it the way it wires unpack.
    const char* home = std::getenv("HOME");
    const std::filesystem::path root =
        home ? std::filesystem::path{home} / "projects/llm/input/faf" : std::filesystem::path{};
    if (!std::filesystem::is_directory(root / "units/XSL0111")) SKIP("retail corpus unavailable");
    rm::vfs::Vfs content;
    content.mountDirectory(root);
    rm::app::UnitScene scene;
    const auto type = rm::app::ensureDrawableType(scene, content, "/units/XSL0111/XSL0111_unit.bp");
    REQUIRE(type.has_value());
    const std::size_t batch = scene.batchOf(*type);
    REQUIRE(batch != rm::app::UnitScene::kNoBatch);
    // The Laanse names `AnimationReload` on its cannon; the batch must carry it.
    REQUIRE(scene.batches[batch].reloadAnimation != nullptr);
    CHECK(scene.batches[batch].reloadAnimation->duration > 0.0f);
}
TEST_CASE("a --units crowd of Laanses keeps the reload clip", "[recoil]") {
    // The third spawn path: `spawnCommanders` and `ensureDrawableType` both
    // call `loadReloadAnimation`, but the `--units` crowd loop in
    // `resolveUnits` wires unpack and never reload — the Laanse crowd draws
    // with no clip. Same corpus proof as the registering case above.
    const char* home = std::getenv("HOME");
    const std::filesystem::path root =
        home ? std::filesystem::path{home} / "projects/llm/input/faf" : std::filesystem::path{};
    if (!std::filesystem::is_directory(root / "units/XSL0111")) SKIP("retail corpus unavailable");
    rm::vfs::Vfs content;
    content.mountDirectory(root);
    rm::vfs::AssetSearch search;
    rm::HeightField field;
    field.squaresX = 128;
    field.squaresZ = 128;
    field.baseHeight = 0.0f;
    field.heightScale = 1.0f;
    field.raw.assign(field.sampleCount(), std::uint16_t{0});
    const rm::app::UnitOptions request{.modelPath = "/units/XSL0111/XSL0111_unit.bp",
                                       .count = 1};
    rm::app::UnitScene scene = rm::app::resolveUnits(
        std::span<const rm::app::UnitOptions>{&request, 1}, field, {}, false, 0.0f,
        search, content);
    REQUIRE(!scene.batches.empty());
    REQUIRE(scene.batches[0].reloadAnimation != nullptr);
    CHECK(scene.batches[0].reloadAnimation->duration > 0.0f);
}




TEST_CASE("a fired rack stamps its reload clip from the fire tick", "[recoil]") {
    // The stored-but-never-played half of the Laanse slice: `ensureDrawableType`
    // wires `reloadAnimation` into the batch, but no gather path ever stamps
    // it — the clip rides no pose. A fire tick must start the clip's clock on
    // the slot, and gather must stamp the clip's phase, one-shot like deploy.
    rm::HeightField field;
    field.squaresX = 128;
    field.squaresZ = 128;
    field.baseHeight = 0.0f;
    field.heightScale = 1.0f;
    field.raw.assign(field.sampleCount(), std::uint16_t{0});
    rm::app::UnitScene scene;
    scene.armies = rm::sim::freeForAll(2);
    scene.players = rm::sim::onePlayerPerArmy(2, 0);
    scene.economies.assign(2, rm::sim::Economy{});

    rm::unitdef::UnitDef launcher;
    launcher.name = "test_reload_rack";
    launcher.weapons.push_back({.label = "rack"});  // same FX label, different rack
    launcher.weapons.push_back({.label = "rack", .animationReload = "test_reload"});
    launcher.motion = rm::unitdef::MotionType::Land;
    launcher.health = rm::sim::Mag::fromInt(100);
    launcher.categories = {"LAND"};
    scene.definitions.push_back(launcher);
    const rm::UnitTypeIndex type =
        scene.catalog.add(&scene.definitions.back(), rm::app::gAppTickRate);
    scene.setTypeTraits(type, rm::data::moveDefFor(launcher), 1.0f);

    rm::Model model;
    model.family = rm::Family::SupremeCommander;
    model.bones = {rm::ModelBone{.name = "Root", .parent = -1}};
    scene.models.push_back(std::move(model));
    scene.animations.push_back(rm::sca::Animation{
        .name = "test_reload",
        .duration = 2.0f,
        .boneNames = {"Root"},
        .boneParents = {-1},
        .frames = {rm::sca::Frame{.time = 0.0f, .bones = {rm::sca::Key{}}},
                   rm::sca::Frame{.time = 2.0f, .bones = {rm::sca::Key{}}}},
    });
    scene.batches.push_back(rm::UnitBatch{
        .model = &scene.models.back(),
        .reloadAnimation = &scene.animations.back(),
    });
    scene.setBatchForType(type, 0);

    const rm::sim::UnitId first = scene.store.spawn(rm::sim::UnitStore::Spawn{
        .type = type,
        .transform = {.x = rm::sim::fxFromFloat(0.0f), .z = rm::sim::fxFromFloat(0.0f)},
        .motion = rm::app::motionFor(launcher, 0),
        .health = rm::sim::initialHealth(rm::sim::Mag::fromInt(100)),
    });
    // The match half: a WeaponFired inside the tick's own frame starts the
    // clock. Emitting BEFORE the tick dies in `beginFrame`, so tick once to
    // open the frame, emit into it, and tick the SAME tick again — the
    // second `beginFrame` is a no-op and the consumer reads the emit.
    rm::app::PassabilitySet passability{field, false, 0.0f};
    rm::vfs::Vfs content;
    rm::app::MatchRunner runner =
        rm::app::makeMatchRunner(scene, field, passability, content, {}, {});
    runner.scripts.clear();
    (void)rm::app::advanceMatch(runner, 99, 9.9f);
    scene.events.emit(rm::sim::Event{
        .kind = rm::sim::EventKind::WeaponFired,
        .unit = first,
        .army = 0,
        .visualId = "test_reload_rack:rack",
        .visualWeaponIndex = 1,
    });
    (void)rm::app::advanceMatch(runner, 99, 9.9f);
    REQUIRE(scene.rackReloads.contains(first.index));
    CHECK(scene.rackReloads[first.index].tick == 99);
    scene.publish(109);
    scene.publish(109);
    scene.gatherForDrawing(1.0f, nullptr, {}, 0.0f);
    REQUIRE(scene.batches[0].instances.size() == 1);
    // Ten ticks at ten hertz into a two-second reload: half reloaded.
    CHECK(scene.batches[0].instances[0].animationPhase == Approx(0.5f));
}

TEST_CASE("a built unit plays its unfold once from completion", "[recoil]") {
    // The deploy path end to end with a hand-made fold: two frames over two
    // seconds, batch flagged one-shot, deployed ten ticks ago. Gather must
    // stamp half a cycle — and a unit built later starts later, not over.
    rm::HeightField field;
    field.squaresX = 128;
    field.squaresZ = 128;
    field.baseHeight = 0.0f;
    field.heightScale = 1.0f;
    field.raw.assign(field.sampleCount(), std::uint16_t{0});
    rm::app::UnitScene scene;
    scene.armies = rm::sim::freeForAll(2);
    scene.players = rm::sim::onePlayerPerArmy(2, 0);
    scene.economies.assign(2, rm::sim::Economy{});

    rm::unitdef::UnitDef hut;
    hut.name = "test_hut";
    hut.motion = rm::unitdef::MotionType::Land;
    hut.health = rm::sim::Mag::fromInt(100);
    hut.categories = {"LAND"};
    scene.definitions.push_back(hut);
    const rm::UnitTypeIndex type =
        scene.catalog.add(&scene.definitions.back(), rm::app::gAppTickRate);
    scene.setTypeTraits(type, rm::data::moveDefFor(hut), 1.0f);

    rm::Model model;
    model.family = rm::Family::SupremeCommander;
    model.bones = {rm::ModelBone{.name = "Root", .parent = -1}};
    scene.models.push_back(std::move(model));
    scene.animations.push_back(rm::sca::Animation{
        .name = "test_unfold",
        .duration = 2.0f,
        .boneNames = {"Root"},
        .boneParents = {-1},
        .frames = {rm::sca::Frame{.time = 0.0f, .bones = {rm::sca::Key{}}},
                   rm::sca::Frame{.time = 2.0f, .bones = {rm::sca::Key{}}}},
    });
    scene.batches.push_back(rm::UnitBatch{
        .model = &scene.models.back(),
        .unpackAnimation = &scene.animations.back(),
        .unpackOneshot = true,
    });
    scene.setBatchForType(type, 0);

    const rm::sim::UnitId first = scene.store.spawn(rm::sim::UnitStore::Spawn{
        .type = type,
        .transform = {.x = rm::sim::fxFromFloat(0.0f), .z = rm::sim::fxFromFloat(0.0f)},
        .motion = rm::app::motionFor(hut, 0),
        .health = rm::sim::initialHealth(rm::sim::Mag::fromInt(100)),
    });
    scene.deployedTick[first.index] = 100;
    scene.publish(110);
    scene.publish(110);
    scene.gatherForDrawing(1.0f, nullptr, {}, 0.0f);
    REQUIRE(scene.batches[0].instances.size() == 1);
    // Ten ticks at ten hertz into a two-second fold: half unfolded.
    CHECK(scene.batches[0].instances[0].animationPhase == Approx(0.5f));
}
