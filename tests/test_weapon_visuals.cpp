#include "core/scene/WeaponVisuals.hpp"
#include "core/scene/ProjectileFx.hpp"
#include "core/scene/CombatEffects.hpp"
#include "app/Match.hpp"
#include "core/data/MoveDef.hpp"
#include "core/map/HeightField.hpp"
#include "core/sim/StateHash.hpp"
#include "app/Scene.hpp"
#include "app/SceneBuild.hpp"
#include "app/FafAi.hpp"
#include "support/RetailInstall.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <filesystem>
#include <fstream>
#include <cmath>
#include <algorithm>

static void mountRetailWeaponArchives(rm::vfs::Vfs& content) {
    const auto root = rm::test::retailInstall() / "gamedata";
    if (!std::filesystem::exists(root / "effects.scd")) SKIP("retail effects unavailable");
    // First mount wins: lua.scd's Projectile.lua must precede the mohodata.scd stub.
    // Several campaign units reference environmental prop meshes, not units.scd.
    for (const char* archive : {"effects.scd", "env.scd", "lua.scd", "meshes.scd", "mohodata.scd",
                                "projectiles.scd", "textures.scd", "units.scd"})
        REQUIRE(content.mountArchive(root / archive));
}

TEST_CASE("authored muzzle flashes live in ticks, not seconds", "[corpus][weapon-visuals]") {
    // LifetimeCurve keys are on the content's 10 Hz clock like the Lifetime and
    // Repeattime scalars beside them. Read raw, the Titan's authored 0.1-0.2s
    // glints become 1-2s lamps that hide the turret traverse — the visible bug.
    rm::vfs::Vfs content;
    mountRetailWeaponArchives(content);
    auto visuals = rm::loadWeaponVisuals(content);

    rm::CombatEffectState effects;
    std::vector<rm::Particle> flashes;
    const rm::sim::Event fired{.kind=rm::sim::EventKind::WeaponFired,
        .at2={rm::sim::Fx::fromInt(100),rm::sim::Fx::fromInt(20),{}},
        .visualId="UEL0303:HeavyPlasma01"};
    rm::emitCombatEffects(flashes, std::array{fired}, &visuals, &effects, 0.05f);
    REQUIRE_FALSE(flashes.empty());
    for (const auto& p : flashes)
        CHECK(p.lifetime <= 0.25f);  // authored 1.0-2.0 ticks; seconds would be 10x
}

TEST_CASE("retail weapons resolve distinct textured bolts and beam strips", "[corpus][weapon-visuals]") {
    rm::vfs::Vfs content;
    mountRetailWeaponArchives(content);
    auto visuals = rm::loadWeaponVisuals(content);
    REQUIRE_FALSE(visuals.find("UEL0201:MainGun#FxMuzzleFlash").empty());
    REQUIRE_FALSE(visuals.find("XSL0001:ChronotronCannon#FxMuzzleFlash").empty());
    REQUIRE_FALSE(visuals.find("/projectiles/TDFGauss01/TDFGauss01_proj.bp#FxImpactLand").empty());
    REQUIRE_FALSE(visuals.find("/projectiles/TDFGauss01/TDFGauss01_proj.bp#FxImpactUnit").empty());
    CHECK(visuals.scale("/projectiles/TDFGauss01/TDFGauss01_proj.bp#FxImpactUnderWater") == Catch::Approx(0.25));
    // Projectile.lua adds terrain-specific FX from TerrainTypes.lua AFTER FxImpactLand.
    CHECK(std::ranges::find(visuals.materials,
        "/effects/emitters/tti_dirt02_medium02_01_emit.bp",
        &rm::WeaponMaterial::emitter) != visuals.materials.end());
    rm::CombatEffectState effects;
    std::vector<rm::Particle> flashes;
    const rm::sim::Event fired{.kind=rm::sim::EventKind::WeaponFired,
        .at2={rm::sim::Fx::fromInt(100),rm::sim::Fx::fromInt(20),{}},
        .visualId="UEL0201:MainGun"};
    rm::emitCombatEffects(flashes, std::array{fired}, &visuals, &effects);
    REQUIRE_FALSE(flashes.empty());
    for (const auto& flash : flashes) {
        CHECK(flash.material != UINT32_MAX);
        CHECK(std::ranges::find(visuals.find(fired.visualId+"#FxMuzzleFlash"), flash.material)
            != visuals.find(fired.visualId+"#FxMuzzleFlash").end());
    }
    const rm::sim::Event impact{.kind=rm::sim::EventKind::ProjectileImpact,
        .at={rm::sim::Fx::fromInt(50),{},{}}, .impactType=rm::sim::ImpactType::Terrain,
        .visualId="/projectiles/TDFGauss01/TDFGauss01_proj.bp"};
    rm::CombatEffectState impactEffects;
    std::vector<rm::Particle> hits;
    rm::emitCombatEffects(hits, std::array{impact}, &visuals, &impactEffects);
    REQUIRE_FALSE(hits.empty());
    const auto before = hits.size();
    rm::emitCombatEffects(hits, {}, &visuals, &impactEffects);
    CHECK(hits.size() >= before);
    for (const auto& hit : hits) CHECK(hit.material != UINT32_MAX);
    const auto dirt = visuals.find("terrain:Medium02:3");  // Dirt02 in TerrainTypes.lua.
    REQUIRE(dirt.size() == 1);
    rm::CombatEffectState groundEffects;
    std::vector<rm::Particle> groundHits;
    constexpr int kGridSquares = 16;  // Contains the hit at x=50 elmos (one ogrid=8).
    std::vector<std::uint8_t> codes(kGridSquares * kGridSquares, std::uint8_t{3});
    rm::sim::TerrainTypeGrid ground{codes, kGridSquares, kGridSquares};
    rm::emitCombatEffects(groundHits, std::array{impact}, &visuals, &groundEffects,
        rm::app::gAppTickRate.secondsPerTick(), {}, {},
        [&ground](rm::sim::Fx x, rm::sim::Fx z) { return ground.at(x, z); });
    CHECK(std::ranges::any_of(groundHits,
        [id = dirt.front()](const rm::Particle& p) { return p.material == id; }));
    CHECK(std::ranges::any_of(groundEffects.bursts,
        [id = dirt.front()](const rm::CombatEffectBurst& burst) {
            return burst.material == id && burst.scale == Catch::Approx(0.4f);
        }));
    const auto edge = rm::sim::Fx::fromInt(kGridSquares * rm::kSquareSize);
    ground.setRect({}, {}, edge, edge, std::uint8_t{1});  // Default has no Medium02 dust.
    rm::CombatEffectState changedGround;
    std::vector<rm::Particle> changedHits;
    rm::emitCombatEffects(changedHits, std::array{impact}, &visuals, &changedGround,
        rm::app::gAppTickRate.secondsPerTick(), {}, {},
        [&ground](rm::sim::Fx x, rm::sim::Fx z) { return ground.at(x, z); });
    CHECK(std::ranges::none_of(changedHits,
        [id = dirt.front()](const rm::Particle& p) { return p.material == id; }));
    const auto emitter = [&](std::string_view path) -> const rm::WeaponMaterial& {
        const auto it = std::ranges::find(visuals.materials, path, &rm::WeaponMaterial::emitter);
        REQUIRE(it != visuals.materials.end());
        return *it;
    };
    const auto& disruptor = emitter("/effects/emitters/adisruptor_cannon_munition_01_emit.bp");
    CHECK(disruptor.blend == rm::EffectBlend::Modulate2xInverse);
    CHECK(disruptor.emitRate.sample(0.5f) == Catch::Approx(30));
    CHECK(disruptor.particleLifetime.sample(0.5f) == Catch::Approx(0.2));
    CHECK(disruptor.startSize.sample(0.5f) == Catch::Approx(0.162));
    CHECK(disruptor.endSize.sample(0.5f) == Catch::Approx(0.057));
    std::uint32_t seed = 123;
    const auto particle = rm::makeWeaponParticle(disruptor, 0, 0.5f, {10,20,30}, seed);
    CHECK(particle.lifetime == Catch::Approx(0.2));
    CHECK(particle.size == Catch::Approx(0.162f * 16));
    CHECK(particle.size + particle.growth * particle.lifetime == Catch::Approx(0.057f * 16));
    CHECK(particle.animation[0] == Catch::Approx(1));
    CHECK(particle.velocity == std::array<float,3>{0,0,0});
    CHECK(particle.origin == std::array<float,3>{10,20,30});
    std::vector<rm::Particle> emitted;
    rm::emitWeaponParticles(emitted, disruptor, 0, {0,0,0}, {3,0,0}, 0, 0.1f, 123);
    REQUIRE(emitted.size() == 4);
    CHECK(emitted.front().origin[0] == Catch::Approx(0));
    CHECK(emitted.back().origin[0] == Catch::Approx(3));
    CHECK(emitted.front().age == Catch::Approx(0.1f));
    // Splitting the same interval must preserve emission count and fractional debt.
    std::vector<rm::Particle> split;
    rm::emitWeaponParticles(split, disruptor, 0, {0,0,0}, {1.5f,0,0}, 0, 0.05f, 123);
    rm::emitWeaponParticles(split, disruptor, 0, {1.5f,0,0}, {3,0,0}, 0.05f, 0.1f, 123);
    REQUIRE(split.size() == emitted.size());
    CHECK(split[1].origin[0] == Catch::Approx(emitted[1].origin[0]));
    CHECK(emitter("/effects/emitters/microwave_laser_beam_01_emit.bp").width == Catch::Approx(8.8));
    CHECK(emitter("/effects/emitters/electron_bolter_munition_02_emit.bp").startSize.sample(0.5f) == 0.0F);
    std::fprintf(stderr, "weapon visuals: %zu definitions, %zu materials, %zu unresolved\n",
        visuals.definitions.size(), visuals.materials.size(), visuals.unavailable.size());
    for (const auto& error : visuals.unavailable) INFO(error);
    for (const auto* id : {"TDFGauss01", "ADFDisruptor01", "CDFLaserHeavy01", "SDFOhCannon01"}) {
        const auto key = std::string("/projectiles/") + id + "/" + id + "_proj.bp";
        INFO(key);
        REQUIRE_FALSE(visuals.find(key).empty());
        rm::sim::Projectile shot;
        shot.visualId = key;
        shot.position = {rm::sim::Fx::fromInt(100), rm::sim::Fx::fromInt(10), {}};
        shot.velocity = {rm::sim::Fx::fromInt(8), {}, {}};
        std::vector<rm::Particle> particles;
        rm::appendProjectiles(particles, std::array{shot}, 0.5f, 1.0f, &visuals);
        // Straight strips only: emitters run on the tick path and ribbons over the recorded path.
        const auto straight = static_cast<std::size_t>(std::ranges::count_if(visuals.find(key),
            [&](auto id) { return visuals.materials[id].emitRate.keys.empty()
                                  && !visuals.materials[id].ribbon; }));
        REQUIRE(particles.size() == straight);
        for (const auto& strip : particles) {
            CHECK(strip.origin[0] + strip.length == Catch::Approx(104));
            CHECK(strip.material < visuals.materials.size());
            CHECK(strip.size > 0.0F);
            CHECK(strip.axis[0] == Catch::Approx(1));
        }
        // A PolyTrail resolves as a ribbon with its authored TrailLength, and the gallery's
        // straight preview still draws it.
        const auto ribbon = std::ranges::find_if(visuals.find(key),
            [&](auto id) { return visuals.materials[id].ribbon; });
        if (ribbon != visuals.find(key).end()) {
            CHECK(visuals.materials[*ribbon].length > 0.0F);
            std::vector<rm::Particle> preview;
            rm::appendWeaponVisual(preview, visuals, key, {100, 10, 0}, {108, 10, 0}, 1.0f);
            CHECK(std::ranges::any_of(preview, [&](const auto& p) { return p.material == *ribbon; }));
        }
    }
    CHECK(visuals.find("unknown").empty());

    // Original projectile meshes: `X_lod0.scm` beside `X_proj.bp`, drawn through the unit
    // pipeline pointed along the velocity, with the bolt strip stepping aside.
    {
        rm::app::UnitScene scene;
        scene.weaponVisuals = visuals;
        rm::app::loadProjectileMeshes(scene, content);
        const char* gauss = "/projectiles/TDFGauss01/TDFGauss01_proj.bp";
        REQUIRE(scene.projectileMeshes.contains(rm::foldedVisualKey(gauss)));
        const auto mesh = scene.projectileMeshes.at(rm::foldedVisualKey(gauss));
        CHECK(mesh.scale > 0.0F);
        REQUIRE(mesh.batch < scene.batches.size());
        REQUIRE(scene.batches[mesh.batch].model != nullptr);
        CHECK_FALSE(scene.batches[mesh.batch].model->vertices.empty());
        CHECK(scene.weaponVisuals.hasMesh(gauss));
        // 43 retail projectile blueprints sit beside a lod0 mesh; more resolve through
        // Display.MeshBlueprint, some into archives this test does not mount.
        CHECK(scene.projectileMeshes.size() >= 43);
        // Blueprints naming the same mesh blueprint share one loaded model and batch.
        const auto shell1 = scene.projectileMeshes.find(
            rm::foldedVisualKey("/projectiles/AIFFragmentationSensorShell01/AIFFragmentationSensorShell01_proj.bp"));
        const auto shell2 = scene.projectileMeshes.find(
            rm::foldedVisualKey("/projectiles/AIFFragmentationSensorShell02/AIFFragmentationSensorShell02_proj.bp"));
        REQUIRE(shell1 != scene.projectileMeshes.end());
        REQUIRE(shell2 != scene.projectileMeshes.end());
        CHECK(shell1->second.batch == shell2->second.batch);
        CHECK(shell1->second.batch != mesh.batch);
        // A mesh blueprint's LOD table can name another mesh outright: the shared
        // missile_default_mesh.bp points the Aeon rocket at the Flayer missile's geometry,
        // so both share one batch.
        const auto rocket = scene.projectileMeshes.find(
            rm::foldedVisualKey("/projectiles/ADFRocket01/ADFRocket01_proj.bp"));
        const auto flayer = scene.projectileMeshes.find(
            rm::foldedVisualKey("/projectiles/TAAMissileFlayer01/TAAMissileFlayer01_proj.bp"));
        REQUIRE(rocket != scene.projectileMeshes.end());
        REQUIRE(flayer != scene.projectileMeshes.end());
        CHECK(rocket->second.batch == flayer->second.batch);

        const auto meshFor = [&](const char* id) {
            const auto key = rm::foldedVisualKey(std::string("/projectiles/") + id + "/" + id + "_proj.bp");
            REQUIRE(scene.projectileMeshes.contains(key));
            return scene.projectileMeshes.at(key);
        };
        const auto cluster = meshFor("AANTorpedoCluster01");
        CHECK(cluster.batch == meshFor("AANTorpedoChronoPack01").batch);
        CHECK(cluster.scale == Catch::Approx(0.05f * 8));
        const auto torpedo = visuals.find("/projectiles/AANTorpedoCluster01/AANTorpedoCluster01_proj.bp");
        REQUIRE(torpedo.size() == 1);
        CHECK(visuals.materials[torpedo.front()].emitter == "/effects/emitters/aeon_torpedocluster_polytrail_01_emit.bp");
        CHECK(visuals.materials[torpedo.front()].ribbon);
        for (const auto* id : {"SIFInainoStrategicMissile01", "SIFInainoStrategicMissile02"}) {
            const auto missile = meshFor(id);
            CHECK(missile.batch == meshFor("SIFExperimentalStrategicMissile01").batch);
            CHECK(missile.scale == Catch::Approx(0.015f * 8));
            const auto plume = visuals.find(std::string("/projectiles/") + id + "/" + id + "_proj.bp");
            REQUIRE_FALSE(plume.empty());
            CHECK(visuals.materials[plume.front()].emitter == "/effects/emitters/seraphim_inaino_fxtrails_01_emit.bp");
        }

        rm::sim::Projectile flying;
        flying.visualId = gauss;
        flying.position = {rm::sim::Fx::fromInt(100), rm::sim::Fx::fromInt(10), rm::sim::Fx::fromInt(50)};
        flying.velocity = {rm::sim::Fx::fromInt(10), rm::sim::Fx::fromInt(5), rm::sim::Fx::fromInt(10)};
        scene.projectiles.push_back(flying);
        scene.gatherForDrawing(1.0f);
        REQUIRE(scene.drawScratch.size() > mesh.batch);
        REQUIRE(scene.drawScratch[mesh.batch].size() == 1);
        CHECK(scene.drawSlotOf[mesh.batch].empty()); // no unit slot: picking cannot land on it
        const auto& instance = scene.drawScratch[mesh.batch].front();
        CHECK(instance.position[0] == Catch::Approx(100));
        CHECK(instance.position[2] == Catch::Approx(50));
        CHECK(instance.scale == Catch::Approx(mesh.scale));
        CHECK(instance.rotationY == Catch::Approx(std::atan2(10.0, 10.0)));
        CHECK(instance.rotationX == Catch::Approx(-std::atan2(5.0, std::hypot(10.0, 10.0))));
        // A frame between ticks extrapolates the shot; a delivered shot is not drawn.
        scene.gatherForDrawing(0.5f);
        CHECK(scene.drawScratch[mesh.batch].front().position[0] == Catch::Approx(105));
        scene.projectiles.front().pendingImpact = rm::sim::ImpactType::Terrain;
        scene.gatherForDrawing(1.0f);
        CHECK(scene.drawScratch[mesh.batch].empty());
        std::vector<rm::Particle> strips;
        rm::appendProjectiles(strips, std::array{flying}, 0.0f, 1.0f, &scene.weaponVisuals);
        CHECK(strips.empty());
    }
    rm::sim::Event beam;
    beam.kind = rm::sim::EventKind::BeamFired;
    beam.visualId = "URB2301:MainGun";
    beam.visualDuration = rm::sim::Fx::fromRatio(3, 5);
    beam.at = {rm::sim::Fx::fromInt(100), {}, {}};
    std::vector<rm::Particle> particles;
    rm::CombatEffectState beamEffects;
    rm::emitCombatEffects(particles, std::array{beam}, &visuals, &beamEffects);
    REQUIRE(particles.size() >= visuals.find(beam.visualId).size());
    CHECK_FALSE(beamEffects.bursts.empty()); // Impact emitters may start after the first step.
    for (const auto& drawn : particles) CHECK(drawn.material != UINT32_MAX);
    // The beam itself is live state drawn one tick at a time; the strip spans muzzle to target.
    REQUIRE(beamEffects.beams.size() == 1);
    // 0.6 s authored, one default 0.1 s tick already drawn by this call.
    CHECK(beamEffects.beams.front().remaining == Catch::Approx(0.5).margin(0.0001));
    const auto strip = std::ranges::find_if(particles, [](const auto& p) { return p.length > 0; });
    REQUIRE(strip != particles.end());
    CHECK(strip->length == Catch::Approx(100));
    CHECK(strip->lifetime == Catch::Approx(0.1));
    CHECK(strip->origin[0] == Catch::Approx(0));
    CHECK(strip->material < visuals.materials.size());
    CHECK(visuals.find("urb2301:maingun").size() == visuals.find(beam.visualId).size());

    // A positive BeamLifetime with a projectile weapon, not a CollisionBeam.
    beam.visualId = "URL0001:OverCharge";
    particles.clear();
    beamEffects = {};
    rm::emitCombatEffects(particles, std::array{beam}, &visuals, &beamEffects);
    const auto overcharge = visuals.find(beam.visualId);
    REQUIRE(overcharge.size() == 1);
    CHECK(visuals.materials[overcharge.front()].emitter == "/effects/emitters/default_polytrail_03_emit.bp");
    CHECK(std::ranges::any_of(particles, [&](const auto& p) {
        return p.material == overcharge.front() && p.length == Catch::Approx(100);
    }));
    const auto& trail = emitter("/effects/emitters/cybran_commander_overcharge_fxtrail_01_emit.bp");
    CHECK(std::ranges::any_of(particles, [&](const auto& p) {
        return p.material < visuals.materials.size() && &visuals.materials[p.material] == &trail
            && p.length == 0 && p.origin[0] > 0 && p.origin[0] < 100;
    }));
    const auto hit = visuals.find(beam.visualId + "#FxImpactUnit");
    REQUIRE_FALSE(hit.empty());
    CHECK(visuals.materials[hit.front()].emitter == "/effects/emitters/cybran_commander_overcharge_hit_01_emit.bp");

    const auto plume = visuals.find("/effects/Entities/SIFInainoStrategicMissileEffect01/SIFInainoStrategicMissileEffect01_proj.bp");
    REQUIRE_FALSE(plume.empty());
    CHECK(visuals.materials[plume.front()].emitter.contains("seraphim_inaino_plume_fxtrails"));
    rm::sim::Projectile emp;
    emp.visualId = "/projectiles/CIFEMP01/CIFEMP01_proj.bp";
    particles.clear();
    rm::appendProjectiles(particles, std::array{emp}, 1, 1, &visuals);
    CHECK(particles.empty()); // Scripted DamageArea, not a flying tracer.
    emp.arc = rm::unitdef::BallisticArc::High;
    rm::emitProjectileTrails(particles, std::array{emp}, &visuals);
    CHECK(particles.empty());

    // Replace both retail TGaussCannonPolyTrail entries with one synthetic script override.
    CHECK(visuals.find("/projectiles/TDFGauss01/TDFGauss01_proj.bp").size() == 2);
    const auto overlay = std::filesystem::temp_directory_path() / "rm_weapon_visual_override";
    const auto script = overlay / "projectiles/tdfgauss01/tdfgauss01_script.lua";
    std::filesystem::create_directories(script.parent_path());
    {
        std::ofstream file(script);
        file << "# legacy script comment\n"
                "local Parent = import('/lua/terranprojectiles.lua').TDFGaussCannonProjectile\n"
                "TypeClass = Class(Parent) { PolyTrails = {"
                "'/effects/emitters/microwave_laser_beam_01_emit.bp'} }\n";
    }
    content = rm::vfs::Vfs{};
    content.mountDirectory(overlay);
    mountRetailWeaponArchives(content);
    const auto modified = rm::loadWeaponVisuals(content);
    std::filesystem::remove_all(overlay);
    const auto replacement = modified.find("/projectiles/tdfgauss01/tdfgauss01_proj.bp");
    REQUIRE(replacement.size() == 1);
    CHECK(modified.materials[replacement.front()].emitter ==
          "/effects/emitters/microwave_laser_beam_01_emit.bp");
    CHECK(modified.materials[replacement.front()].width == Catch::Approx(0.55f * 16));
}

TEST_CASE("effect curves interpolate values and random ranges over their cycle", "[weapon-visuals]") {
    rm::EffectCurve curve{.range = 10, .keys = {{2, 10, 2}, {8, 40, 8}}};
    CHECK(curve.sample(0) == Catch::Approx(10));
    CHECK(curve.sample(0.5f) == Catch::Approx(25));
    CHECK(curve.sample(1) == Catch::Approx(40));
    CHECK(curve.sample(0.5f, 1) == Catch::Approx(27.5f));
    CHECK(curve.sample(0.5f, 0) == Catch::Approx(22.5f));
    CHECK(curve.integral(1) == Catch::Approx(25));
    CHECK(rm::EffectCurve{}.sample(0.5f) == 0.0F);
}

TEST_CASE("legacy Lua permits a numeric literal adjacent to then", "[weapon-visuals]") {
    const auto source = rm::ai::rewriteLegacyLua("if count > 0then\n return '0then' -- 0then\nend");
    CHECK(source.find("0 then") != std::string::npos);
    CHECK(source.find("'0then'") != std::string::npos);
    CHECK(source.find("-- 0then") != std::string::npos);
}

TEST_CASE("retail distortion ring retains its refraction and world-plane geometry", "[weapon-visuals][corpus]") {
    const auto root = rm::test::retailInstall() / "gamedata";
    if (!std::filesystem::exists(root / "effects.scd")) SKIP("retail effects unavailable");
    rm::vfs::Vfs content;
    REQUIRE(content.mountArchive(root / "effects.scd"));
    REQUIRE(content.mountArchive(root / "textures.scd"));
    rm::WeaponVisuals visuals;
    const std::array<std::string,1> paths{"/effects/emitters/distortion_ring_01_emit.bp"};
    rm::loadWeaponMaterials(visuals, content, "ring", paths);
    REQUIRE(visuals.materials.size() == 1);
    const auto& material = visuals.materials.front();
    CHECK(material.blend == rm::EffectBlend::Refract);
    CHECK(material.flat);
    CHECK(material.emitterLifetime == Catch::Approx(6));
    std::uint32_t seed = 42;
    const auto particle = rm::makeWeaponParticle(material, 0, 0.5f, {}, seed);
    CHECK(particle.flags == 1);
    CHECK(particle.size == Catch::Approx(32));
}
TEST_CASE("emitter drag reads the authored resistance flag and curve", "[weapon-visuals]") {
    // Retail shape, synthetic bytes: `ParticleResistance = true` with a
    // `ResistanceCurve` of 0.018, as stated by
    // `aeon_being_built_ambient_03_emit.bp` (retail `effects.scd`) — the
    // ambient being-built smoke that drifts rather than coasts. The loader
    // dropped both, so the material reported no drag.
    const auto root = std::filesystem::temp_directory_path() / "rm_resistance_emit";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "effects/emitters");
    std::filesystem::create_directories(root / "textures/particles");
    {
        std::ofstream emit(root / "effects/emitters/drag_emit.bp");
        emit << "EmitterBlueprint {\n"
                "    Texture = [[/textures/particles/drag.dds]],\n"
                "    Blendmode = 3.00,\n"
                "    ParticleResistance = true,\n"
                "    ResistanceCurve = {\n"
                "        XRange = 5.00,\n"
                "        Keys = {\n"
                "            { x=2.500,y=0.018,z=0.000 },\n"
                "        },\n"
                "    },\n"
                "}\n";
    }
    {
        std::ofstream tex(root / "textures/particles/drag.dds", std::ios::binary);
        const char magic[4]{'D', 'D', 'S', ' '};
        tex.write(magic, 4);
        std::vector<std::byte> header(124, std::byte{0});
        auto put = [&](std::size_t at, std::uint32_t v) {
            header[at] = static_cast<std::byte>(v & 0xFFu);
            header[at + 1] = static_cast<std::byte>((v >> 8) & 0xFFu);
            header[at + 2] = static_cast<std::byte>((v >> 16) & 0xFFu);
            header[at + 3] = static_cast<std::byte>((v >> 24) & 0xFFu);
        };
        put(0, 124);
        put(8, 16);
        put(12, 16);
        put(24, 16);
        put(72, 32);
        put(76, 0x00000004u);
        header[80] = std::byte{'D'};
        header[81] = std::byte{'X'};
        header[82] = std::byte{'T'};
        header[83] = std::byte{'1'};
        tex.write(reinterpret_cast<const char*>(header.data()),
                  static_cast<std::streamsize>(header.size()));
        const std::vector<char> payload(128, 0);
        tex.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }
    rm::WeaponVisuals visuals;
    rm::vfs::Vfs content;
    content.mountDirectory(root);
    const std::array<std::string, 1> paths{"/effects/emitters/drag_emit.bp"};
    rm::loadWeaponMaterials(visuals, content, "drag", paths);
    std::filesystem::remove_all(root);
    REQUIRE(visuals.materials.size() == 1);
    const auto& material = visuals.materials.front();
    CHECK(material.resistance);
    CHECK(material.resistanceCurve.sample(0.5f) == Catch::Approx(0.018f));
}
TEST_CASE("drag-flagged particles decay their birth velocity", "[weapon-visuals]") {
    // `shader-metal-port.md §3.2`: retail `particle.fx` routes DragEnabled=1
    // particles down the exponential `e^-kt` branch (literal 2.71828183),
    // where `k` is the emitter-cycle `ResistanceCurve` sample. Parsed
    // `ParticleResistance` currently reaches the material but no particle
    // carries it, so a flagged puff coasts like an unflagged one.
    rm::WeaponMaterial material;
    material.resistance = true;
    material.resistanceCurve.range = 5.0f;
    material.resistanceCurve.keys = {{2.5f, 0.018f, 0.0f}};
    material.particleLifetime.keys = {{0.0f, 1.0f, 0.0f}};
    material.startSize.keys = {{0.0f, 1.0f, 0.0f}};
    material.endSize.keys = {{0.0f, 1.0f, 0.0f}};
    std::uint32_t seed = 7;
    const auto particle = rm::makeWeaponParticle(material, 0, 0.5f, {}, seed);
    CHECK(particle.drag == Catch::Approx(0.018f));
    const auto plain = rm::makeWeaponParticle(rm::WeaponMaterial{}, 0, 0.5f, {}, seed);
    CHECK(plain.drag == Catch::Approx(0.0f));
}
TEST_CASE("aligned emitters face their travel direction", "[weapon-visuals]") {
    // Retail `EmitterBlueprint.AlignRotation` (documented in FAF's
    // `engine/Core/Blueprints/EmitterBlueprint.lua`: "Align the rotation of
    // the particle with direction?"): true on 332 of 2923 shipped emitters
    // (e.g. `watersplash_m.bp`, the `OnlyEmitOnWater` splash whose streaks
    // must run along their flight). The loader drops the key, so an aligned
    // particle keeps whatever `InitialRotationCurve` rolled instead of its
    // heading.
    rm::WeaponMaterial material;
    material.alignRotation = true;
    material.particleLifetime.keys = {{0.0f, 1.0f, 0.0f}};
    material.startSize.keys = {{0.0f, 1.0f, 0.0f}};
    material.endSize.keys = {{0.0f, 1.0f, 0.0f}};
    material.initialRotation.keys = {{0.0f, 0.0f, 0.0f}};
    material.rotationRate.keys = {{0.0f, 0.0f, 0.0f}};
    material.velocity.keys = {{0.0f, 1.0f, 0.0f}};
    material.direction[0].keys = {{0.0f, 1.0f, 0.0f}};
    material.direction[1].keys = {{0.0f, 0.0f, 0.0f}};
    material.direction[2].keys = {{0.0f, 0.0f, 0.0f}};
    std::uint32_t seed = 7;
    const auto particle = rm::makeWeaponParticle(material, 0, 0.5f, {}, seed);
    // Birth velocity runs +X, so the streak faces east: heading `atan2(x, z)`.
    CHECK(particle.rotation == Catch::Approx(1.5707963f).margin(1e-4f));
    const auto plain = rm::makeWeaponParticle(rm::WeaponMaterial{}, 0, 0.5f, {}, seed);
    CHECK(plain.rotation == Catch::Approx(0.0f));
}



TEST_CASE("a launched shot owns its Lua visual identity", "[weapon-visuals]") {
    rm::unitdef::Weapon weapon;
    weapon.projectileId = "/projectiles/tdfgauss01/tdfgauss01_proj.bp";
    const auto shot = rm::sim::launch({}, {rm::sim::Fx::fromInt(100), {}, {}},
        weapon, 0, rm::sim::TickRate{}, rm::sim::Fx::fromInt(1),
        rm::unitdef::flatDamage(weapon.damage));
    weapon.projectileId.clear();
    CHECK(shot.visualId == "/projectiles/tdfgauss01/tdfgauss01_proj.bp");
}

TEST_CASE("muzzle emitters follow their model bone and preserve owner generations", "[weapon-visuals]") {
    rm::app::UnitScene scene;
    rm::unitdef::UnitDef def;
    def.name = "TEST";
    def.weapons.emplace_back();
    def.weapons.back().label = "MainGun";
    def.weapons.back().visualMuzzleOffset = std::array<float,3>{2,3,5};
    const auto type = scene.catalog.add(&def);
    const auto unit = scene.store.spawn({.type=type,
        .transform={.x=rm::sim::Fx::fromInt(100), .z=rm::sim::Fx::fromInt(100), .heading=16384}});
    const auto muzzle = scene.weaponMuzzle(unit,"TEST:MainGun");
    REQUIRE(muzzle);
    CHECK((*muzzle)[0] == Catch::Approx(105));
    CHECK((*muzzle)[1] == Catch::Approx(3));
    CHECK((*muzzle)[2] == Catch::Approx(98));
    scene.combatEffectState.bursts.push_back({.owner=unit,.weapon="TEST:MainGun"});
    scene.store.transforms()[unit.index].x += rm::sim::Fx::fromInt(10);
    scene.updateCombatAttachments();
    CHECK(scene.combatEffectState.bursts.front().position[0] == Catch::Approx(115));
    scene.store.kill(unit);
    const auto replacement = scene.store.spawn({.type=type});
    REQUIRE(replacement.index == unit.index);
    REQUIRE(replacement.generation != unit.generation);
    scene.updateCombatAttachments();
    CHECK(scene.combatEffectState.bursts.empty());
}

TEST_CASE("overlapping flashes stay on the barrels that fired them", "[weapon-visuals]") {
    rm::app::UnitScene scene;
    rm::unitdef::UnitDef def;
    def.name = "Twin";
    auto& weapon = def.weapons.emplace_back();
    weapon.label = "Gun";
    // Symmetric tips two elmos either side of the hull.
    weapon.visualMuzzleOffset = std::array<float,3>{2,0,0};
    weapon.visualMuzzle2Offset = std::array<float,3>{-2,0,0};
    const auto type = scene.catalog.add(&def);
    const auto unit = scene.store.spawn({.type=type});
    rm::sim::UnitCatalog::TurretMountSpec mount;
    mount.dual = true;
    mount.muzzle = *weapon.visualMuzzleOffset;
    mount.muzzle2 = *weapon.visualMuzzle2Offset;
    scene.catalog.setTurretMount(type, mount);
    rm::WeaponVisuals visuals;
    visuals.materials.emplace_back().emitterLifetime = 1.0f;
    visuals.definitions["twin:gun#fxmuzzleflash"] = {0};
    rm::sim::Event shot{.kind=rm::sim::EventKind::WeaponFired, .unit=unit,
        .at2={rm::sim::Fx::fromInt(2), {}, {}}, .visualId="Twin:Gun"};
    std::vector<rm::Particle> particles;
    auto& state = scene.combatEffectState;
    rm::emitCombatEffects(particles, std::array{shot}, &visuals, &state);
    shot.at2[0] = rm::sim::Fx::fromInt(-2);
    shot.visualMuzzleIndex = 1;
    rm::emitCombatEffects(particles, std::array{shot}, &visuals, &state);
    scene.store.transforms()[unit.index].x = rm::sim::Fx::fromInt(10);
    scene.updateCombatAttachments();
    REQUIRE(state.bursts.size() == 2);
    CHECK(state.bursts[0].position[0] == Catch::Approx(12));
    CHECK(state.bursts[1].position[0] == Catch::Approx(8));
}

TEST_CASE("shared weapon labels keep independent beams and trail origins", "[weapon-visuals]") {
    rm::app::UnitScene scene;
    rm::unitdef::UnitDef def;
    def.name = "Twin";
    for (float x : {-2.0f, 2.0f}) {
        auto& gun = def.weapons.emplace_back();
        gun.label = "Laser";
        gun.projectileId = "bolt";
        gun.visualMuzzleOffset = std::array<float,3>{x,0,0};
    }
    const auto type = scene.catalog.add(&def);
    const auto shooter = scene.store.spawn({.type=type});
    const auto target = scene.store.spawn({.type=type, .transform={.z=rm::sim::Fx::fromInt(100)}});
    rm::sim::Event left{.kind=rm::sim::EventKind::BeamFired, .unit=shooter, .instigator=target,
        .visualId="Twin:Laser", .visualWeaponIndex=0, .visualDuration=rm::sim::Fx::fromInt(1)};
    auto right = left;
    right.visualWeaponIndex = 1;
    auto& visuals = scene.weaponVisuals;
    visuals.materials.emplace_back().width = 1;
    visuals.definitions["twin:laser"] = {0};
    auto& state = scene.combatEffectState;
    std::vector<rm::Particle> particles;
    rm::emitCombatEffects(particles, std::array{left, right}, &visuals, &state);
    scene.updateCombatAttachments();
    REQUIRE(state.beams.size() == 2);
    CHECK(state.beams[0].from[0] == Catch::Approx(-2));
    CHECK(state.beams[1].from[0] == Catch::Approx(2));
    const auto tip = scene.trailOrigin(shooter, "bolt", 1);
    REQUIRE(tip);
    CHECK((*tip)[0] == Catch::Approx(2));
}

TEST_CASE("event emitters honour finite, unbounded and explicitly empty definitions", "[weapon-visuals]") {
    rm::WeaponVisuals visuals;
    rm::WeaponMaterial material;
    material.emitterLifetime = 0.2f;
    material.emitRate.keys = {{0,10,0}};
    material.particleLifetime.keys = {{0,1,0}};
    material.startSize.keys = {{0,1,0}};
    material.endSize.keys = {{0,2,0}};
    visuals.materials.push_back(material);
    visuals.definitions["gun#fxmuzzleflash"] = {0};
    visuals.scales["gun#fxmuzzleflash"] = 0.5f;
    const rm::sim::Event event{.kind=rm::sim::EventKind::WeaponFired,.visualId="gun"};
    rm::CombatEffectState state;
    std::vector<rm::Particle> particles;
    rm::emitCombatEffects(particles,std::array{event},&visuals,&state);
    REQUIRE(particles.size() == 1);
    CHECK(particles.front().age == 0.0F);
    CHECK(particles.front().size == Catch::Approx(8));
    for (int i=0; i<3; ++i) rm::emitCombatEffects(particles,{},&visuals,&state);
    CHECK(state.bursts.empty());
    CHECK(particles.size() == 3);

    visuals.materials.front().emitterLifetime = -1;
    rm::emitCombatEffects(particles,std::array{event},&visuals,&state);
    for (int i=0; i<5; ++i) rm::emitCombatEffects(particles,{},&visuals,&state,1);
    CHECK_FALSE(state.bursts.empty());

    state.bursts.clear();
    particles.clear();
    visuals.definitions["gun#fxmuzzleflash"].clear();
    rm::emitCombatEffects(particles,std::array{event},&visuals,&state);
    CHECK(particles.empty());
    CHECK(state.bursts.empty());
}

TEST_CASE("beam strips follow their live endpoints for the authored lifetime", "[weapon-visuals]") {
    // One strip material, no emitter curves: a straight textured beam.
    rm::WeaponVisuals visuals;
    rm::WeaponMaterial material;
    material.width = 2;
    visuals.materials.push_back(material);
    visuals.definitions["laser"] = {0};
    // Authored-empty muzzle and impact lists are intentional silence, not a fallback spark.
    // Definition keys are stored case-folded, as the loader writes them.
    visuals.definitions["laser#fxmuzzleflash"] = {};
    visuals.definitions["laser#fximpactunit"] = {};

    const rm::sim::UnitId shooter{.index = 3, .generation = 1};
    const rm::sim::UnitId target{.index = 7, .generation = 1};
    rm::sim::Event event{.kind = rm::sim::EventKind::BeamFired, .unit = shooter, .instigator = target,
        .at = {rm::sim::Fx::fromInt(100), {}, {}}, .at2 = {}, .visualId = "laser",
        .visualDuration = rm::sim::Fx::fromRatio(3, 10)};
    rm::CombatEffectState state;
    std::vector<rm::Particle> particles;

    // Firing registers the beam and draws its first one-tick strip from muzzle to target.
    rm::emitCombatEffects(particles, std::array{event}, &visuals, &state, 0.1f);
    REQUIRE(state.beams.size() == 1);
    CHECK(state.beams.front().owner == shooter);
    CHECK(state.beams.front().target == target);
    REQUIRE(particles.size() == 1);
    CHECK(particles.front().length == Catch::Approx(100));
    CHECK(particles.front().axis[0] == Catch::Approx(1));
    CHECK(particles.front().age == Catch::Approx(0));
    CHECK(particles.front().lifetime == Catch::Approx(0.1));

    // The app moves the endpoints; the next tick's strip follows them and keeps the clock
    // running so a scrolling texture does not restart every tick.
    state.beams.front().to = {0, 0, 50};
    rm::emitCombatEffects(particles, {}, &visuals, &state, 0.1f);
    REQUIRE(particles.size() == 2);
    CHECK(particles.back().length == Catch::Approx(50));
    CHECK(particles.back().axis[2] == Catch::Approx(1));
    CHECK(particles.back().age == Catch::Approx(0.1));
    CHECK(particles.back().lifetime == Catch::Approx(0.2));

    // Three ticks of 0.1 s exhaust a 0.3 s beam; nothing is drawn afterwards.
    rm::emitCombatEffects(particles, {}, &visuals, &state, 0.1f);
    CHECK(particles.size() == 3);
    CHECK(state.beams.empty());
    rm::emitCombatEffects(particles, {}, &visuals, &state, 0.1f);
    CHECK(particles.size() == 3);

    // A weapon fires one beam at a time: refiring replaces its live beam instead of stacking.
    rm::emitCombatEffects(particles, std::array{event, event}, &visuals, &state, 0.1f);
    CHECK(state.beams.size() == 1);
    CHECK(state.beams.front().remaining == Catch::Approx(0.2).margin(0.0001)); // Fx precision

    // Unknown keys keep the procedural bead chain and register no live beam.
    rm::CombatEffectState fallback;
    std::vector<rm::Particle> beads;
    event.visualId = "unknown";
    rm::emitCombatEffects(beads, std::array{event}, &visuals, &fallback, 0.1f);
    CHECK(fallback.beams.empty());
    CHECK(beads.size() > 2);
}

TEST_CASE("projectile ribbons retain turns, clip to the authored length and drain after impact",
          "[weapon-visuals]") {
    rm::WeaponVisuals visuals;
    rm::WeaponMaterial material;
    material.ribbon = true;
    material.length = 15; // TrailLength, elmos
    material.width = 2;
    visuals.materials.push_back(material);
    visuals.definitions["shot"] = {0};

    // Muzzle at the origin; one tick later the shot is at x=10 heading +x, then it turns +z.
    rm::ProjectileTrails trails;
    std::vector<rm::sim::Projectile> shots(1);
    shots[0].visualId = "shot";
    using Fx = rm::sim::Fx;
    shots[0].visualOrigin = std::array<Fx, 3>{};
    shots[0].position = std::array<Fx, 3>{Fx::fromInt(10), Fx{}, Fx{}};
    shots[0].velocity = std::array<Fx, 3>{Fx::fromInt(10), Fx{}, Fx{}};
    trails.update(shots, visuals, 0.1f);
    const auto serial = shots[0].visualSerial;
    REQUIRE(serial != 0);
    shots[0].position = std::array<Fx, 3>{Fx::fromInt(10), Fx{}, Fx::fromInt(10)};
    shots[0].velocity = std::array<Fx, 3>{Fx{}, Fx{}, Fx::fromInt(10)};
    trails.update(shots, visuals, 0.1f);
    CHECK(shots[0].visualSerial == serial);
    CHECK(trails.size() == 1);

    // Head first: the +z leg is whole (u 0..2/3); the +x leg is clipped to the 5 elmos left.
    std::vector<rm::Particle> ribbons;
    trails.append(ribbons, visuals, 0.0f, 0.0f);
    REQUIRE(ribbons.size() == 2);
    CHECK((ribbons[0].flags & 2u) != 0);
    CHECK(ribbons[0].origin[2] == Catch::Approx(0));
    CHECK(ribbons[0].axis[2] == Catch::Approx(1));
    CHECK(ribbons[0].length == Catch::Approx(10));
    CHECK(ribbons[0].trailRange[1] == Catch::Approx(0));
    CHECK(ribbons[0].trailRange[0] == Catch::Approx(10.0 / 15));
    CHECK(ribbons[1].origin[0] == Catch::Approx(5));
    CHECK(ribbons[1].axis[0] == Catch::Approx(1));
    CHECK(ribbons[1].length == Catch::Approx(5));
    CHECK(ribbons[1].trailRange[0] == Catch::Approx(1));
    CHECK(ribbons[1].trailRange[1] == Catch::Approx(ribbons[0].trailRange[0]));
    CHECK(ribbons[0].material == 0);
    CHECK(ribbons[0].size == Catch::Approx(2));

    // Between ticks the live head is extrapolated by the frame's tick fraction.
    ribbons.clear();
    trails.append(ribbons, visuals, 0.5f, 0.0f);
    REQUIRE(ribbons.size() == 2);
    CHECK(ribbons[0].origin[2] + ribbons[0].length == Catch::Approx(15));

    // Impact: the shot is gone, the ribbon keeps moving at its last speed (100 elmos/s) and
    // slides out of the authored window; nothing is left once the whole path has drained.
    shots.clear();
    trails.update(shots, visuals, 0.05f); // drained 5 elmos
    ribbons.clear();
    trails.append(ribbons, visuals, 0.0f, 0.0f);
    REQUIRE(ribbons.size() == 1);
    CHECK(ribbons[0].trailRange[1] == Catch::Approx(5.0 / 15));
    CHECK(ribbons[0].trailRange[0] == Catch::Approx(1));
    trails.update(shots, visuals, 0.2f); // drained 25 > the 20 elmos recorded
    CHECK(trails.size() == 0);
    ribbons.clear();
    trails.append(ribbons, visuals, 0.0f, 0.0f);
    CHECK(ribbons.empty());

    // A shot without ribbon materials is never tracked, and the bolt path skips ribbons.
    std::vector<rm::sim::Projectile> plain(1);
    plain[0].visualId = "unknown";
    trails.update(plain, visuals, 0.1f);
    CHECK(plain[0].visualSerial == 0);
    CHECK(trails.size() == 0);
    std::vector<rm::Particle> bolts;
    rm::appendProjectiles(bolts, shots, 0.0f, 1.0f, &visuals);
    CHECK(bolts.empty());
}
TEST_CASE("distant emitters stop at their authored LODCutoff", "[weapon-visuals]") {
    // Retail `EmitterBlueprint.LODCutoff` (FAF
    // `engine/Core/Blueprints/EmitterBlueprint.lua`: "Distance at which
    // emission cuts out", game units like the prop LODs in
    // `src/core/map/PropBlueprint.cpp`): the loader drops the key, so a
    // far-zoomed battle emits every particle anyway.
    const auto root = std::filesystem::temp_directory_path() / "rm_lodcutoff_emit";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "effects/emitters");
    std::filesystem::create_directories(root / "textures/particles");
    {
        std::ofstream emit(root / "effects/emitters/cut_emit.bp");
        emit << "EmitterBlueprint {\n"
                "    Texture = [[/textures/particles/cut.dds]],\n"
                "    Blendmode = 3.00,\n"
                "    LODCutoff = 30.00,\n"
                "    EmitRateCurve = {\n"
                "        XRange = 1.00,\n"
                "        Keys = {\n"
                "            { x=0.000,y=60.000,z=0.000 },\n"
                "        },\n"
                "    },\n"
                "    LifetimeCurve = {\n"
                "        XRange = 1.00,\n"
                "        Keys = {\n"
                "            { x=0.000,y=5.000,z=0.000 },\n"
                "        },\n"
                "    },\n"
                "}\n";
    }
    {
        std::ofstream tex(root / "textures/particles/cut.dds", std::ios::binary);
        const char magic[4]{'D', 'D', 'S', ' '};
        tex.write(magic, 4);
        std::vector<std::byte> header(124, std::byte{0});
        auto put = [&](std::size_t at, std::uint32_t v) {
            header[at] = static_cast<std::byte>(v & 0xFFu);
            header[at + 1] = static_cast<std::byte>((v >> 8) & 0xFFu);
            header[at + 2] = static_cast<std::byte>((v >> 16) & 0xFFu);
            header[at + 3] = static_cast<std::byte>((v >> 24) & 0xFFu);
        };
        put(0, 124);
        put(8, 16);
        put(12, 16);
        put(24, 16);
        put(72, 32);
        put(76, 0x00000004u);
        header[80] = std::byte{'D'};
        header[81] = std::byte{'X'};
        header[82] = std::byte{'T'};
        header[83] = std::byte{'1'};
        tex.write(reinterpret_cast<const char*>(header.data()),
                  static_cast<std::streamsize>(header.size()));
        const std::vector<char> payload(128, 0);
        tex.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }
    rm::WeaponVisuals visuals;
    rm::vfs::Vfs content;
    content.mountDirectory(root);
    const std::array<std::string, 1> paths{"/effects/emitters/cut_emit.bp"};
    rm::loadWeaponMaterials(visuals, content, "cut#FxMuzzleFlash", paths);
    std::filesystem::remove_all(root);
    REQUIRE(visuals.materials.size() == 1);
    // 30 game units ride the same ogrids-to-elmos scale as the prop LODs.
    CHECK(visuals.materials.front().lodCutoffElmos == Catch::Approx(240.0f));
    const rm::sim::Event fired{.kind=rm::sim::EventKind::WeaponFired,
        .at2={rm::sim::Fx::fromInt(0),rm::sim::Fx::fromInt(20),{}},
        .visualId="cut"};
    rm::CombatEffectState nearEffects;
    std::vector<rm::Particle> near;
    const std::array<float,3> nearEye{0.0f, 0.0f, 0.0f};
    rm::emitCombatEffects(near, std::array{fired}, &visuals, &nearEffects, 0.05f,
        {}, {}, {}, &nearEye);
    CHECK_FALSE(near.empty());
    rm::CombatEffectState farEffects;
    std::vector<rm::Particle> far;
    const std::array<float,3> farEye{10000.0f, 0.0f, 0.0f};
    rm::emitCombatEffects(far, std::array{fired}, &visuals, &farEffects, 0.05f,
        {}, {}, {}, &farEye);
    CHECK(far.empty());
}
TEST_CASE("multi-strip emitter textures keep their authored stripcount", "[weapon-visuals]") {
    // Retail `EmitterBlueprint.TextureStripcount` (e.g. 4 on
    // `terran_cruise_missile_launch_05_emit.bp`, the cruise-missile launch
    // smoke): the shader pages the texture by `strips`, but the loader never
    // reads the key, so every material reports one strip.
    const auto root = std::filesystem::temp_directory_path() / "rm_stripcount_emit";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "effects/emitters");
    std::filesystem::create_directories(root / "textures/particles");
    {
        std::ofstream emit(root / "effects/emitters/strip_emit.bp");
        emit << "EmitterBlueprint {\n"
                "    Texture = [[/textures/particles/strip.dds]],\n"
                "    Blendmode = 3.00,\n"
                "    TextureStripcount = 4.00,\n"
                "}\n";
    }
    {
        std::ofstream tex(root / "textures/particles/strip.dds", std::ios::binary);
        const char magic[4]{'D', 'D', 'S', ' '};
        tex.write(magic, 4);
        std::vector<std::byte> header(124, std::byte{0});
        auto put = [&](std::size_t at, std::uint32_t v) {
            header[at] = static_cast<std::byte>(v & 0xFFu);
            header[at + 1] = static_cast<std::byte>((v >> 8) & 0xFFu);
            header[at + 2] = static_cast<std::byte>((v >> 16) & 0xFFu);
            header[at + 3] = static_cast<std::byte>((v >> 24) & 0xFFu);
        };
        put(0, 124);
        put(8, 16);
        put(12, 16);
        put(24, 16);
        put(72, 32);
        put(76, 0x00000004u);
        header[80] = std::byte{'D'};
        header[81] = std::byte{'X'};
        header[82] = std::byte{'T'};
        header[83] = std::byte{'1'};
        tex.write(reinterpret_cast<const char*>(header.data()),
                  static_cast<std::streamsize>(header.size()));
        const std::vector<char> payload(128, 0);
        tex.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }
    rm::WeaponVisuals visuals;
    rm::vfs::Vfs content;
    content.mountDirectory(root);
    const std::array<std::string, 1> paths{"/effects/emitters/strip_emit.bp"};
    rm::loadWeaponMaterials(visuals, content, "strip#FxMuzzleFlash", paths);
    std::filesystem::remove_all(root);
    REQUIRE(visuals.materials.size() == 1);
    CHECK(visuals.materials.front().strips == 4);
}

TEST_CASE("water-gated emitters emit only near the waterline", "[weapon-visuals]") {
    // Retail `EmitterBlueprint.OnlyEmitOnWater` / `SnapToWaterline` (891 of 2724
    // shipped emitters snap, e.g. `seraphim_lancer_missile_hit_02_flat`; 15 emit
    // only on water, e.g. `cannon_muzzle_water_shock_01_emit.bp`): neither flag
    // is parsed, so a water shock would fire on dry land.
    const auto root = std::filesystem::temp_directory_path() / "rm_watergate_emit";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "effects/emitters");
    std::filesystem::create_directories(root / "textures/particles");
    {
        std::ofstream emit(root / "effects/emitters/water_emit.bp");
        emit << "EmitterBlueprint {\n"
                "    Texture = [[/textures/particles/strip.dds]],\n"
                "    Blendmode = 3.00,\n"
                "    OnlyEmitOnWater = true,\n"
                "}\n";
    }
    {
        std::ofstream tex(root / "textures/particles/strip.dds", std::ios::binary);
        const char magic[4]{'D', 'D', 'S', ' '};
        tex.write(magic, 4);
        std::vector<std::byte> header(124, std::byte{0});
        auto put = [&](std::size_t at, std::uint32_t v) {
            header[at] = static_cast<std::byte>(v & 0xFFu);
            header[at + 1] = static_cast<std::byte>((v >> 8) & 0xFFu);
            header[at + 2] = static_cast<std::byte>((v >> 16) & 0xFFu);
            header[at + 3] = static_cast<std::byte>((v >> 24) & 0xFFu);
        };
        put(0, 124);
        put(8, 16);
        put(12, 16);
        put(24, 16);
        put(72, 32);
        put(76, 0x00000004u);
        header[80] = std::byte{'D'};
        header[81] = std::byte{'X'};
        header[82] = std::byte{'T'};
        header[83] = std::byte{'1'};
        tex.write(reinterpret_cast<const char*>(header.data()),
                  static_cast<std::streamsize>(header.size()));
        const std::vector<char> payload(128, 0);
        tex.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }
    rm::WeaponVisuals visuals;
    rm::vfs::Vfs content;
    content.mountDirectory(root);
    const std::array<std::string, 1> paths{"/effects/emitters/water_emit.bp"};
    rm::loadWeaponMaterials(visuals, content, "water#FxMuzzleFlash", paths);
    std::filesystem::remove_all(root);
    REQUIRE(visuals.materials.size() == 1);
    CHECK(visuals.materials.front().onlyEmitOnWater);
    // A dry-land shot earns no burst once the waterline is known, and a null
    // waterline (dry map, gallery) keeps the old emit-all behaviour.
    const rm::sim::Event fired{.kind=rm::sim::EventKind::WeaponFired,
        .at2={rm::sim::Fx::fromInt(0),rm::sim::Fx::fromInt(20),{}},
        .visualId="water"};
    const float water = 0.0f;
    rm::CombatEffectState dry;
    std::vector<rm::Particle> dryOut;
    rm::emitCombatEffects(dryOut, std::array{fired}, &visuals, &dry, 0.05f,
        {}, {}, {}, nullptr, &water);
    CHECK(dry.bursts.empty());
    rm::CombatEffectState unknown;
    std::vector<rm::Particle> unknownOut;
    rm::emitCombatEffects(unknownOut, std::array{fired}, &visuals, &unknown, 0.05f);
    CHECK(unknown.bursts.size() == 1);
}

TEST_CASE("the scene's water level feeds effect water-gating", "[weapon-visuals]") {
    // `emitCombatEffects` gates `OnlyEmitOnWater` / `SnapToWaterline` on the
    // waterline pointer it is handed; a dry map passes null (emit all) and a
    // wet map its level. The scene owns that choice so the live loop cannot
    // forget it.
    rm::app::UnitScene dry;
    CHECK(dry.waterLevelForEffects() == nullptr);
    rm::app::UnitScene wet;
    wet.hasWater = true;
    wet.waterLevelElmos = 12.0f;
    const float* level = wet.waterLevelForEffects();
    REQUIRE(level != nullptr);
    CHECK(*level == Catch::Approx(12.0f));
}
TEST_CASE("charge muzzle flashes resolve from their authored effect list", "[weapon-visuals]") {
    // `DefaultProjectileWeapon.PlayFxMuzzleChargeSequence`
    // (`mohodata/lua/sim/defaultweapons.lua`): `FxChargeMuzzleFlash` is a
    // separate authored list from `FxMuzzleFlash` (e.g. `SDFChronotronCannonWeapon`
    // in `lua/seraphimweapons.lua` pairs `SChronotronCannonMuzzle` with
    // `SChronotronCannonMuzzleCharge` from `EffectTemplates.lua:2964`). The
    // loader resolves only the fire list, so the charge flash has no key.
    const auto root = std::filesystem::temp_directory_path() / "rm_charge_muzzle";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "units/xsa0001");
    std::filesystem::create_directories(root / "lua");
    std::filesystem::create_directories(root / "effects/emitters");
    std::filesystem::create_directories(root / "textures/particles");
    {
        std::ofstream bp(root / "units/xsa0001/xsa0001_unit.bp");
        bp << "UnitBlueprint {\n    Physics = { MotionType = \"RULEUMT_Land\", MaxSpeed = 1 },\n    Weapon = { { Label = \"Cannon\" } },\n}\n";
    }
    {
        std::ofstream script(root / "units/xsa0001/xsa0001_script.lua");
        script << "local Parent = import('/lua/seraphimweapons.lua').SDFChronotronCannonWeapon\n"
                  "TypeClass = Class(Parent) {\n"
                  "    Weapons = { Cannon = Class(Parent) {} },\n"
                  "}\n";
    }
    {
        std::ofstream weapon(root / "lua/seraphimweapons.lua");
        weapon << "SDFChronotronCannonWeapon = Class(DefaultProjectileWeapon) {\n"
                  "    FxMuzzleFlash = { [[/effects/emitters/fire_emit.bp]] },\n"
                  "    FxChargeMuzzleFlash = { [[/effects/emitters/charge_emit.bp]] },\n"
                  "    FxChargeMuzzleFlashScale = 2,\n"
                  "    FxChargeEffects = { [[/effects/emitters/rack_emit.bp]] },\n"
                  "}\n";
    }
    for (const char* name : {"fire_emit.bp", "charge_emit.bp", "rack_emit.bp"}) {
        std::ofstream emit(root / ("effects/emitters/" + std::string{name}));
        emit << "EmitterBlueprint {\n"
                "    Texture = [[/textures/particles/dot.dds]],\n"
                "    Blendmode = 3.00,\n"
                "}\n";
    }
    {
        std::ofstream tex(root / "textures/particles/dot.dds", std::ios::binary);
        const char magic[4]{'D', 'D', 'S', ' '};
        tex.write(magic, 4);
        std::vector<std::byte> header(124, std::byte{0});
        auto put = [&](std::size_t at, std::uint32_t v) {
            header[at] = static_cast<std::byte>(v & 0xFFu);
            header[at + 1] = static_cast<std::byte>((v >> 8) & 0xFFu);
            header[at + 2] = static_cast<std::byte>((v >> 16) & 0xFFu);
            header[at + 3] = static_cast<std::byte>((v >> 24) & 0xFFu);
        };
        put(0, 124);
        put(8, 16);
        put(12, 16);
        put(24, 16);
        put(72, 32);
        put(76, 0x00000004u);
        header[80] = std::byte{'D'};
        header[81] = std::byte{'X'};
        header[82] = std::byte{'T'};
        header[83] = std::byte{'1'};
        tex.write(reinterpret_cast<const char*>(header.data()),
                  static_cast<std::streamsize>(header.size()));
        const std::vector<char> payload(128, 0);
        tex.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }
    rm::vfs::Vfs content;
    content.mountDirectory(root);
    const auto visuals = rm::loadWeaponVisuals(content);
    std::filesystem::remove_all(root);
    for (const auto& error : visuals.unavailable) INFO(error);
    REQUIRE_FALSE(visuals.find("XSA0001:Cannon#FxMuzzleFlash").empty());
    const auto charge = visuals.find("XSA0001:Cannon#FxChargeMuzzleFlash");
    REQUIRE(charge.size() == 1);
    CHECK(visuals.materials[charge.front()].emitter == "/effects/emitters/charge_emit.bp");
    CHECK(visuals.scale("XSA0001:Cannon#FxChargeMuzzleFlash") == Catch::Approx(2.0f));
    const auto rack = visuals.find("XSA0001:Cannon#FxChargeEffects");
    REQUIRE(rack.size() == 1);
    CHECK(visuals.materials[rack.front()].emitter == "/effects/emitters/rack_emit.bp");
}
TEST_CASE("the offline capture loop feeds the scene waterline to effect gating", "[weapon-visuals]") {
    // The windowed loop passes `waterLevelForEffects()` into `emitCombatEffects`,
    // so an `OnlyEmitOnWater` burst above the waterline is dropped. The offline
    // `march` capture path drops the trailing waterline argument instead, so the
    // same dry-land shot on a wet map still bursts. Same `cannon_muzzle_water_shock`
    // shape as the parse case above, on a whole scene rather than one event.
    auto visualsWithShock = [] {
        rm::WeaponVisuals visuals;
        rm::WeaponMaterial material;
        material.onlyEmitOnWater = true;
        visuals.materials.push_back(material);
        visuals.definitions[rm::foldedVisualKey("test_boat:Gun#fxmuzzleflash")] = {0};
        return visuals;
    };
    auto run = [&](bool wet) {
        rm::app::UnitScene scene;
        scene.armies = rm::sim::freeForAll(2);
        scene.players = rm::sim::onePlayerPerArmy(2, 0);
        scene.economies.assign(2, rm::sim::Economy{});
        scene.commandersEver.assign(2, 0);
        scene.hasWater = wet;
        scene.waterLevelElmos = 0.0f;
        scene.weaponVisuals = visualsWithShock();
        rm::unitdef::UnitDef boat;
        boat.health = rm::sim::Mag::fromInt(100);
        boat.name = "test_boat";
        boat.motion = rm::unitdef::MotionType::Land;
        boat.speedElmosPerSecond = 10.0f;
        boat.weapons = {rm::unitdef::Weapon{
            .label = "Gun",
            .role = rm::unitdef::WeaponRole::DirectFire,
            .damage = rm::sim::Mag::fromInt(1),
            .maxRange = rm::sim::Fx::fromInt(100),
            .rateOfFire = 1.0f,
            .muzzleVelocityElmosPerSecond = 100.0f,
            .targetPriorities = {{"TARGET"}},
            .turreted = true,
        }};
        scene.definitions.push_back(boat);
        const rm::UnitTypeIndex boatType =
            scene.catalog.add(&scene.definitions.back(), rm::app::gAppTickRate);
        scene.setTypeTraits(boatType, rm::data::moveDefFor(boat), 1.0f);
        rm::unitdef::UnitDef target;
        target.health = rm::sim::Mag::fromInt(100);
        target.name = "test_target";
        target.categories = {"TARGET"};
        target.motion = rm::unitdef::MotionType::Land;
        scene.definitions.push_back(target);
        const rm::UnitTypeIndex targetType =
            scene.catalog.add(&scene.definitions.back(), rm::app::gAppTickRate);
        scene.setTypeTraits(targetType, rm::data::moveDefFor(target), 1.0f);
        const auto spawn = [&](rm::UnitTypeIndex type, float x, int army) {
            return scene.store.spawn(rm::sim::UnitStore::Spawn{
                .type = type,
                .transform = {.x = rm::sim::fxFromFloat(x), .z = rm::sim::fxFromFloat(40.0f)},
                .motion = rm::app::motionFor(scene.definitions[type], army),
                .health = rm::sim::initialHealth(rm::sim::Mag::fromInt(100)),
            });
        };
        (void)spawn(boatType, 200.0f, 0);
        (void)spawn(targetType, 220.0f, 1);
        rm::HeightField field;
        field.squaresX = 128;
        field.squaresZ = 128;
        field.baseHeight = 0.0f;
        field.heightScale = 1.0f;
        field.raw.assign(field.sampleCount(), std::uint16_t{0});
        rm::app::PassabilitySet passability{field, false, 0.0f};
        rm::vfs::Vfs content;
        std::vector<rm::Particle> dust;
        rm::app::march(scene, field, passability,
                       rm::app::MarchOptions{.orderAll = false, .seconds = 5.0f},
                       {}, dust, content, {}, {}, {});
        return scene.combatEffectState.bursts.size();
    };
    // The dry run proves the wiring: shots left the muzzle and the authored
    // water shock burst. The wet run must gate them at the waterline.
    REQUIRE(run(false) > 0);
    CHECK(run(true) == 0);
}
TEST_CASE("a fired shot also bursts its authored charge flash", "[weapon-visuals]") {
    // Retail `DefaultProjectileWeapon.PlayFxMuzzleChargeSequence`
    // (`mohodata/lua/sim/defaultweapons.lua:177-182`): the charge flash is its
    // own authored list (`FxChargeMuzzleFlash`, e.g. the Seraphim Chronotron's
    // `SChronotronCannonMuzzleCharge`), created at the same muzzle as the fire
    // flash. The loader resolves the key; nothing bursts it, so the charge
    // emitters never draw.
    rm::WeaponVisuals visuals;
    rm::WeaponMaterial fire;
    fire.emitter = "/effects/emitters/fire_emit.bp";
    rm::WeaponMaterial charge;
    charge.emitter = "/effects/emitters/charge_emit.bp";
    visuals.materials.push_back(fire);
    visuals.materials.push_back(charge);
    visuals.definitions[rm::foldedVisualKey("test_gun:Main#fxmuzzleflash")] = {0};
    visuals.definitions[rm::foldedVisualKey("test_gun:Main#fxchargemuzzleflash")] = {1};
    visuals.scales[rm::foldedVisualKey("test_gun:Main#fxchargemuzzleflash")] = 2.0f;
    const rm::sim::Event fired{.kind = rm::sim::EventKind::WeaponFired,
        .at2 = {rm::sim::Fx::fromInt(100), rm::sim::Fx::fromInt(20), {}},
        .visualId = "test_gun:Main"};
    rm::CombatEffectState state;
    std::vector<rm::Particle> out;
    rm::emitCombatEffects(out, std::array{fired}, &visuals, &state);
    const auto has = [&](std::uint32_t id) {
        return std::ranges::any_of(state.bursts,
            [id](const rm::CombatEffectBurst& b) { return b.material == id; });
    };
    CHECK(has(0));
    CHECK(has(1));
    const auto it = std::ranges::find_if(state.bursts,
        [](const rm::CombatEffectBurst& b) { return b.material == 1; });
    REQUIRE(it != state.bursts.end());
    CHECK(it->scale == Catch::Approx(2.0f));
}
TEST_CASE("a beam burst hangs its authored start- and end-point emitters", "[weapon-visuals]") {
    // Retail `CollisionBeam.CreateBeamEffects` (`mohodata/lua/sim/CollisionBeam.lua:98-112`):
    // `FxBeamStartPoint` attaches at bone 0 (the muzzle) scaled by
    // `FxBeamStartPointScale`, `FxBeamEndPoint` at bone 1 (the strike) scaled
    // by `FxBeamEndPointScale` (e.g. `ZapperCollisionBeam` in
    // `lua/lua/defaultcollisionbeams.lua:64-67` ends on `cannon_muzzle_flash_01`
    // plus `sparks_07`). The loader resolves only `FxBeam`, so the endpoints
    // never draw.
    rm::WeaponVisuals visuals;
    rm::WeaponMaterial start;
    start.emitter = "/effects/emitters/start_emit.bp";
    rm::WeaponMaterial end;
    end.emitter = "/effects/emitters/end_emit.bp";
    visuals.materials.push_back(start);
    visuals.materials.push_back(end);
    visuals.definitions[rm::foldedVisualKey("test_zap:Zap#fxbeamstartpoint")] = {0};
    visuals.definitions[rm::foldedVisualKey("test_zap:Zap#fxbeamendpoint")] = {1};
    visuals.scales[rm::foldedVisualKey("test_zap:Zap#fxbeamendpoint")] = 0.5f;
    rm::app::UnitScene scene;
    rm::unitdef::UnitDef def;
    def.name = "test_zap";
    auto& weapon = def.weapons.emplace_back();
    weapon.label = "Zap";
    weapon.visualMuzzleOffset = std::array<float,3>{10,20,0};
    const auto type = scene.catalog.add(&def);
    const auto shooter = scene.store.spawn({.type=type});
    const auto target = scene.store.spawn({.type=type, .transform={.x=rm::sim::Fx::fromInt(100)}});
    const rm::sim::Event fired{.kind = rm::sim::EventKind::BeamFired,
        .unit = shooter, .instigator = target,
        .at = {rm::sim::Fx::fromInt(100), {}, {}},
        .at2 = {rm::sim::Fx::fromInt(10), rm::sim::Fx::fromInt(20), {}},
        .visualId = "test_zap:Zap"};
    auto& state = scene.combatEffectState;
    std::vector<rm::Particle> out;
    rm::emitCombatEffects(out, std::array{fired}, &visuals, &state);
    const auto at = [&](std::uint32_t id) {
        return std::ranges::find_if(state.bursts,
            [id](const rm::CombatEffectBurst& b) { return b.material == id; });
    };
    const auto startIt = at(0);
    REQUIRE(startIt != state.bursts.end());
    CHECK(startIt->position[0] == Catch::Approx(10));
    const auto endIt = at(1);
    REQUIRE(endIt != state.bursts.end());
    CHECK(endIt->position[0] == Catch::Approx(100));
    CHECK(endIt->scale == Catch::Approx(0.5f));
    scene.store.transforms()[shooter.index].x = rm::sim::Fx::fromInt(5);
    scene.store.transforms()[target.index].x = rm::sim::Fx::fromInt(120);
    scene.updateCombatAttachments();
    CHECK(startIt->position[0] == Catch::Approx(15));
    CHECK(endIt->position[0] == Catch::Approx(120));
    scene.store.kill(target);
    const auto replacement = scene.store.spawn({.type=type});
    REQUIRE(replacement.index == target.index);
    scene.updateCombatAttachments();
    REQUIRE(at(1) != state.bursts.end());
    CHECK(at(1)->position[0] == Catch::Approx(120));
}
TEST_CASE("a fired shot also bursts its authored rack-charge effects", "[weapon-visuals]") {
    // `AAATemporalFizzWeapon.PlayFxRackSalvoChargeSequence` (`lua/lua/aeonweapons.lua:459-470`):
    // the rack-charge flash is its own authored list (`FxChargeEffects`, e.g. `SAAOlarisCannonWeapon`
    // in `lua/lua/seraphimweapons.lua:159-162` pairs `SOlarisCannonMuzzleFlash01` with
    // `SOlarisCannonMuzzleCharge`), created at the charge muzzles. The loader resolves no such
    // key and nothing bursts it, so the rack-charge emitters never draw.
    rm::WeaponVisuals visuals;
    rm::WeaponMaterial fire;
    fire.emitter = "/effects/emitters/fire_emit.bp";
    rm::WeaponMaterial rackCharge;
    rackCharge.emitter = "/effects/emitters/rack_charge_emit.bp";
    visuals.materials.push_back(fire);
    visuals.materials.push_back(rackCharge);
    visuals.definitions[rm::foldedVisualKey("test_gun:Main#fxmuzzleflash")] = {0};
    visuals.definitions[rm::foldedVisualKey("test_gun:Main#fxchargeeffects")] = {1};
    const rm::sim::Event fired{.kind = rm::sim::EventKind::WeaponFired,
        .at2 = {rm::sim::Fx::fromInt(100), rm::sim::Fx::fromInt(20), {}},
        .visualId = "test_gun:Main"};
    rm::CombatEffectState state;
    std::vector<rm::Particle> out;
    rm::emitCombatEffects(out, std::array{fired}, &visuals, &state);
    const auto has = [&](std::uint32_t id) {
        return std::ranges::any_of(state.bursts,
            [id](const rm::CombatEffectBurst& b) { return b.material == id; });
    };
    CHECK(has(0));
    CHECK(has(1));
}

namespace {
struct WeaponEffectAudit {
    std::size_t weapons = 0, silentFlashes = 0, beams = 0, barrels = 0;
    std::vector<std::string> missing;
    std::vector<std::string> misattached;
};

void auditWeaponEffects(WeaponEffectAudit& audit, const rm::WeaponVisuals& visuals,
                        const rm::unitdef::UnitDef& def) {
    if (def.weapons.empty()) return;
    rm::app::UnitScene scene;
    const auto type = scene.catalog.add(&def);
    const auto shooter = scene.store.spawn({.type = type});
    const auto target = scene.store.spawn({.type = type, .transform = {.x = rm::sim::Fx::fromInt(200)}});
    std::vector<rm::Particle> particles;
    for (std::size_t index = 0; index < def.weapons.size(); ++index) {
        const auto& gun = def.weapons[index];
        if (gun.dummyWeapon || gun.fireOnDeath || gun.role == rm::unitdef::WeaponRole::Death) continue;
        ++audit.weapons;
        const auto key = def.name + ":" + gun.label;
        const auto flash = key + "#FxMuzzleFlash";
        if (!visuals.contains(flash)) {
            audit.missing.push_back(flash + ": unresolved script or materials");
        } else if (!visuals.scales.contains(rm::foldedVisualKey(flash))) {
            audit.missing.push_back(flash + ": missing Lua weapon label");
        } else if (visuals.find(flash).empty()) {
            ++audit.silentFlashes;
        }
        if (gun.beam) {
            ++audit.beams;
            if (visuals.find(key).empty()) audit.missing.push_back(key + ": no beam strip");
        } else if (!gun.projectileId.empty()) {
            const auto& path = gun.projectileId;
            if (!visuals.scales.contains(rm::foldedVisualKey(path)))
                audit.missing.push_back(key + ": unresolved projectile script " + path);
            if (!visuals.hasMesh(path) && !visuals.contains(path))
                audit.missing.push_back(key + ": generic projectile (no mesh or trail) " + path);
        }

        // A silent gun with no other attached effect has nothing to bind.
        if (!gun.beam && visuals.contains(flash) && visuals.find(flash).empty()
            && visuals.find(key + "#FxChargeMuzzleFlash").empty()
            && visuals.find(key + "#FxChargeEffects").empty()
            && visuals.find(gun.projectileId).empty()) continue;

        for (int barrel = 0; barrel < (gun.turretDualManipulators ? 2 : 1); ++barrel) {
            const auto& tip = barrel ? gun.visualMuzzle2Offset : gun.visualMuzzleOffset;
            const auto& bone = barrel ? gun.turretDualMuzzleBone : gun.muzzleBone;
            const auto location = key + (barrel ? " secondary" : " primary") + " muzzle '" + bone + "'";
            if (!tip) {
                audit.missing.push_back(location + (bone.empty() ? ": not named" : ": bone unresolved"));
                continue;
            }
            ++audit.barrels;
            // Deliver the previous positions. After movement the bursts must follow
            // the actual rest tip (zero hull rotation) or the new target, not at/at2.
            const rm::sim::Event shot{
                .kind = gun.beam ? rm::sim::EventKind::BeamFired : rm::sim::EventKind::WeaponFired,
                .unit = shooter, .instigator = target, .at = {rm::sim::Fx::fromInt(100), {}, {}},
                .at2 = {rm::sim::Fx::fromInt(-50), {}, {}}, .visualId = key,
                .visualWeaponIndex = static_cast<int>(index),
                .visualDuration = rm::sim::Fx::fromInt(1),
                .visualMuzzleIndex = static_cast<std::uint8_t>(barrel)};
            auto& state = scene.combatEffectState;
            state.bursts.clear();
            state.beams.clear();
            particles.clear();
            rm::emitCombatEffects(particles, std::span{&shot, 1}, &visuals, &state);
            scene.updateCombatAttachments();
            const auto check = [&](const char* effect, const std::array<float, 3>& expected) {
                for (const auto id : visuals.find(key + effect)) {
                    const auto& material = visuals.materials[id];
                    if (material.emitterLifetime == 0) continue; // already retired on the firing tick
                    const auto match = std::ranges::find_if(state.bursts, [&](const auto& burst) {
                        return burst.material == id && burst.position == expected;
                    });
                    if (match == state.bursts.end())
                        audit.misattached.push_back(location + " " + effect + ": missing or misplaced " + material.emitter);
                    else
                        state.bursts.erase(match); // one material may be shared by multiple lists
                }
            };
            check("#FxMuzzleFlash", *tip);
            check("#FxChargeMuzzleFlash", *tip);
            if (gun.beam) {
                constexpr std::array<float, 3> strike{200, 0, 0};
                check("#FxBeamStartPoint", *tip);
                check("#FxBeamEndPoint", strike);
                if (!visuals.find(key).empty() && (state.beams.size() != 1
                    || state.beams.front().from != *tip || state.beams.front().to != strike))
                    audit.misattached.push_back(location + ": beam strip lost an endpoint");
            } else {
                check("#FxChargeEffects", *tip);
            }
        }
    }
}
} // namespace

TEST_CASE("weapon effect audit separates silent lists, absent labels and bad emitters",
          "[weapon-visuals][effect-audit]") {
    const auto root = std::filesystem::temp_directory_path() / "rm_weapon_effect_audit";
    const auto dir = root / "units/probe";
    std::filesystem::create_directories(dir);
    std::filesystem::create_directories(root / "lua");
    std::ofstream(root / "lua/TerrainTypes.lua") << "TerrainTypes = {}";
    std::ofstream(dir / "probe_unit.bp") << R"(
        UnitBlueprint { Physics = { MotionType = 'RULEUMT_Land' },
          Weapon = { {Label='Silent'}, {Label='Absent'}, {Label='Broken'} } }
    )";
    std::ofstream(dir / "probe_script.lua") << R"(
        TypeClass = Class() { Weapons = {
          Silent = Class() { FxMuzzleFlash = {} },
          Broken = Class() { FxMuzzleFlash = {'/lost.bp', '/broken.bp'} }
        } }
    )";
    std::ofstream(root / "broken.bp") << "EmitterBlueprint { Texture = '/lost.dds' }";
    rm::vfs::Vfs content;
    content.mountDirectory(root);
    const auto visuals = rm::loadWeaponVisuals(content);
    std::filesystem::remove_all(root);
    REQUIRE(visuals.contains("probe:Silent#FxMuzzleFlash"));
    CHECK(visuals.contains("probe:Absent#FxMuzzleFlash")); // still suppresses the generic flash
    CHECK_FALSE(visuals.contains("probe:Broken#FxMuzzleFlash"));
    REQUIRE(visuals.unavailable.size() == 2);
    CHECK(visuals.unavailable[0].ends_with(":Broken#FxMuzzleFlash: /lost.bp: missing emitter"));
    CHECK(visuals.unavailable[1].ends_with(":Broken#FxMuzzleFlash: /broken.bp: missing/unsupported texture /lost.dds"));

    rm::unitdef::UnitDef def;
    def.name = "probe";
    for (const auto* label : {"Silent", "Absent", "Broken"}) def.weapons.emplace_back().label = label;
    WeaponEffectAudit audit;
    auditWeaponEffects(audit, visuals, def);
    CHECK(audit.silentFlashes == 1);
    REQUIRE(audit.missing.size() == 3);
    CHECK(audit.missing[0].contains("Absent#FxMuzzleFlash: missing Lua weapon label"));
    CHECK(audit.missing[1].contains("Broken#FxMuzzleFlash: unresolved"));
    CHECK(audit.missing[2].contains("Broken primary muzzle '': not named"));
}

TEST_CASE("projectile bindings follow blueprints and retain missing asset diagnostics",
          "[weapon-visuals][effect-audit]") {
    const auto root = std::filesystem::temp_directory_path() / "rm_projectile_bindings";
    std::filesystem::remove_all(root);
    const auto dir = root / "projectiles/probe";
    std::filesystem::create_directories(dir);
    std::filesystem::create_directories(root / "lua");
    std::ofstream(root / "lua/TerrainTypes.lua") << "TerrainTypes = {}";
    std::ofstream(dir / "orphan_script.lua") << "error('not a blueprint')";
    std::ofstream(dir / "missing_proj.bp") << "ProjectileBlueprint {}";
    std::ofstream(dir / "absent_proj.bp") << R"(ProjectileBlueprint {
        ScriptModule = '/lua/shared.lua', ScriptClass = 'Absent' })";
    std::ofstream(dir / "broken_proj.bp") << "ProjectileBlueprint {}";
    std::ofstream(dir / "broken_script.lua") << "OtherClass = Class() {}";
    std::ofstream(dir / "empty_proj.bp") << R"(ProjectileBlueprint {
        Display = { Mesh = { LODs = { { MeshName = '/missing.scm' } } } },
        ScriptModule = '/lua/shared.lua', ScriptClass = 'Empty' })";
    std::ofstream(root / "lua/shared.lua") << "Empty = Class() {}";
    rm::vfs::Vfs content;
    content.mountDirectory(root);
    rm::app::UnitScene scene;
    scene.weaponVisuals = rm::loadWeaponVisuals(content);
    rm::app::loadProjectileMeshes(scene, content);
    std::filesystem::remove_all(root);
    const auto& visuals = scene.weaponVisuals;
    const auto hasError = [&](std::string_view detail) {
        return std::ranges::any_of(visuals.unavailable, [&](const auto& error) { return error.contains(detail); });
    };
    CHECK_FALSE(hasError("orphan"));
    CHECK(hasError("missing visual module: /projectiles/probe/missing_script.lua"));
    CHECK(hasError("no TypeClass in /projectiles/probe/broken_script.lua"));
    CHECK(hasError("no Absent in /lua/shared.lua"));
    CHECK(hasError("missing projectile mesh /missing.scm"));
    const char* empty = "/projectiles/probe/empty_proj.bp";
    CHECK(visuals.scales.contains(empty));
    CHECK_FALSE(visuals.contains(empty));
    rm::sim::Projectile shot;
    shot.visualId = empty;
    std::vector<rm::Particle> particles;
    rm::appendProjectiles(particles, std::array{shot}, 1, 1, &visuals);
    CHECK_FALSE(particles.empty());
}

TEST_CASE("weapon effect audit detects a missing second tip and distinguishes shared labels",
          "[weapon-visuals][effect-audit]") {
    rm::unitdef::UnitDef def;
    def.name = "Twin";
    auto& left = def.weapons.emplace_back();
    left.label = "Gun";
    left.visualMuzzleOffset = std::array<float, 3>{-2, 0, 5};
    left.turretDualManipulators = true;
    left.turretDualMuzzleBone = "MissingTip";
    auto& right = def.weapons.emplace_back();
    right.label = "Gun"; // Same script class, different physical muzzle.
    right.muzzleBone = "RightTip";
    right.visualMuzzleOffset = std::array<float, 3>{2, 0, 5};
    rm::WeaponVisuals visuals;
    visuals.materials.emplace_back().emitter = "/flash.bp";
    visuals.definitions["twin:gun#fxmuzzleflash"] = {0};
    visuals.scales["twin:gun#fxmuzzleflash"] = 1;
    WeaponEffectAudit audit;
    auditWeaponEffects(audit, visuals, def);
    REQUIRE(audit.missing.size() == 1);
    CHECK(audit.missing.front().contains("Twin:Gun secondary muzzle 'MissingTip'"));
    CHECK(audit.barrels == 2);
    CHECK(audit.misattached.empty());
}

TEST_CASE("audit weapon effects across mounted units", "[.][corpus][weapon-visuals][effect-audit]") {
    rm::vfs::Vfs content;
    mountRetailWeaponArchives(content);
    rm::app::UnitScene projectiles;
    projectiles.weaponVisuals = rm::loadWeaponVisuals(content);
    rm::app::loadProjectileMeshes(projectiles, content);
    const auto& visuals = projectiles.weaponVisuals;
    const auto paths = content.list("/units", "_unit.bp");
    WeaponEffectAudit audit;
    std::size_t meshless = 0;
    for (const auto& path : paths) {
        auto unit = rm::app::resolveUnitFromContent(path, content);
        if (!unit) {
            audit.missing.push_back(path + ": cannot resolve blueprint or mesh");
            continue;
        }
        if (unit->model) {
            rm::app::resolveMuzzleBones(unit->def, *unit->model);
        } else {
            ++meshless;
            std::fprintf(stderr, "effect audit: no mesh requested by %s\n", path.c_str());
        }
        auditWeaponEffects(audit, visuals, unit->def);
    }
    for (const auto& error : visuals.unavailable) std::fprintf(stderr, "effect load: %s\n", error.c_str());
    for (const auto& error : audit.missing) std::fprintf(stderr, "effect gap: %s\n", error.c_str());
    for (const auto& error : audit.misattached) std::fprintf(stderr, "effect binding: %s\n", error.c_str());
    std::fprintf(stderr, "effect audit: %zu units (%zu intentionally meshless), %zu weapons (%zu beams), %zu silent flashes, "
                 "%zu barrels probed, %zu load errors, %zu gaps, %zu binding errors\n",
                 paths.size(), meshless, audit.weapons, audit.beams, audit.silentFlashes, audit.barrels,
                 visuals.unavailable.size(), audit.missing.size(), audit.misattached.size());
    CHECK(paths.size() >= 568);
    CHECK(audit.beams > 0);
    CHECK(audit.barrels > 0);
    CHECK(visuals.unavailable.empty());
    CHECK(audit.missing.empty());
    CHECK_FALSE(visuals.materials.empty());
    CHECK(audit.misattached.empty());
}
