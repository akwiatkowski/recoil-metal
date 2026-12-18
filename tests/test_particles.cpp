// Dust behind moving units. The GPU decides where a particle IS — origin plus
// velocity times age — so what can be tested here is everything else: that the
// rate does not depend on the frame rate, that expired particles go, that a
// stationary unit makes none, and that the cap holds.
#include "core/scene/Particles.hpp"
#include "core/scene/CombatEffects.hpp"
#include "support/RetailInstall.hpp"
#include "core/scene/WeaponVisuals.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <unistd.h>

using Catch::Approx;

namespace {

[[nodiscard]] rm::HeightField flatField(int squares, std::uint16_t raw = 0) {
    rm::HeightField field;
    field.squaresX = squares;
    field.squaresZ = squares;
    field.baseHeight = 0.0f;
    field.heightScale = 0.0625f;
    const auto n = static_cast<std::size_t>(squares + 1);
    field.raw.assign(n * n, raw);
    return field;
}

[[nodiscard]] rm::DustEmitter movingAt(float topSpeed) {
    return rm::DustEmitter{.position = {100.0f, 0.0f, 100.0f},
                           .moving = true,
                           .topSpeedElmosPerSecond = topSpeed,
                           .radiusElmos = 10.0f};
}

/// A unit that CAN move fast and currently is not — the case that cost a bug.
[[nodiscard]] rm::DustEmitter parked() {
    return rm::DustEmitter{.position = {100.0f, 0.0f, 100.0f},
                           .moving = false,
                           .topSpeedElmosPerSecond = 40.0f,
                           .radiusElmos = 10.0f};
}

/// One second of emission at 60 Hz, so the per-frame debt has to carry.
void emitForOneSecond(std::vector<rm::Particle>& particles,
                      std::span<const rm::DustEmitter> emitters, const rm::HeightField& field,
                      float& debt, std::uint32_t& seed) {
    for (int frame = 0; frame < 60; ++frame) {
        rm::emitDust(particles, emitters, field, 1.0f / 60.0f, debt, seed);
    }
}

} // namespace

TEST_CASE("a moving unit emits dust at its stated rate, whatever the frame rate") {
    // The reason emitDust carries a fractional debt at all. At 60 Hz and 12 puffs
    // a second each frame owes 0.2 of a puff; truncate that and the answer is
    // zero, forever.
    const rm::HeightField field = flatField(64);
    const std::vector<rm::DustEmitter> emitters{movingAt(20.0f)};

    std::vector<rm::Particle> fast;
    float fastDebt = 0.0f;
    std::uint32_t fastSeed = 1u;
    emitForOneSecond(fast, emitters, field, fastDebt, fastSeed);

    // The same second in four long frames instead of sixty short ones.
    std::vector<rm::Particle> slow;
    float slowDebt = 0.0f;
    std::uint32_t slowSeed = 1u;
    for (int frame = 0; frame < 4; ++frame) {
        rm::emitDust(slow, emitters, field, 0.25f, slowDebt, slowSeed);
    }

    CHECK(fast.size() == Approx(static_cast<double>(rm::kDustPerSecond)).margin(2.0));
    CHECK(slow.size() == Approx(static_cast<double>(rm::kDustPerSecond)).margin(2.0));
}

TEST_CASE("a unit barely moving raises no dust") {
    // A unit jostled by a crowd, or oscillating a fraction of an elmo against a
    // collision, would otherwise smoke as though it were driving.
    const rm::HeightField field = flatField(64);
    const std::vector<rm::DustEmitter> emitters{movingAt(rm::kDustSpeedThreshold - 0.1f)};

    std::vector<rm::Particle> particles;
    float debt = 0.0f;
    std::uint32_t seed = 1u;
    emitForOneSecond(particles, emitters, field, debt, seed);

    CHECK(particles.empty());
}

TEST_CASE("a squad that stops and starts does not exhale the pause") {
    // The debt is cleared while nothing moves rather than banked. Otherwise a
    // minute of standing still is a minute of dust in the frame it moves again.
    const rm::HeightField field = flatField(64);
    const std::vector<rm::DustEmitter> still{parked()};
    const std::vector<rm::DustEmitter> moving{movingAt(20.0f)};

    std::vector<rm::Particle> particles;
    float debt = 0.0f;
    std::uint32_t seed = 1u;

    for (int frame = 0; frame < 600; ++frame) {  // ten seconds parked
        rm::emitDust(particles, still, field, 1.0f / 60.0f, debt, seed);
    }
    REQUIRE(particles.empty());

    rm::emitDust(particles, moving, field, 1.0f / 60.0f, debt, seed);
    CHECK(particles.size() <= 1);
}

TEST_CASE("dust is born on the ground under the point it comes from, not under the unit") {
    // A wide unit on a slope throws dust from under all of it, and a puff from its
    // downhill edge placed at the unit's own height would hang in the air.
    rm::HeightField field = flatField(64);
    const auto n = static_cast<std::size_t>(65);
    for (std::size_t z = 0; z < n; ++z) {
        for (std::size_t x = 0; x < n; ++x) {
            field.raw[z * n + x] = static_cast<std::uint16_t>(x * 300);
        }
    }

    std::vector<rm::Particle> particles;
    float debt = 0.0f;
    std::uint32_t seed = 7u;
    const std::vector<rm::DustEmitter> emitters{movingAt(20.0f)};
    emitForOneSecond(particles, emitters, field, debt, seed);
    REQUIRE(particles.size() > 4);

    for (const rm::Particle& particle : particles) {
        INFO("at x " << particle.origin[0]);
        CHECK(particle.origin[1]
              == Approx(field.heightAtWorld(particle.origin[0], particle.origin[2])
                        + rm::kDustLiftElmos));
    }

    // ...and the ramp is steep enough that they are not all at one height, which
    // is what makes the check above mean something.
    float lowest = particles.front().origin[1];
    float highest = lowest;
    for (const rm::Particle& particle : particles) {
        lowest = std::min(lowest, particle.origin[1]);
        highest = std::max(highest, particle.origin[1]);
    }
    CHECK(highest > lowest);
}

TEST_CASE("dust is born premultiplied, so one blend state serves it and a spark") {
    const rm::HeightField field = flatField(64);
    std::vector<rm::Particle> particles;
    float debt = 0.0f;
    std::uint32_t seed = 3u;
    const std::vector<rm::DustEmitter> emitters{movingAt(20.0f)};
    emitForOneSecond(particles, emitters, field, debt, seed);
    REQUIRE_FALSE(particles.empty());

    const rm::Particle& particle = particles.front();
    // Premultiplied means no channel exceeds alpha. A straight-alpha colour of
    // (0.78, 0.73, 0.64, 0.22) would fail this on every channel, and would render
    // as a bright grey card rather than as haze.
    CHECK(particle.colour[0] <= particle.colour[3]);
    CHECK(particle.colour[1] <= particle.colour[3]);
    CHECK(particle.colour[2] <= particle.colour[3]);
    CHECK(particle.colour[3] > 0.0f);
}

TEST_CASE("animated particles keep their frame count separate from the chosen strip",
          "[particles][weapon-visuals]") {
    const auto root = std::filesystem::temp_directory_path()
                    / ("rm_particle_atlas-" + std::to_string(getpid()));
    std::filesystem::create_directories(root);
    // 8x4 DXT1: two blocks, enough for four columns and two rows of 2x2 sprites.
    std::array<char, rm::dds::kDataOffset + 16> dds{};
    std::copy_n("DDS ", 4, dds.begin());
    dds[4] = 124;
    dds[12] = 4;
    dds[16] = 8;
    dds[76] = 32;
    dds[80] = 4;
    std::copy_n("DXT1", 4, dds.begin() + 84);
    std::ofstream(root / "atlas.dds", std::ios::binary)
        .write(dds.data(), static_cast<std::streamsize>(dds.size()));
    std::ofstream(root / "animated.bp") << R"(
        EmitterBlueprint {
            Texture = [[/atlas.dds]], TextureFramecount = 4, TextureStripcount = 2,
            FrameRateCurve = { Keys = { { x = 0, y = 8 }, { x = 1, y = 16 } } },
            TextureSelectionCurve = { Keys = { { x = 0, y = 0.75 } } },
        })";
    std::ofstream(root / "single.bp") << R"(
        EmitterBlueprint { Texture = [[/atlas.dds]], TextureFramecount = 0, TextureStripcount = 99 })";
    rm::vfs::Vfs content;
    content.mountDirectory(root);
    rm::WeaponVisuals visuals;
    const std::array<std::string, 2> paths{"/animated.bp", "/single.bp"};
    rm::loadWeaponMaterials(visuals, content, "atlas", paths);
    std::filesystem::remove_all(root);

    REQUIRE(visuals.materials.size() == 2);
    const auto& animated = visuals.materials.front();
    CHECK(animated.frames == 4);
    CHECK(animated.strips == 2);
    std::uint32_t seed = 42;
    const auto particle = rm::makeWeaponParticle(animated, 0, 0.5f, {}, seed);
    CHECK(particle.animation[0] == Approx(12.0f));
    CHECK(particle.animation[1] == Approx(0.75f));
    CHECK(visuals.materials.back().frames == 1);
    CHECK(visuals.materials.back().strips == 4); // no sub-texel strips
}

TEST_CASE("particles age and then go") {
    std::vector<rm::Particle> particles{
        rm::Particle{.origin = {0.0f, 0.0f, 0.0f}, .age = 0.0f, .velocity = {}, .lifetime = 1.0f,
                     .colour = {}, .size = 1.0f, .growth = 0.0f},
        rm::Particle{.origin = {1.0f, 0.0f, 0.0f}, .age = 0.0f, .velocity = {}, .lifetime = 3.0f,
                     .colour = {}, .size = 1.0f, .growth = 0.0f},
    };

    rm::advanceParticles(particles, 0.5f);
    REQUIRE(particles.size() == 2);
    CHECK(particles[0].age == Approx(0.5f));

    // The first one's time is up; the second's is not.
    rm::advanceParticles(particles, 0.6f);
    REQUIRE(particles.size() == 1);
    CHECK(particles.front().lifetime == Approx(3.0f));

    rm::advanceParticles(particles, 10.0f);
    CHECK(particles.empty());
}

TEST_CASE("the particle cap drops new dust rather than growing the buffer") {
    // The buffer cannot be resized while the GPU may be reading it, so the cap is
    // a real limit rather than a hint.
    const rm::HeightField field = flatField(256);
    std::vector<rm::DustEmitter> emitters;
    for (int i = 0; i < 400; ++i) {
        emitters.push_back(movingAt(40.0f));
    }

    std::vector<rm::Particle> particles;
    float debt = 0.0f;
    std::uint32_t seed = 5u;
    for (int frame = 0; frame < 600; ++frame) {
        rm::emitDust(particles, emitters, field, 1.0f / 60.0f, debt, seed);
    }

    CHECK(particles.size() == rm::kMaxParticles);
}

TEST_CASE("emission is deterministic for a seed") {
    // Same rule as the unit scatter: a screenshot that changes between runs is
    // hard to compare, and a benchmark whose scene changes is not a benchmark.
    const rm::HeightField field = flatField(64);
    const std::vector<rm::DustEmitter> emitters{movingAt(20.0f)};

    const auto run = [&] {
        std::vector<rm::Particle> particles;
        float debt = 0.0f;
        std::uint32_t seed = 99u;
        emitForOneSecond(particles, emitters, field, debt, seed);
        return particles;
    };

    const std::vector<rm::Particle> first = run();
    const std::vector<rm::Particle> second = run();

    REQUIRE(first.size() == second.size());
    for (std::size_t i = 0; i < first.size(); ++i) {
        CHECK(first[i].origin[0] == Approx(second[i].origin[0]));
        CHECK(first[i].velocity[1] == Approx(second[i].velocity[1]));
    }
}

TEST_CASE("dust is born just clear of the ground, so it can win a depth test") {
    // The lift is load-bearing, and its absence is the most silent failure in this
    // whole system: a puff born exactly on the surface is coplanar with the terrain
    // already drawn there, the particle pass is depth-tested, and it loses. The
    // draw is still issued, the count is still right, and nothing appears — which
    // reads as the feature not working rather than as a depth-test result.
    const rm::HeightField field = flatField(64, 1000);
    std::vector<rm::Particle> particles;
    float debt = 0.0f;
    std::uint32_t seed = 11u;
    const std::vector<rm::DustEmitter> emitters{movingAt(20.0f)};
    emitForOneSecond(particles, emitters, field, debt, seed);
    REQUIRE_FALSE(particles.empty());

    const float ground = 1000.0f * 0.0625f;
    for (const rm::Particle& particle : particles) {
        CHECK(particle.origin[1] > ground);
        // ...and not by enough to read as hovering: well under a heightmap square.
        CHECK(particle.origin[1] - ground < 8.0f);
    }
}

TEST_CASE("a unit that CAN move fast but is parked raises nothing") {
    // The bug this replaces: MoveState::speedElmosPerSecond is a unit's TOP speed,
    // a capability it carries whether or not it has anywhere to be, and gating on
    // it made every stationary unit smoke. The giveaway was a scene reporting 840
    // particles after 0 of 60 units had found a route anywhere.
    const rm::HeightField field = flatField(64);
    const std::vector<rm::DustEmitter> emitters{parked(), parked(), parked()};

    std::vector<rm::Particle> particles;
    float debt = 0.0f;
    std::uint32_t seed = 13u;
    emitForOneSecond(particles, emitters, field, debt, seed);

    CHECK(particles.empty());
}

TEST_CASE("a unit under way but too slow to throw grit raises nothing either") {
    const rm::HeightField field = flatField(64);
    const std::vector<rm::DustEmitter> emitters{movingAt(rm::kDustSpeedThreshold - 0.1f)};

    std::vector<rm::Particle> particles;
    float debt = 0.0f;
    std::uint32_t seed = 17u;
    emitForOneSecond(particles, emitters, field, debt, seed);

    CHECK(particles.empty());
}

namespace {

[[nodiscard]] rm::Particle flashAt(std::array<float, 3> origin, float size, float brightness,
                                   float age = 0.0f) {
    return rm::Particle{.origin = origin,
                        .age = age,
                        .velocity = {2.0f, 0.0f, 0.0f},
                        .lifetime = 1.0f,
                        .colour = {brightness, brightness * 0.8f, brightness * 0.5f, 0.0f},
                        .size = size};
}

} // namespace

TEST_CASE("authored impact light follows the selected additive ramp, not smoke or trails",
          "[blast][effects]") {
    rm::WeaponVisuals visuals;
    auto& flash = visuals.materials.emplace_back();
    flash.blend = rm::EffectBlend::Add;
    flash.emitRate.keys = {{0, 5, 0}};
    flash.particleLifetime.keys = {{0, 1, 0}};
    flash.startSize.keys = flash.endSize.keys = {{0, 1, 0}};
    flash.rampSelection.keys = {{0, 0.75f, 0}};
    // The top strip is orange, the chosen bottom strip is blue.
    flash.ramp = {.width = 1, .height = 2, .mipLevels = 1, .format = rm::dds::Format::Bgra8,
                  .data = {std::byte{0}, std::byte{96}, std::byte{255}, std::byte{255},
                           std::byte{255}, std::byte{64}, std::byte{0}, std::byte{255}}};
    visuals.materials.push_back(flash);
    visuals.materials.back().startSize.keys = {{0, 2, 0}};
    visuals.materials.push_back(visuals.materials.back());
    visuals.materials.back().startSize.keys = {{0, 8, 0}};
    visuals.materials.back().blend = rm::EffectBlend::Alpha;
    visuals.definitions["bolt#fximpactland"] = {0, 1, 2};
    visuals.scales["bolt#fximpactland"] = 0.5f;
    visuals.definitions["bolt#fximpactunit"] = {};
    std::vector<rm::Particle> hits;
    rm::sim::Event hit{.kind = rm::sim::EventKind::ProjectileImpact,
                       .impactType = rm::sim::ImpactType::Terrain, .visualId = "bolt"};
    rm::emitCombatEffects(hits, {&hit, 1}, &visuals);
    // A ribbon's zero alpha is not the procedural additive convention.
    hits.push_back(rm::Particle{.colour = {1, 1, 1, 0}, .size = 200, .material = 0, .flags = 2});
    const auto lights = rm::selectBlastLights(hits);
    CHECK(lights[0].radius == Approx(64.f));  // wider layer, scaled to 16 elmos
    CHECK(lights[0].colour[2] == Approx(1.f));
    CHECK(lights[0].colour[0] == Approx(0.f));
    CHECK(lights[1].intensity == 0.f);
    hits.clear();
    hit.impactType = rm::sim::ImpactType::Unit;
    rm::emitCombatEffects(hits, {&hit, 1}, &visuals);
    CHECK(hits.empty());
    hit.impactType = rm::sim::ImpactType::Terrain;
    visuals.materials[0].lodCutoffElmos = visuals.materials[1].lodCutoffElmos = 10.f;
    const std::array eye{20.f, 0.f, 0.f};
    rm::emitCombatEffects(hits, {&hit, 1}, &visuals, nullptr, 0.1f, {}, {}, {}, &eye);
    CHECK(rm::selectBlastLights(hits)[0].intensity == 0.f);
}

TEST_CASE("mounted Gauss and Disruptor hit ramps cast different light", "[blast][corpus]") {
    const auto root = rm::test::retailInstall() / "gamedata";
    if (!std::filesystem::exists(root / "effects.scd")) SKIP("retail effects unavailable");
    rm::vfs::Vfs content;
    REQUIRE(content.mountArchive(root / "effects.scd"));
    REQUIRE(content.mountArchive(root / "textures.scd"));
    rm::WeaponVisuals visuals;
    const std::array<std::string, 1> gauss{"/effects/emitters/gauss_cannon_hit_01_emit.bp"};
    const std::array<std::string, 1> disruptor{"/effects/emitters/adisruptor_hit_01_emit.bp"};
    rm::loadWeaponMaterials(visuals, content, "gauss#FxImpactLand", gauss);
    rm::loadWeaponMaterials(visuals, content, "disruptor#FxImpactLand", disruptor);
    REQUIRE(visuals.unavailable.empty());
    rm::sim::Event hit{.kind = rm::sim::EventKind::ProjectileImpact,
                       .impactType = rm::sim::ImpactType::Terrain, .visualId = "gauss"};
    std::vector<rm::Particle> hits;
    rm::emitCombatEffects(hits, {&hit, 1}, &visuals);
    const auto warm = rm::selectBlastLights(hits)[0];
    CHECK(warm.colour[0] > warm.colour[2]);
    hits.clear();
    hit.visualId = "disruptor";
    rm::emitCombatEffects(hits, {&hit, 1}, &visuals);
    const auto cool = rm::selectBlastLights(hits)[0];
    CHECK(cool.colour[2] > cool.colour[0]);
    CHECK(warm.radius > cool.radius);
}

TEST_CASE("unknown artillery lit footprint grows with blast radius", "[blast][effects]") {
    rm::sim::Event hit{.kind = rm::sim::EventKind::ProjectileImpact,
                       .impactType = rm::sim::ImpactType::Terrain};
    std::vector<rm::Particle> hits;
    rm::emitCombatEffects(hits, {&hit, 1});
    const float direct = rm::selectBlastLights(hits)[0].radius;
    hits.clear();
    hit.blastRadiusElmos = rm::sim::Fx::fromInt(12);
    rm::emitCombatEffects(hits, {&hit, 1});
    CHECK(rm::selectBlastLights(hits)[0].radius > direct);
}

TEST_CASE("the brightest additive flashes become lights, dust never does", "[blast]") {
    const std::vector<rm::Particle> particles{
        flashAt({0.0f, 0.0f, 0.0f}, 30.0f, 1.0f),
        flashAt({100.0f, 0.0f, 0.0f}, 20.0f, 1.0f),
        flashAt({200.0f, 0.0f, 0.0f}, 10.0f, 1.0f),
        flashAt({300.0f, 0.0f, 0.0f}, 5.0f, 1.0f),
        // Blended smoke, however large: it obscures light, it does not cast it.
        rm::Particle{.origin = {400.0f, 0.0f, 0.0f},
                     .lifetime = 2.0f,
                     .colour = {0.2f, 0.2f, 0.2f, 0.5f},
                     .size = 100.0f},
    };
    const auto lights = rm::selectBlastLights(particles);
    // Three slots: the three largest flashes, brightest first.
    CHECK(lights[0].intensity > 0.0f);
    CHECK(lights[0].position[0] == Approx(0.0f));
    CHECK(lights[1].position[0] == Approx(100.0f));
    CHECK(lights[2].position[0] == Approx(200.0f));
    // Reach follows size; colour follows the flash.
    CHECK(lights[0].radius > lights[2].radius);
    CHECK(lights[0].colour[0] == Approx(1.0f));
}

TEST_CASE("a fading flash yields its light to a brighter growing spark", "[blast]") {
    std::array particles{
        flashAt({1, 0, 0}, 100, 1, 0.99f),
        flashAt({2, 0, 0}, 10, 1),
        flashAt({3, 0, 0}, 9, 1),
        flashAt({4, 0, 0}, 0, 1, 0.5f),
    };
    particles.back().growth = 60.0f;
    const auto lights = rm::selectBlastLights(particles);
    // At half-life the spark spans 30 elmos and shines at half strength.
    CHECK(lights[0].position[0] == Approx(5.0f));
    CHECK(lights[0].radius == Approx(120.0f));
    CHECK(lights[0].intensity == Approx(0.5f));
    CHECK(lights[1].position[0] == Approx(2.0f));
    CHECK(lights[2].position[0] == Approx(3.0f));
}

TEST_CASE("lights ride their flash and fade as it dies", "[blast]") {
    const std::vector<rm::Particle> particles{
        flashAt({10.0f, 0.0f, 0.0f}, 20.0f, 1.0f, /*age=*/0.5f),
    };
    const auto lights = rm::selectBlastLights(particles);
    // Same arithmetic the vertex shader does: origin + velocity × age.
    CHECK(lights[0].position[0] == Approx(11.0f));
    // Half the life gone: half the intensity.
    CHECK(lights[0].intensity == Approx(0.5f));
    CHECK(lights[1].intensity == 0.0f);
    CHECK(lights[2].intensity == 0.0f);
}
