// One unit rendered correctly: the UEL0303 Titan as the vertical slice for
// turret aim, recoil and walk. Synthetic models prove the machinery; only the
// real blueprint, mesh and clips prove the content resolves onto it — a bone
// renamed in either file silently deletes the feature, which is exactly the
// failure this file exists to catch.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "app/SceneBuild.hpp"
#include "app/Match.hpp"
#include "core/data/MoveDef.hpp"
#include "core/map/HeightField.hpp"
#include "core/model/BuilderAim.hpp"
#include "core/model/Pose.hpp"
#include "core/model/Sca.hpp"
#include "core/model/Scm.hpp"
#include "core/unit/UnitBlueprint.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <numbers>
#include <string>
#include <vector>

using Catch::Approx;

namespace {

[[nodiscard]] std::filesystem::path titanDir() {
    const char* home = std::getenv("HOME");
    return home ? std::filesystem::path{home} / "projects/llm/input/faf/units/UEL0303"
                : std::filesystem::path{};
}

[[nodiscard]] std::filesystem::path unitDir(std::string_view id) {
    const char* home = std::getenv("HOME");
    return home ? std::filesystem::path{home} / "projects/llm/input/faf/units"
                    / std::string{id}
                : std::filesystem::path{};
}

} // namespace

TEST_CASE("an authored LeadTarget = false opts the weapon out", "[slice][turret]") {
    // The Seraphim destroyer's cavitation torpedoes state the flag explicitly —
    // the default is leading, so a false has to SURVIVE the parse to mean anything.
    const auto dir = unitDir("XSS0304");
    if (!std::filesystem::is_directory(dir)) SKIP("retail corpus unavailable");
    const auto def = rm::unitbp::loadFile(dir / "XSS0304_unit.bp");
    REQUIRE(def);
    REQUIRE(std::ranges::any_of(def->weapons, [](const rm::unitdef::Weapon& w) {
        return !w.leadTarget;
    }));
}

TEST_CASE("the Titan's turret resolves from blueprint onto mesh", "[slice][turret]") {
    const auto dir = titanDir();
    if (!std::filesystem::is_directory(dir)) SKIP("retail corpus unavailable");
    const auto def = rm::unitbp::loadFile(dir / "UEL0303_unit.bp");
    REQUIRE(def);
    const auto model = rm::scm::loadFile(dir / "UEL0303_lod0.scm");
    REQUIRE(model.has_value());

    // The first turreted weapon is the twin cannon both barrels serve.
    const auto spec = rm::app::turretSpecFor(*def);
    REQUIRE(spec.has_value());
    const rm::unitdef::Weapon& gun = def->weapons[spec->second];
    CHECK(gun.turreted);
    // `LeadTarget = true` on the authored Heavy Plasma Cannon — the muzzle leads
    // a moving target by its measured step over flight time.
    CHECK(gun.leadTarget);
    CHECK_FALSE(gun.turretYawBone.empty());
    CHECK_FALSE(gun.turretPitchBone.empty());
    CHECK_FALSE(gun.muzzleBone.empty());

    // Every named bone exists in the mesh: a rename on either side would leave
    // the rig empty and the turret frozen, with no error anywhere.
    const rm::app::TurretRig rig = rm::app::resolveTurretRig(*model, &*def);
    CHECK(rig.rig.exists());
    CHECK(rig.weapon == spec->second);

    // The aim chain: yawing the ring must carry the muzzle. Walk the muzzle's
    // ancestors — the pitch bone then the yaw bone must both appear, or the
    // traverse rotates a turret the barrels are not bolted to.
    const auto boneIndex = [&](std::string_view name) {
        for (std::size_t b = 0; b < model->bones.size(); ++b) {
            if (model->bones[b].name == name) return static_cast<int>(b);
        }
        return -1;
    };
    const int yaw = boneIndex(gun.turretYawBone);
    const int pitch = boneIndex(gun.turretPitchBone);
    const int muzzle = boneIndex(gun.muzzleBone);
    REQUIRE(yaw >= 0);
    REQUIRE(pitch >= 0);
    REQUIRE(muzzle >= 0);
    WARN("yaw " << yaw << " pitch " << pitch << " muzzle " << muzzle);
    auto reaches = [&](int from, int ancestor) {
        for (int at = from; at >= 0;
             at = model->bones[static_cast<std::size_t>(at)].parent) {
            if (at == ancestor) return true;
        }
        return false;
    };
    CHECK(reaches(muzzle, pitch));
    CHECK(reaches(muzzle, yaw));
}

TEST_CASE("the Aurora's turret resolves despite a barrel-for-muzzle aim", "[slice][turret]") {
    // UAL0201 warns "no turret bones" at runtime even though its mesh carries
    // Turret/Turret_Barrel/Turret_Muzzle. Its TurretBoneMuzzle is the pitch bone
    // itself — muzzle==pitch must still resolve a working rig.
    const char* home = std::getenv("HOME");
    const auto dir = home ? std::filesystem::path{home} / "projects/llm/input/faf/units/UAL0201"
                          : std::filesystem::path{};
    if (!std::filesystem::is_directory(dir)) SKIP("retail corpus unavailable");
    const auto def = rm::unitbp::loadFile(dir / "UAL0201_unit.bp");
    REQUIRE(def);
    const auto model = rm::scm::loadFile(dir / "UAL0201_LOD0.scm");
    REQUIRE(model.has_value());

    const auto spec = rm::app::turretSpecFor(*def);
    REQUIRE(spec.has_value());
    const rm::unitdef::Weapon& gun = def->weapons[spec->second];
    CHECK(gun.turreted);
    CHECK(gun.turretYawBone == "Turret");
    CHECK(gun.turretPitchBone == "Turret_Barrel");
    CHECK(gun.muzzleBone == "Turret_Barrel");

    const rm::app::TurretRig rig = rm::app::resolveTurretRig(*model, &*def);
    CHECK(rig.rig.exists());
}

TEST_CASE("the Aeon's other land units keep their turret rigs at both LODs", "[slice][turret][lod]") {
    // UAL0101 rides the same hierarchy — Turret ring, Turret_Barrel trunnion,
    // Turret_Muzzle — and its coarse mesh keeps enough of the chain that both
    // LODs must resolve without a "no turret bones" warning.
    const char* home = std::getenv("HOME");
    const auto dir = home ? std::filesystem::path{home} / "projects/llm/input/faf/units/UAL0101"
                          : std::filesystem::path{};
    if (!std::filesystem::is_directory(dir)) SKIP("retail corpus unavailable");
    const auto def = rm::unitbp::loadFile(dir / "UAL0101_unit.bp");
    REQUIRE(def);
    REQUIRE(rm::app::turretSpecFor(*def).has_value());

    const auto fine = rm::scm::loadFile(dir / "UAL0101_LOD0.scm");
    const auto coarse = rm::scm::loadFile(dir / "UAL0101_lod1.scm");
    REQUIRE(fine.has_value());
    REQUIRE(coarse.has_value());
    CHECK(rm::app::resolveTurretRig(*fine, &*def).rig.exists());
    CHECK(rm::app::resolveTurretRig(*coarse, &*def).rig.exists());
}

TEST_CASE("the Aurora's coarse mesh keeps the yaw it has left", "[slice][turret][lod]") {
    // UAL0201_lod1.scm merges Turret_Barrel away but keeps Turret — retail's
    // per-bone rotations would still traverse the ring, so the rig must
    // resolve yaw-only instead of warning "no turret bones" and freezing.
    const char* home = std::getenv("HOME");
    const auto dir = home ? std::filesystem::path{home} / "projects/llm/input/faf/units/UAL0201"
                          : std::filesystem::path{};
    if (!std::filesystem::is_directory(dir)) SKIP("retail corpus unavailable");
    const auto def = rm::unitbp::loadFile(dir / "UAL0201_unit.bp");
    REQUIRE(def);
    const auto coarse = rm::scm::loadFile(dir / "UAL0201_lod1.scm");
    REQUIRE(coarse.has_value());

    const rm::app::TurretRig rig = rm::app::resolveTurretRig(*coarse, &*def);
    REQUIRE(rig.rig.exists());
    CHECK_FALSE(rig.rig.hasMuzzle);

    // The surviving ring is flagged for yaw; nothing claims pitch, and the
    // pitch arc is clamped shut so the solver emits exactly rest for the
    // degree of freedom the mesh no longer has.
    const auto boneIndex = [&](std::string_view name) {
        for (std::size_t b = 0; b < coarse->bones.size(); ++b) {
            if (coarse->bones[b].name == name) return static_cast<int>(b);
        }
        return -1;
    };
    const int yaw = boneIndex("Turret");
    REQUIRE(yaw >= 0);
    REQUIRE(rig.rig.boneFlags.size() == coarse->bones.size());
    CHECK((rig.rig.boneFlags[static_cast<std::size_t>(yaw)] & rm::kTurretYawBone) != 0U);
    for (std::uint32_t flags : rig.rig.boneFlags) {
        CHECK((flags & rm::kTurretPitchBone) == 0U);
    }
    CHECK(rig.rig.pitchMin == 0.0f);
    CHECK(rig.rig.pitchMax == 0.0f);
    const rm::BuilderAimAngles aim = rm::builderAimAt(rig.rig, {{0.0f, 0.0f, 10.0f}});
    CHECK(aim.pitch == 0.0f);
}

TEST_CASE("the Titan's coarse mesh aims without a muzzle", "[slice][turret][lod]") {
    const auto dir = titanDir();
    if (!std::filesystem::is_directory(dir)) SKIP("retail corpus unavailable");
    const auto def = rm::unitbp::loadFile(dir / "UEL0303_unit.bp");
    REQUIRE(def);
    const auto coarse = rm::scm::loadFile(dir / "UEL0303_lod1.scm");
    REQUIRE(coarse.has_value());
    // The coarse mesh merges the small bones away: no muzzle, no rack. The
    // ring and trunnion survive, so traverse must too — flashes fall back to
    // the fine offset, which at LOD distance is sub-pixel either way.
    const rm::app::TurretRig rig = rm::app::resolveTurretRig(*coarse, &*def);
    CHECK(rig.rig.exists());
    CHECK_FALSE(rig.rig.hasMuzzle);
    CHECK(rig.recoilFlags.empty());
}

TEST_CASE("LOD holds through zoom jitter without losing or duplicating a selection", "[slice][lod]") {
    rm::app::UnitScene scene;
    scene.batches.resize(2);
    scene.setBatchForType(0, 0);
    scene.lodOfType[0] = {.batch = 1, .cutoffElmos = 100.0f};
    std::array<rm::sim::UnitId, 8> squad;
    for (auto& id : squad) id = scene.store.spawn({});
    scene.publish(0);

    const auto zoom = [&](float distance) {
        const std::array<float, 3> eye{0, distance, 0};
        scene.gatherForDrawing(1.0f, &eye);
        REQUIRE(scene.batches[0].instances.size() + scene.batches[1].instances.size()
                == squad.size());
        for (const auto id : squad) {
            const auto drawn = scene.drawnAt(id);
            REQUIRE(drawn);
            CHECK(scene.unitDrawnAt(drawn->batch, drawn->instance) == id);
        }
    };
    zoom(80);
    zoom(101);
    CHECK(scene.batches[1].instances.empty());
    zoom(108);
    CHECK_FALSE(scene.batches[0].instances.empty());
    CHECK_FALSE(scene.batches[1].instances.empty());
    zoom(130);
    zoom(99);
    CHECK(scene.batches[0].instances.empty());

    const auto old = squad.front();
    scene.store.kill(old);
    squad.front() = scene.store.spawn({});
    REQUIRE(squad.front().index == old.index);
    scene.publish(1);
    zoom(99);
    CHECK_FALSE(scene.drawnAt(old));
    CHECK(scene.drawnAt(squad.front())->batch == 0);
    CHECK(scene.drawnAt(squad.back())->batch == 1);
    zoom(80);
    CHECK(scene.batches[1].instances.empty());
}

TEST_CASE("walking, deployment and reload keep their clocks across a mesh switch", "[slice][lod]") {
    const auto dir = titanDir();
    if (!std::filesystem::is_directory(dir) || !std::filesystem::is_directory(unitDir("UEB2108"))
        || !std::filesystem::is_directory(unitDir("XSL0111"))) SKIP("retail corpus unavailable");
    rm::vfs::Vfs content;
    content.mountDirectory(dir.parent_path().parent_path());
    rm::app::UnitScene scene;
    const auto spawn = [&](const std::string& id) {
        const auto type = rm::app::ensureDrawableType(
            scene, content, "/units/" + id + "/" + id + "_unit.bp");
        REQUIRE(type);
        return scene.store.spawn({.type = *type,
                                   .motion = rm::app::motionFor(*scene.catalog.def(*type), 0)});
    };
    const auto titan = spawn("UEL0303");
    const auto deploy = spawn("UEB2108");
    const auto launcher = spawn("XSL0111");
    scene.rackReloads[launcher.index] = {.tick = 0, .seconds = 2.0f};
    scene.publish(0);
    scene.store.motion()[titan.index].distanceTravelledElmos = rm::sim::Fx::fromInt(2);
    scene.publish(1);

    const auto phase = [&](rm::sim::UnitId id) {
        const auto where = scene.drawnAt(id);
        REQUIRE(where);
        return scene.batches[where->batch].instances[where->instance].animationPhase;
    };
    scene.gatherForDrawing(0.5f);
    const float walking = phase(titan);
    const float opening = phase(deploy);
    const float reloading = phase(launcher);
    REQUIRE(walking > 0.0f);
    REQUIRE(opening > 0.0f);
    REQUIRE(reloading > 0.0f);

    const std::array<float, 3> farEye{0, 1000, 0};
    scene.gatherForDrawing(0.5f, &farEye);
    // The Laanse loses its missile and even renames the turret. Its
    // simplified mesh cannot play the reload; don't switch to a frozen rack.
    REQUIRE(scene.drawnAt(launcher));
    CHECK(scene.drawnAt(launcher)->batch == scene.batchOf(scene.store.typeAt(launcher.index)));

    for (const auto id : {titan, deploy}) {
        const auto type = scene.store.typeAt(id.index);
        const auto& fine = scene.batches[scene.batchOf(type)];
        const auto where = scene.drawnAt(id);
        REQUIRE(where);
        REQUIRE(where->batch != scene.batchOf(type));
        const auto& coarse = scene.batches[where->batch];
        REQUIRE(coarse.model->triangleCount() < fine.model->triangleCount());
        if (id == titan) {
            REQUIRE(coarse.animationDrivenByInstance);
            CHECK(coarse.walkPhase(1.0f, 1.0f) == Approx(fine.walkPhase(1.0f, 1.0f)));
        } else {
            REQUIRE(coarse.unpackOneshot);
        }
        // Compare the actual transform driving each surviving part. Shoulders
        // were merged out on the Titan; the two doors swap indices on UEB2108.
        const auto sample = [&](const rm::UnitBatch& batch) {
            const auto* clip = id == titan ? batch.animation : batch.unpackAnimation;
            REQUIRE(clip);
            const auto map = rm::mapBonesToAnimation(*batch.model, *clip);
            return rm::poseAt(*batch.model, *clip, map, phase(id) * clip->duration);
        };
        const auto expected = sample(fine);
        const auto actual = sample(coarse);
        const auto raw = rm::scm::loadFile(id == titan ? dir / "UEL0303_lod1.scm"
                                                      : unitDir("UEB2108") / "UEB2108_lod1.scm");
        REQUIRE(raw);
        REQUIRE(raw->vertices.size() == coarse.model->vertices.size());
        for (std::size_t joint = 1; joint < raw->bones.size(); ++joint) {
            const auto vertex = std::ranges::find(raw->vertices, joint, &rm::ModelVertex::boneIndex);
            if (vertex == raw->vertices.end()) continue;
            const auto index = static_cast<std::size_t>(vertex - raw->vertices.begin());
            const auto bone = coarse.model->vertices[index].boneIndex;
            const auto match = std::ranges::find(fine.model->bones, raw->bones[joint].name,
                                                 &rm::ModelBone::name);
            REQUIRE(match != fine.model->bones.end());
            const auto fineBone = static_cast<std::size_t>(match - fine.model->bones.begin());
            REQUIRE(bone < actual.size());
            CHECK(actual[bone].rotation == expected[fineBone].rotation);
            CHECK(actual[bone].translation == expected[fineBone].translation);
        }
    }
    CHECK(phase(titan) == Approx(walking));
    CHECK(phase(deploy) == Approx(opening));
    CHECK(phase(launcher) == Approx(reloading));
    scene.gatherForDrawing(1.0f, &farEye);
    CHECK(phase(titan) == Approx(2 * walking));
    scene.gatherForDrawing(1.0f);
    CHECK(phase(titan) == Approx(2 * walking));
}

TEST_CASE("the Titan's recoil resolves with authored travel", "[slice][recoil]") {
    const auto dir = titanDir();
    if (!std::filesystem::is_directory(dir)) SKIP("retail corpus unavailable");
    const auto def = rm::unitbp::loadFile(dir / "UEL0303_unit.bp");
    REQUIRE(def);
    const auto spec = rm::app::turretSpecFor(*def);
    REQUIRE(spec.has_value());
    const rm::unitdef::Weapon& gun = def->weapons[spec->second];
    CHECK(gun.recoilBone == "Barrel_R");
    CHECK(gun.recoilDistanceMesh == Catch::Approx(-0.2f).margin(1e-4));
    const auto model = rm::scm::loadFile(dir / "UEL0303_lod0.scm");
    REQUIRE(model.has_value());
    std::vector<std::string> boneNames;
    for (const auto& bone : model->bones) boneNames.push_back(bone.name);
    INFO("bones: " << boneNames.size());
    CHECK(std::ranges::find(boneNames, std::string{"Barrel_R"}) != boneNames.end());
    const rm::app::TurretRig rig = rm::app::resolveTurretRig(*model, &*def);
    REQUIRE_FALSE(rig.recoilFlags.empty());
    REQUIRE(rig.recoilFlags.size() == model->bones.size());
    // RackRecoilDistance -0.2 mesh units, SIGNED and converted once at resolve:
    // negative slides backwards along the barrel, as the corpus authors it.
    CHECK(rig.recoilDistanceElmos
          == Approx(-0.2f * def->meshToElmos).margin(1e-4));
    CHECK(rig.recoilReturnPerTick > 0.0f);
}

TEST_CASE("the Titan's walk clip drives its legs", "[slice][walk]") {
    const auto dir = titanDir();
    if (!std::filesystem::is_directory(dir)) SKIP("retail corpus unavailable");
    const auto model = rm::scm::loadFile(dir / "UEL0303_lod0.scm");
    REQUIRE(model.has_value());
    const auto walk = rm::sca::loadFile(dir / "UEL0303_Awalk.sca");
    REQUIRE(walk.has_value());
    CHECK(walk->duration > 0.0f);

    const std::vector<int> mapping = rm::mapBonesToAnimation(*model, *walk);
    REQUIRE(mapping.size() == model->bones.size());
    std::size_t driven = 0;
    for (const int bone : mapping) driven += (bone >= 0) ? 1 : 0;
    CHECK(driven > 0);

    // The cycle moves something: two poses a quarter-cycle apart differ.
    const auto a = rm::poseAt(*model, *walk, mapping, 0.0f);
    const auto b = rm::poseAt(*model, *walk, mapping, walk->duration * 0.25f);
    REQUIRE(a.size() == b.size());
    float travel = 0.0f;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const float dx = a[i].translation[0] - b[i].translation[0];
        const float dy = a[i].translation[1] - b[i].translation[1];
        const float dz = a[i].translation[2] - b[i].translation[2];
        travel = std::max(travel, std::sqrt(dx * dx + dy * dy + dz * dz));
    }
    CHECK(travel > 0.0f);
}

TEST_CASE("walk discovery finds the Titan's cycle by mesh convention", "[slice][walk]") {
    const char* home = std::getenv("HOME");
    const std::filesystem::path root =
        home ? std::filesystem::path{home} / "projects/llm/input/faf" : std::filesystem::path{};
    if (!std::filesystem::is_directory(root / "units/UEL0303")) SKIP("retail corpus unavailable");
    rm::vfs::Vfs content;
    content.mountDirectory(root);
    rm::app::UnitScene scene;
    scene.armies = rm::sim::freeForAll(2);
    const auto titanDef = rm::unitbp::loadFile(root / "units/UEL0303/UEL0303_unit.bp");
    REQUIRE(titanDef.has_value());
    const rm::sca::Animation* walk = rm::app::loadWalkAnimation(
        scene, content, *titanDef, "/units/UEL0303/UEL0303_lod0.scm");
    REQUIRE(walk != nullptr);
    CHECK(walk->duration > 0.0f);
    // A factory's directory holds an upgrade clip but no walk: statics keep
    // the rest pose, and discovery must say so rather than animating one.
    const rm::unitdef::UnitDef factory{};
    CHECK(rm::app::loadWalkAnimation(scene, content, factory,
                                     "/units/UEB0101/UEB0101_LOD0.scm")
          == nullptr);
}

TEST_CASE("the Titan aims, kicks and strides in a live tick", "[slice][behavior]") {
    const auto dir = titanDir();
    if (!std::filesystem::is_directory(dir)) SKIP("retail corpus unavailable");
    const auto def = rm::unitbp::loadFile(dir / "UEL0303_unit.bp");
    REQUIRE(def);
    const auto model = rm::scm::loadFile(dir / "UEL0303_lod0.scm");
    REQUIRE(model.has_value());
    const auto walk = rm::sca::loadFile(dir / "UEL0303_Awalk.sca");
    REQUIRE(walk.has_value());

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
    scene.economies[0].stored = {.mass = rm::sim::Mag::fromInt(100000),
                                 .energy = rm::sim::Mag::fromInt(100000)};
    scene.definitions.push_back(*def);
    const rm::UnitTypeIndex type =
        scene.catalog.add(&scene.definitions.back(), rm::app::gAppTickRate);
    scene.setTypeTraits(type, rm::data::moveDefFor(*def), def->meshToElmos);
    scene.models.push_back(*model);
    scene.animations.push_back(*walk);
    const rm::app::TurretRig rig = rm::app::resolveTurretRig(scene.models.back(), &*def);
    REQUIRE(rig.rig.exists());
    scene.batches.push_back(rm::UnitBatch{
        .model = &scene.models.back(),
        .animation = &scene.animations.back(),
        .turretAim = rig.rig,
        .turretWeapon = rig.weapon,
        .recoilFlags = rig.recoilFlags,
        .recoilDistanceElmos = rig.recoilDistanceElmos,
        .recoilReturnPerTick = rig.recoilReturnPerTick,
        .animationDrivenByInstance = true,
    });
    scene.setBatchForType(type, 0);
    // Mirror resolveMuzzleBones: the Muzzle_R rest offset in elmos, on the
    // catalog copy the scene actually reads — and the dual arm's Muzzle_L too,
    // or the mount publishes without its second barrel.
    {
        auto& live = scene.definitions.back();
        const auto& gun = live.weapons[rig.weapon];
        for (const auto& bone : model->bones) {
            if (bone.name == gun.muzzleBone) {
                live.weapons[rig.weapon].visualMuzzleOffset = std::array<float, 3>{
                    bone.globalOffset[0] * def->meshToElmos,
                    bone.globalOffset[1] * def->meshToElmos,
                    bone.globalOffset[2] * def->meshToElmos};
            }
            if (bone.name == gun.turretDualMuzzleBone) {
                live.weapons[rig.weapon].visualMuzzle2Offset = std::array<float, 3>{
                    bone.globalOffset[0] * def->meshToElmos,
                    bone.globalOffset[1] * def->meshToElmos,
                    bone.globalOffset[2] * def->meshToElmos};
            }
        }
        REQUIRE(live.weapons[rig.weapon].visualMuzzleOffset.has_value());
    }
    // The sim's mount: no publish, no slew — the pose below is authored by
    // `fireWeapons` now, not by a presentation-side applier.
    rm::app::publishTurretMount(scene, type, def->meshToElmos);
    REQUIRE(scene.catalog.turretMount(type).present);

    // Inside the cannon's 20-elmo reach, so the sim fires from the first beats.
    const rm::sim::UnitId shooter = scene.store.spawn(rm::sim::UnitStore::Spawn{
        .type = type,
        .transform = {.x = rm::sim::fxFromFloat(200.0f), .z = rm::sim::fxFromFloat(200.0f)},
        .motion = rm::app::motionFor(*def, 0),
        .health = rm::sim::initialHealth(def->health),
    });
    const rm::sim::UnitId tgt = scene.store.spawn(rm::sim::UnitStore::Spawn{
        .type = type,
        .transform = {.x = rm::sim::fxFromFloat(300.0f), .z = rm::sim::fxFromFloat(200.0f)},
        .motion = rm::app::motionFor(*def, 1),
        .health = rm::sim::initialHealth(def->health),
    });
    (void)tgt;
    rm::app::PassabilitySet passability{field, false, 0.0f};
    rm::vfs::Vfs content;
    rm::app::MatchRunner runner =
        rm::app::makeMatchRunner(scene, field, passability, content, {}, {});
    runner.scripts.clear();
    // Sample the slide every tick: it springs home between shots, so a single
    // end-of-run read races the decay. Any nonzero sample proves the kick.
    bool kicked = false;
    std::vector<std::array<float, 2>> eastBolts;
    std::vector<std::array<float, 3>> eastOrigins;
    INFO("shooter " << shooter.index << ":" << shooter.generation);
    for (int tick = 0; tick < 30; ++tick) {
        (void)rm::app::advanceMatch(runner, tick, 0.0f);
        const auto shown = scene.recoilShown.find(shooter.index);
        kicked = kicked || (shown != scene.recoilShown.end() && shown->second.kicked());
        // Harvest while flying: fast bolts land within ticks, so an end-of-run
        // read finds nothing. Velocities never change in flight (flat direct
        for (const rm::sim::Projectile& shot : scene.projectiles) {
            if (shot.firedBy == shooter && eastBolts.size() < 5) {
                eastBolts.push_back({rm::sim::fxToFloat(shot.velocity[0]),
                                     rm::sim::fxToFloat(shot.velocity[2])});
                eastOrigins.push_back({rm::sim::fxToFloat(shot.visualOrigin[0]),
                                       rm::sim::fxToFloat(shot.visualOrigin[1]),
                                       rm::sim::fxToFloat(shot.visualOrigin[2])});
            }
        }
        if (tick == 29) {
            INFO("tick29 shots " << scene.projectiles.size() << " harvested "
                                 << eastBolts.size());
        }
    }
    // The gun acquired its target: recoil is presentation of a sim fact.
    CHECK(scene.store.health()[shooter.index].automaticTargets.size() == 1);
    INFO("target hp: " << rm::sim::magToFloat(scene.store.health()[tgt.index].current));
    CHECK(scene.store.health()[tgt.index].current < rm::sim::Mag::fromInt(1200));
    // The shooter's own yaw, by instance: drawSlotOf maps instances to slots.
    // The shooter's own aim state, by instance: drawSlotOf maps instances to slots.
    // Values hoisted out — INFO inside the lambda dies with its scope.
    float gotYaw = 0.0f;
    float gotPitch = 0.0f;
    float gotX = 0.0f;
    float gotZ = 0.0f;
    float gotRotY = 0.0f;
    const auto shooterAim = [&]() {
        scene.publish(29);
        scene.publish(29);
        scene.gatherForDrawing(1.0f, nullptr, {}, 0.0f);
        REQUIRE(scene.batches[0].instances.size() == 2);
        for (std::size_t i = 0; i < scene.batches[0].instances.size(); ++i) {
            if (scene.unitDrawnAt(0, i) == shooter) {
                const auto& in = scene.batches[0].instances[i];
                gotYaw = in.turretYaw;
                gotPitch = in.turretPitch;
                gotX = in.position[0];
                gotZ = in.position[2];
                gotRotY = in.rotationY;
                return;
            }
        }
        FAIL("shooter has no drawn instance");
    };
    // Facing +Z with the target 100 elmos up +X: the turret shows ~+90 degrees,
    shooterAim();
    const float yawEast = gotYaw;
    CHECK(std::abs(yawEast) == Catch::Approx(1.5708f).margin(0.2f));
    // Bolts fly where the east-aimed barrel points: while the target holds
    // +X, in-flight shots are all east-aimed too, so any of the shooter's
    // shots aligns with the muzzle direction in the traverse plane. Elevation
    // is out of scope — the muzzle sits above the centre.
    {
        const std::string ekey = def->name + ":" + def->weapons[rig.weapon].label;
        const auto emuzzle = scene.weaponMuzzle(shooter, ekey);
        REQUIRE(emuzzle.has_value());
        // The barrel axis, not tip-minus-centre: the arm's lateral offset is
        // not aim, and at Titan scale it skews the direction by ~18 degrees.
        // Posed trunnion through the same public hierarchy the muzzle uses —
        // with the SIM's own slew angles, which are what weaponMuzzle reads.
        const auto& ownMotion = scene.store.motion()[shooter.index];
        const rm::BuilderAimAngles simAim{
            .yaw = rm::sim::radiansFromBrad(ownMotion.turretYaw),
            .pitch = rm::sim::radiansFromBrad(ownMotion.turretPitch)};
        auto truModel = rm::applyBuilderAim(
            rig.rig.pitchPivot,
            rm::kTurretYawBone | rm::kTurretPitchBone, rig.rig, simAim);
        const auto& walkTrack = scene.batches[0].turretWalk;
        REQUIRE_FALSE(walkTrack.empty());
        const auto hip = rm::walkOffsetAt(walkTrack, 0.0f);
        for (std::size_t axis = 0; axis < 3; ++axis) truModel[axis] += hip[axis];
        const auto& ehull = scene.store.transforms()[shooter.index];
        constexpr float radiansPerBrad = 6.283185307179586f / 65536;
        const rm::InstancePlacement at{
            .position = {rm::sim::fxToFloat(ehull.x), rm::sim::fxToFloat(ehull.y),
                         rm::sim::fxToFloat(ehull.z)},
            .rotationX = static_cast<float>(ehull.pitch) * radiansPerBrad,
            .rotationY = static_cast<float>(ehull.heading) * radiansPerBrad,
            .rotationZ = static_cast<float>(ehull.roll) * radiansPerBrad,
            .scale = def->meshToElmos,
        };
        const std::array<float, 3> truWorld = rm::boneWorldPosition(
            {.translation = truModel}, at);
        const std::array<float, 2> edir{(*emuzzle)[0] - truWorld[0],
                                        (*emuzzle)[2] - truWorld[2]};
        const float edirLen =
            std::sqrt(edir[0] * edir[0] + edir[1] * edir[1]);
        REQUIRE(edirLen > 0.0f);
        bool ealigned = false;
        for (const std::array<float, 2>& ebolt : eastBolts) {
            const float eboltLen =
                std::sqrt(ebolt[0] * ebolt[0] + ebolt[1] * ebolt[1]);
            if (eboltLen <= 0.0f) {
                continue;
            }
            const float cosAngle =
                (edir[0] * ebolt[0] + edir[1] * ebolt[1]) / edirLen / eboltLen;
            ealigned = ealigned || cosAngle > 0.995f;
        }
        CHECK(ealigned);
        // And the barrel aims at the thing being shot, not just along the
        // bolts: angle between the barrel axis (3D this time — pitch aims the
        // muzzle at the target's feet, which is what the transform names) and
        // the muzzle-to-target line.
        const auto& etgt = scene.store.transforms()[tgt.index];
        const std::array<float, 3> toTarget{
            rm::sim::fxToFloat(etgt.x) - (*emuzzle)[0],
            rm::sim::fxToFloat(etgt.y) - (*emuzzle)[1],
            rm::sim::fxToFloat(etgt.z) - (*emuzzle)[2]};
        const std::array<float, 3> axis{
            (*emuzzle)[0] - truWorld[0], (*emuzzle)[1] - truWorld[1],
            (*emuzzle)[2] - truWorld[2]};
        const float axisLen = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1]
                                        + axis[2] * axis[2]);
        const float tgtLen =
            std::sqrt(toTarget[0] * toTarget[0] + toTarget[1] * toTarget[1]
                      + toTarget[2] * toTarget[2]);
        REQUIRE(axisLen > 0.0f);
        REQUIRE(tgtLen > 0.0f);
        const float cosTarget =
            (axis[0] * toTarget[0] + axis[1] * toTarget[1] + axis[2] * toTarget[2])
            / axisLen / tgtLen;
        CHECK(cosTarget > 0.995f);

        // Hold both aimed arms and the kick fixed while the legs advance half
        // a key. The muzzle follows the moving torso pivot, not the authored
        // arm swing, and yaw must not rotate the displacement a second time.
        const auto ring = std::ranges::find_if(rig.rig.boneFlags, [](std::uint32_t flags) {
            return (flags & rm::kTurretYawBone) != 0;
        });
        REQUIRE(ring != rig.rig.boneFlags.end());
        const auto index = static_cast<std::size_t>(ring - rig.rig.boneFlags.begin());
        const auto mapping = rm::mapBonesToAnimation(*model, *walk);
        const auto mount = [&](float time) {
            const auto pose = rm::poseAt(*model, *walk, mapping, time);
            auto pivot = rm::rotateByQuaternion(pose[index].rotation, rig.rig.yawPivot);
            for (std::size_t i = 0; i < 3; ++i) pivot[i] += pose[index].translation[i];
            return pivot;
        };
        const auto first = mount(0.0f);
        const auto next = mount(walk->frames[1].time);
        const float halfKey = 0.5f / static_cast<float>(walk->frames.size() - 1);
        for (int barrel : {0, 1}) {
            rm::UnitInstance frame{};
            frame.turretYaw = 1.25f;
            frame.turretPitch = -0.3f;
            frame.turretPitch2 = 0.2f;
            frame.recoil = 0.6f;
            const auto a = scene.weaponMuzzle(shooter, ekey, barrel, &frame);
            frame.animationPhase = halfKey;
            const auto b = scene.weaponMuzzle(shooter, ekey, barrel, &frame);
            REQUIRE(a);
            REQUIRE(b);
            for (std::size_t i = 0; i < 3; ++i)
                CHECK((*b)[i] - (*a)[i] ==
                      Approx((next[i] - first[i]) * def->meshToElmos * 0.5f).margin(1e-4f));
        }
        // Sampled shots were launched FROM a posed muzzle — `visualOrigin` is
        // a barrel tip, not hull centre. Two manipulators alternate, so either
        // muzzle answers.
        const auto emuzzle2 = scene.weaponMuzzle(shooter, ekey, 1);
        REQUIRE(emuzzle2.has_value());
        bool sawEastShot = false;
        for (const std::array<float, 3>& origin : eastOrigins) {
            sawEastShot = true;
            // The sampled origin is the muzzle AT FIRE TIME. Retaining it lets
            // this test prove the fire origin even when a stricter aim gate
            // delays the shot until its short flight has already ended.
            const auto matches = [&](const std::array<float, 3>& m) {
                return std::abs(origin[0] - m[0]) < 3.0f
                       && std::abs(origin[2] - m[2]) < 3.0f;
            };
            const bool fromAPosedMuzzle =
                matches(*emuzzle) || matches(*emuzzle2);
            CHECK(fromAPosedMuzzle);
        }
        CHECK(sawEastShot);
    }
    // The same target stepped across to -X, made unkillable first so the
    // traverse is the only story — and given its ticks: the ring slews at the
    // authored 150 degrees a second, so 180 degrees is ~12 ticks of sim, not
    // the frame-rate snap the old presentation applier delivered.
    scene.store.health()[tgt.index].current = rm::sim::Mag::fromInt(1000000);
    scene.store.health()[tgt.index].maximum = rm::sim::Mag::fromInt(1000000);
    scene.store.transforms()[tgt.index].x = rm::sim::fxFromFloat(100.0f);
    std::vector<std::array<float, 3>> westOrigins;
    for (int tick = 30; tick < 75; ++tick) {
        (void)rm::app::advanceMatch(runner, tick, 0.0f);
        for (const rm::sim::Projectile& shot : scene.projectiles) {
            if (shot.firedBy == shooter && westOrigins.size() < 5) {
                westOrigins.push_back({rm::sim::fxToFloat(shot.visualOrigin[0]),
                                       rm::sim::fxToFloat(shot.visualOrigin[1]),
                                       rm::sim::fxToFloat(shot.visualOrigin[2])});
            }
        }
    }
    shooterAim();
    const float yawWest = gotYaw;
    // A brad is circular: aimed at -X the yaw reads back as +270 degrees, so
    // compare the wrapped delta — a half turn traversed, either direction.
    const float traversed =
        std::abs(std::remainder(yawEast - yawWest,
                                2.0f * std::numbers::pi_v<float>));
    CHECK(traversed == Catch::Approx(3.14159f).margin(0.1f));

    // The barrel tip follows the traverse: aimed west, the muzzle rides out
    // -X on the target's line instead of sitting at the heading-rotated rest
    // pose forward of the hull.
    const std::string key = def->name + ":" + def->weapons[rig.weapon].label;
    const auto muzzle = scene.weaponMuzzle(shooter, key);
    REQUIRE(muzzle.has_value());
    INFO("muzzle at (" << (*muzzle)[0] << "," << (*muzzle)[1] << "," << (*muzzle)[2]
                       << ")");
    // The stationary unit holds the first walk key. Measure the traverse
    // relative to the moving ring, not the simulation's unanimated origin.
    const auto sway = rm::boneWorldPosition(
        {.translation = rm::walkOffsetAt(scene.batches[0].turretWalk, 0.0f)},
        {.rotationY = gotRotY, .scale = def->meshToElmos});
    CHECK((*muzzle)[0] - sway[0] < 198.0f);
    CHECK(std::abs((*muzzle)[2] - sway[2] - 200.0f) < 5.0f);
    const auto& projectile = def->weapons[rig.weapon].projectileId;
    CHECK(scene.trailOrigin(shooter, projectile) == muzzle);
    const auto muzzle2 = scene.weaponMuzzle(shooter, key, 1);
    REQUIRE(muzzle2.has_value());
    CHECK(scene.trailOrigin(shooter, projectile, static_cast<int>(rig.weapon), 1) == muzzle2);
    bool sawMuzzleShot = false;
    for (const std::array<float, 3>& origin : westOrigins) {
        sawMuzzleShot = true;
        // Same sampled-origin assertion as the east block: it is the muzzle
        // at fire time, retained after the fast projectile has impacted.
        const auto matches = [&](const std::array<float, 3>& m) {
            return std::abs(origin[0] + sway[0] - m[0]) < 3.0f
                   && std::abs(origin[2] + sway[2] - m[2]) < 3.0f;
        };
        const bool fromAPosedMuzzle = matches(*muzzle) || matches(*muzzle2);
        CHECK(fromAPosedMuzzle);
    }
    CHECK(sawMuzzleShot);
    // March orders: ground covered becomes walk phase.
    REQUIRE(rm::app::issueMove(scene, shooter, 0, 75, rm::sim::fxFromFloat(400.0f),
                               rm::sim::fxFromFloat(200.0f)));
    for (int tick = 75; tick < 105; ++tick) {
        (void)rm::app::advanceMatch(runner, tick, 0.0f);
    }
    scene.publish(64);
    scene.publish(64);
    scene.gatherForDrawing(1.0f, nullptr, {}, 0.0f);
    bool striding = false;
    for (const rm::UnitInstance& instance : scene.batches[0].instances) {
        striding = striding || std::abs(instance.animationPhase) > 1e-6f;
    }
    CHECK(striding);
}

TEST_CASE("the Titan's turret tracks a moving enemy", "[slice][tracking]") {
    // Hold-fire by HP: the target is unkillable, so nothing dies, nothing
    // stops firing solutions from existing — the only thing observed is the
    // ring following the march. Yaw deltas must match bearing deltas; the
    // barrel's rest skew cancels out of every difference.
    const auto dir = titanDir();
    if (!std::filesystem::is_directory(dir)) SKIP("retail corpus unavailable");
    const auto def = rm::unitbp::loadFile(dir / "UEL0303_unit.bp");
    REQUIRE(def);
    const auto model = rm::scm::loadFile(dir / "UEL0303_lod0.scm");
    REQUIRE(model.has_value());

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
    scene.economies[0].stored = {.mass = rm::sim::Mag::fromInt(100000),
                                 .energy = rm::sim::Mag::fromInt(100000)};
    scene.definitions.push_back(*def);
    const rm::UnitTypeIndex type =
        scene.catalog.add(&scene.definitions.back(), rm::app::gAppTickRate);
    scene.setTypeTraits(type, rm::data::moveDefFor(*def), def->meshToElmos);
    scene.models.push_back(*model);
    const rm::app::TurretRig rig = rm::app::resolveTurretRig(scene.models.back(), &*def);
    REQUIRE(rig.rig.exists());
    scene.batches.push_back(rm::UnitBatch{
        .model = &scene.models.back(),
        .turretAim = rig.rig,
        .turretWeapon = rig.weapon,
        .recoilFlags = rig.recoilFlags,
        .recoilDistanceElmos = rig.recoilDistanceElmos,
        .recoilReturnPerTick = rig.recoilReturnPerTick,
    });
    scene.setBatchForType(type, 0);
    {
        auto& live = scene.definitions.back();
        const auto& gun = live.weapons[rig.weapon];
        for (const auto& bone : model->bones) {
            if (bone.name == gun.muzzleBone) {
                live.weapons[rig.weapon].visualMuzzleOffset = std::array<float, 3>{
                    bone.globalOffset[0] * def->meshToElmos,
                    bone.globalOffset[1] * def->meshToElmos,
                    bone.globalOffset[2] * def->meshToElmos};
            }
            if (bone.name == gun.turretDualMuzzleBone) {
                live.weapons[rig.weapon].visualMuzzle2Offset = std::array<float, 3>{
                    bone.globalOffset[0] * def->meshToElmos,
                    bone.globalOffset[1] * def->meshToElmos,
                    bone.globalOffset[2] * def->meshToElmos};
            }
        }
        REQUIRE(live.weapons[rig.weapon].visualMuzzleOffset.has_value());
    }
    rm::app::publishTurretMount(scene, type, def->meshToElmos);
    REQUIRE(scene.catalog.turretMount(type).present);

    const rm::sim::UnitId watcher = scene.store.spawn(rm::sim::UnitStore::Spawn{
        .type = type,
        .transform = {.x = rm::sim::fxFromFloat(200.0f), .z = rm::sim::fxFromFloat(200.0f)},
        .motion = rm::app::motionFor(*def, 0),
        .health = rm::sim::initialHealth(def->health),
    });
    const rm::sim::UnitId marcher = scene.store.spawn(rm::sim::UnitStore::Spawn{
        .type = type,
        .transform = {.x = rm::sim::fxFromFloat(300.0f), .z = rm::sim::fxFromFloat(100.0f)},
        .motion = rm::app::motionFor(*def, 1),
        .health = rm::sim::initialHealth(def->health),
    });
    // Unkillable and well funded, so the walk is the only story.
    scene.store.health()[marcher.index].current = rm::sim::Mag::fromInt(1000000);
    scene.store.health()[marcher.index].maximum = rm::sim::Mag::fromInt(1000000);
    scene.economies[1].stored = {.mass = rm::sim::Mag::fromInt(100000),
                                 .energy = rm::sim::Mag::fromInt(100000)};
    // North past the watcher, inside the cannon's reach the whole way.
    REQUIRE(rm::app::issueMove(scene, marcher, 1, 0, rm::sim::fxFromFloat(300.0f),
                               rm::sim::fxFromFloat(300.0f)));
    rm::app::PassabilitySet passability{field, false, 0.0f};
    rm::vfs::Vfs content;
    rm::app::MatchRunner runner =
        rm::app::makeMatchRunner(scene, field, passability, content, {}, {});
    runner.scripts.clear();

    float lastYaw = 0.0f;
    float lastBearing = 0.0f;
    bool first = true;
    for (int tick = 0; tick < 40; tick += 10) {
        for (int t = tick; t < tick + 10; ++t) {
            (void)rm::app::advanceMatch(runner, t, 0.0f);
        }
        scene.publish(static_cast<rm::TickIndex>(tick + 10));
        scene.publish(static_cast<rm::TickIndex>(tick + 10));
        scene.gatherForDrawing(1.0f, nullptr, {}, 0.0f);
        float yaw = 0.0f;
        bool found = false;
        for (std::size_t i = 0; i < scene.batches[0].instances.size(); ++i) {
            if (scene.unitDrawnAt(0, i) == watcher) {
                yaw = scene.batches[0].instances[i].turretYaw;
                found = true;
            }
        }
        REQUIRE(found);
        const auto& wt = scene.store.transforms()[watcher.index];
        const auto& mt = scene.store.transforms()[marcher.index];
        const float bearing = std::atan2(rm::sim::fxToFloat(mt.x) - rm::sim::fxToFloat(wt.x),
                                         rm::sim::fxToFloat(mt.z) - rm::sim::fxToFloat(wt.z));
        if (!first) {
            INFO("tick " << tick + 10 << " yaw " << yaw << " bearing " << bearing);
            CHECK((yaw - lastYaw) == Catch::Approx(bearing - lastBearing).margin(0.2f));
        }
        first = false;
        lastYaw = yaw;
        lastBearing = bearing;
    }
}
