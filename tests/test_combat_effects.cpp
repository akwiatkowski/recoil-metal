// The tick's combat as particles: what each event kind earns, and what it carries.
#include <catch2/catch_test_macros.hpp>

#include "app/DamageEffects.hpp"
#include "core/scene/CombatEffects.hpp"

#include <catch2/catch_approx.hpp>

#include "support/FxMatchers.hpp"

using rm::sim::Event;
using rm::sim::EventKind;

TEST_CASE("a shot earns an additive flash at the muzzle and recoil smoke behind it",
          "[effects]") {
    std::vector<rm::Particle> out;
    const Event fired{.kind = EventKind::WeaponFired,
                      .at = {rm::test::fx(100.0f), rm::test::fx(20.0f), rm::test::fx(300.0f)},
                      .at2 = {rm::test::fx(104.0f), rm::test::fx(24.0f),
                              rm::test::fx(300.0f)},
                      .visualDirection = {rm::test::fx(1.0f), rm::test::fx(0.0f),
                                          rm::test::fx(0.0f)}};
    rm::emitCombatEffects(out, {&fired, 1});

    // The flash is additive light at the POSED muzzle — `at2`, where the projectile
    // spawned — not a constant height over the hull — with a wider, dimmer halo,
    // the same core-plus-glow pairing the beam chain gets.
    REQUIRE(out.size() == 3);
    CHECK(out[0].colour[3] == 0.0f);
    CHECK(out[0].origin == std::array{104.0f, 24.0f, 300.0f});
    CHECK(out[1].colour[3] == 0.0f);
    CHECK(out[1].origin == out[0].origin);
    CHECK(out[1].lifetime == out[0].lifetime);
    CHECK(out[1].size > out[0].size);
    CHECK(out[1].colour[0] < out[0].colour[0]);
    // The recoil smoke blends, drifts back along the shot line and rises.
    CHECK(out[2].colour[3] > 0.0f);
    CHECK(out[2].velocity[0] < 0.0f);
    CHECK(out[2].velocity[1] > 0.0f);
    CHECK(out[2].lifetime > out[0].lifetime);
}

TEST_CASE("shot class changes the fallback flash and smoke", "[effects]") {
    const auto burst = [](rm::ShotClass cls) {
        std::vector<rm::Particle> out;
        const Event fired{
            .kind = EventKind::WeaponFired,
            .at2 = {rm::test::fx(0.0f), rm::test::fx(10.0f), rm::test::fx(0.0f)},
            .visualDirection = {rm::test::fx(0.0f), rm::test::fx(0.0f),
                                rm::test::fx(1.0f)}};
        rm::emitCombatEffects(out, {&fired, 1}, nullptr, nullptr, 0.1f, {},
            [cls](rm::sim::UnitId, std::string_view) { return cls; });
        return out;
    };
    const auto shell = burst(rm::ShotClass::Shell);
    const auto gun = burst(rm::ShotClass::Artillery);
    const auto missile = burst(rm::ShotClass::Missile);

    // A gun's flash outshines a rifle's and a missile's — the tube throws heat, not light.
    CHECK(gun[0].size > shell[0].size);
    CHECK(missile[0].size < shell[0].size);
    // Smoke follows the same ordering but runs the other way: a launch is mostly smoke.
    CHECK(missile.size() > shell.size());
    CHECK(gun.size() >= shell.size());
    const auto smokeLife = [](const std::vector<rm::Particle>& burst) {
        return burst.back().lifetime;
    };
    CHECK(smokeLife(missile) > smokeLife(shell));
}

TEST_CASE("an impact earns smoke that drifts and a spark that adds", "[effects]") {
    std::vector<rm::Particle> out;
    const Event impact{.kind = EventKind::ProjectileImpact,
                       .at = {rm::test::fx(64.0f), rm::test::fx(0.0f), rm::test::fx(64.0f)}};
    rm::emitCombatEffects(out, {&impact, 1});

    REQUIRE(out.size() == 2);
    CHECK(out[0].colour[3] > 0.0f);      // the smoke blends
    CHECK(out[0].velocity[1] > 0.0f);    // and rises
    CHECK(out[1].colour[3] == 0.0f);     // the spark adds
    CHECK(out[1].lifetime < out[0].lifetime);
}

TEST_CASE("shield absorption flashes blue and ripples outward", "[effects]") {
    std::vector<rm::Particle> out;
    const Event absorbed{.kind = EventKind::ShieldDamaged,
                         .at = {rm::test::fx(64.0f), rm::test::fx(20.0f), rm::test::fx(96.0f)}};
    rm::emitCombatEffects(out, {&absorbed, 1});

    REQUIRE(out.size() == 7);
    CHECK(out[0].origin == std::array{64.0f, 20.0f, 96.0f});
    CHECK(out[0].colour[2] > out[0].colour[0]);
    CHECK(out[0].colour[3] == 0.0f);
    // The ripple: six sparks in a horizontal hexagon, all additive blue, all
    // leaving the impact point — an expanding ring, deterministic by construction.
    float vx = 0.0f;
    float vz = 0.0f;
    for (std::size_t i = 1; i < 7; ++i) {
        CHECK(out[i].colour == out[0].colour);
        CHECK(out[i].velocity[1] == 0.0f);
        CHECK(out[i].origin == out[0].origin);
        vx += out[i].velocity[0];
        vz += out[i].velocity[2];
    }
    CHECK(std::abs(vx) < 0.01f);
    CHECK(std::abs(vz) < 0.01f);
}

TEST_CASE("hull damage escalates from wisps to soot and flame, then clears on repair",
          "[effects][damage]") {
    using rm::sim::Mag;
    rm::app::UnitScene scene;
    rm::unitdef::UnitDef def;
    def.collisionRadiusElmos = 3.0f;
    const auto type = scene.catalog.add(&def);
    const auto id = scene.store.spawn({.type = type, .transform = {.y = rm::test::fx(10.0f)},
                                       .health = rm::sim::initialHealth(Mag::fromInt(100))});
    rm::Model model;
    model.boundsMin = {-3, 0, -4};
    model.boundsMax = {3, 4, 4};
    const auto secondAt = [&](int hp) {
        scene.store.health()[id.index].current = Mag::fromInt(hp);
        std::vector<rm::Particle> out;
        for (rm::TickIndex tick = 0; tick < rm::app::gAppTickRate.ticksPerSecond(); ++tick) {
            rm::app::emitDamageEffects(out, scene, id, def, model, {}, tick);
        }
        return out;
    };
    const auto light = secondAt(50);
    const auto heavy = secondAt(25);
    REQUIRE_FALSE(light.empty());
    REQUIRE(heavy.size() > light.size());
    CHECK(heavy.front().colour[3] > light.front().colour[3]);
    CHECK(heavy.front().colour[0] < light.front().colour[0]);
    CHECK(heavy.front().origin[1] > 10.0f);
    CHECK(heavy.front().velocity[1] > 0.0f);
    const auto flame = [](const rm::Particle& p) {
        return p.colour[3] == 0.0f && p.colour[0] > p.colour[1];
    };
    CHECK_FALSE(std::ranges::any_of(heavy, flame));
    scene.store.transforms()[id.index].heading = 32768;
    const auto critical = secondAt(24);
    REQUIRE(std::ranges::any_of(critical, flame));
    CHECK(critical.front().origin[0] == Catch::Approx(-heavy.front().origin[0]));
    CHECK(critical.front().origin[2] == Catch::Approx(-heavy.front().origin[2]));
    CHECK(secondAt(75).empty());
    CHECK(secondAt(0).empty());
    scene.hasWater = true;
    scene.waterLevelElmos = 15.0f;
    CHECK(secondAt(10).empty());
}

TEST_CASE("a death earns a flash, a fireball, smoke and sparks scaled by size", "[effects]") {
    std::vector<rm::Particle> out;
    const Event death{.kind = EventKind::UnitDestroyed, .unit = {7, 2},
                      .at = {rm::test::fx(10.0f), rm::test::fx(0.0f), rm::test::fx(20.0f)}};
    // A smaller, unseen death in the same report must not supply our radius.
    rm::sim::TickReport report;
    report.died.push_back({.ref = {3, 1}, .radiusElmos = rm::test::fx(2.0f)});
    report.died.push_back({.ref = death.unit, .radiusElmos = rm::test::fx(10.0f)});
    CHECK(rm::app::deathRadius(report, {7, 3}) < 10.0f);
    rm::emitCombatEffects(out, {&death, 1}, nullptr, nullptr, 0.0f,
                          [&report](rm::sim::UnitId id) { return rm::app::deathRadius(report, id); });

    REQUIRE(out.size() >= 7);
    // The flash is the brightest and briefest; the fireball shorter-lived than smoke.
    CHECK(out[0].colour == std::array{1.0f, 0.95f, 0.8f, 0.0f});
    CHECK(out[1].colour == std::array{1.0f, 0.55f, 0.2f, 0.0f});
    CHECK(out[2].colour[3] > 0.0f);
    CHECK(out[2].velocity[1] > 0.0f);
    CHECK(out[0].lifetime < out[1].lifetime);
    CHECK(out[1].lifetime < out[2].lifetime);
    // Sizes follow the corpse: flash the widest, all far beyond infantry scale.
    CHECK(out[0].size == Catch::Approx(30.0f));
    CHECK(out[1].size == Catch::Approx(20.0f));
    for (std::size_t i = 4; i < 7; ++i) {
        CHECK(out[i].colour[3] == 0.0f);
    }
    CHECK(std::ranges::any_of(out, [](const auto& fragment) {
        return fragment.acceleration[1] < 0 && fragment.velocity[1] > 0
            && fragment.velocity[1] + fragment.acceleration[1] * fragment.lifetime < 0
            && fragment.velocity[0] != 0 && fragment.colour[3] > 0;
    }));
}

TEST_CASE("a death of unknown size still earns a tank-scale burst", "[effects]") {
    std::vector<rm::Particle> out;
    const Event death{.kind = EventKind::UnitDestroyed};
    rm::emitCombatEffects(out, {&death, 1});
    REQUIRE_FALSE(out.empty());
    CHECK(out[0].size < 30.0f);
}

TEST_CASE("everything else earns nothing here", "[effects]") {
    std::vector<rm::Particle> out;
    const Event built{.kind = EventKind::ConstructionFinished};
    rm::emitCombatEffects(out, {&built, 1});
    CHECK(out.empty());
}

TEST_CASE("a beam earns a hot core and a soft halo per node", "[effects]") {
    std::vector<rm::Particle> out;
    const Event beam{.kind = EventKind::BeamFired,
                     .at = {rm::test::fx(8.0f), rm::test::fx(0.0f), rm::test::fx(0.0f)},
                     .at2 = {rm::test::fx(0.0f), rm::test::fx(0.0f), rm::test::fx(0.0f)}};
    rm::emitCombatEffects(out, {&beam, 1});

    // Eight elmos at four-elmo spacing: three nodes, each a core plus a halo,
    // then the strike spark where it lands.
    REQUIRE(out.size() == 7);
    for (std::size_t node = 0; node < 3; ++node) {
        const rm::Particle& core = out[2 * node];
        const rm::Particle& halo = out[2 * node + 1];
        CHECK(core.colour == std::array{0.55f, 0.75f, 1.0f, 0.0f});
        CHECK(halo.colour[3] == 0.0f);
        CHECK(halo.size > core.size);
        CHECK(halo.colour[0] < core.colour[0]);
        CHECK(halo.origin == core.origin);
        CHECK(halo.lifetime == core.lifetime);
    }
    CHECK(out[6].colour == std::array{0.7f, 0.85f, 1.0f, 0.0f});
}

TEST_CASE("a beam also bursts its authored charge flash", "[effects]") {
    // The loader resolves `UNIT:Label#FxChargeMuzzleFlash` for every weapon
    // (`WeaponVisualLoader.cpp`), but the `BeamFired` branch bursts only the
    // fire flash — the charge emitters never draw on a beam shot.
    rm::WeaponVisuals visuals;
    rm::WeaponMaterial fire;
    fire.emitter = "/effects/emitters/fire_emit.bp";
    rm::WeaponMaterial charge;
    charge.emitter = "/effects/emitters/charge_emit.bp";
    visuals.materials.push_back(fire);
    visuals.materials.push_back(charge);
    visuals.definitions[rm::foldedVisualKey("test_laser:Beam#fxmuzzleflash")] = {0};
    visuals.definitions[rm::foldedVisualKey("test_laser:Beam#fxchargemuzzleflash")] = {1};
    const rm::sim::Event beam{.kind = EventKind::BeamFired,
        .at = {rm::test::fx(8.0f), rm::test::fx(0.0f), rm::test::fx(0.0f)},
        .at2 = {rm::test::fx(0.0f), rm::test::fx(0.0f), rm::test::fx(0.0f)},
        .visualId = "test_laser:Beam"};
    rm::CombatEffectState state;
    std::vector<rm::Particle> out;
    rm::emitCombatEffects(out, std::array{beam}, &visuals, &state);
    const auto has = [&](std::uint32_t id) {
        return std::ranges::any_of(state.bursts,
            [id](const rm::CombatEffectBurst& b) { return b.material == id; });
    };
    CHECK(has(0));
    CHECK(has(1));
}

TEST_CASE("wrecks vent fading smoke and size-dependent secondary blasts at any tick rate",
          "[effects][damage]") {
    const Event death{.kind = EventKind::UnitDestroyed,
                      .at = {rm::test::fx(10.0f), {}, rm::test::fx(20.0f)}};
    const auto aftermath = [&](float radius, int hz) {
        std::vector<rm::Particle> out;
        rm::CombatEffectState state;
        rm::emitCombatEffects(out, {&death, 1}, nullptr, &state, 0.0f,
                              [radius](rm::sim::UnitId) { return radius; });
        out.clear();
        for (int tick = 0; tick < 3 * hz; ++tick) {
            rm::emitCombatEffects(out, {}, nullptr, &state, 1.0f / static_cast<float>(hz));
            if (tick < hz / 4) {
                CHECK(std::ranges::none_of(out, [](const auto& p) { return p.colour[3] == 0; }));
            }
        }
        CHECK(state.plumes.empty());
        return out;
    };
    const auto small = aftermath(2.0f, 10);
    REQUIRE_FALSE(small.empty());
    CHECK(std::ranges::all_of(small, [](const auto& p) {
        return p.colour[3] > 0 && p.velocity[1] > 0 && p.growth > 0;
    }));
    CHECK(small.back().colour[3] < small.front().colour[3]);
    const auto slow = aftermath(10.0f, 5);
    const auto fast = aftermath(10.0f, 50);
    REQUIRE(slow.size() == fast.size());
    std::vector<std::array<float, 3>> blasts;
    for (std::size_t i = 0; i < slow.size(); ++i) {
        CHECK(slow[i].origin == fast[i].origin);
        CHECK(slow[i].colour == fast[i].colour);
        if (slow[i].colour[3] == 0.0f) blasts.push_back(slow[i].origin);
    }
    REQUIRE(blasts.size() == 2);
    CHECK(blasts.front() != blasts.back());
}
