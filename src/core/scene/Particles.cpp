#include "core/scene/Particles.hpp"
#include "core/scene/WeaponVisuals.hpp"

#include <algorithm>
#include <cmath>

namespace rm {
namespace {

/// The dust's own colours and shape. Named rather than inline so the numbers are
/// somewhere a change can be reasoned about, and so it is clear how few there are.
///
/// Dust is pale, translucent and short-lived. It rises slightly — the puff is
/// disturbed air as much as thrown grit — and swells as it disperses, which is what
/// makes it read as a cloud rather than a moving dot.
constexpr float kDustLifetimeSeconds = 1.1f;
constexpr float kDustRiseElmosPerSecond = 5.0f;
constexpr float kDustSpreadElmosPerSecond = 3.5f;
constexpr float kDustGrowthElmosPerSecond = 12.0f;

/// Peak opacity. Low, because dust is many overlapping puffs and each one carrying
/// much alpha turns a moving squad into fog.
constexpr float kDustAlpha = 0.30f;

/// A dry, slightly warm grey. Not the ground's own colour, which would need
/// sampling the terrain texture from the CPU; a neutral pale tone reads as dust
/// over every stratum in both games' palettes.
constexpr std::array<float, 3> kDustColour{{0.80f, 0.75f, 0.66f}};

/// xorshift32. A named generator rather than std::mt19937 because this needs a
/// dozen bits of jitter per particle, not statistical quality, and because the
/// state is one uint32 the caller can hold and hand back — which is what makes the
/// whole system deterministic without a global.
[[nodiscard]] std::uint32_t nextRandom(std::uint32_t& state) noexcept {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

/// A float in [-1, 1).
[[nodiscard]] float jitter(std::uint32_t& state) noexcept {
    // 24 bits, which is the mantissa a float actually has.
    const auto bits = static_cast<float>(nextRandom(state) >> 8);
    return bits / 8388608.0f - 1.0f;
}

// A single sample from a DDS ramp, not a decompression of the texture. Retail
// gauss_cannon_hit_01 uses BC3 white-orange; hit_02 and hit_05 use BGRA8.
[[nodiscard]] std::array<float, 4> rampTexel(const dds::Texture& ramp, int x, int y) noexcept {
    const auto* bytes = reinterpret_cast<const unsigned char*>(ramp.data.data());
    if (ramp.format == dds::Format::Bgra8) {
        const auto* pixel = bytes + static_cast<std::size_t>(y) * ramp.mipBytesPerRow(0) + x * 4;
        return {pixel[2] / 255.f, pixel[1] / 255.f, pixel[0] / 255.f, pixel[3] / 255.f};
    }
    const auto* block = bytes + static_cast<std::size_t>(y / 4) * ramp.mipBytesPerRow(0)
                              + static_cast<std::size_t>(x / 4) * dds::bytesPerBlock(ramp.format);
    const int texel = (y % 4) * 4 + x % 4;
    float alpha = 1.0f;
    if (ramp.format == dds::Format::Bc3) {
        const int offset = 3 * texel;
        const auto* pair = block + 2 + offset / 8;
        const int code = ((pair[0] | (pair[1] << 8)) >> (offset % 8)) & 7;
        const int steps = block[0] > block[1] ? 7 : 5;
        if (code < 2) alpha = block[code] / 255.f;
        else if (code > steps) alpha = code == 7 ? 1.f : 0.f;
        else alpha = std::lerp(block[0] / 255.f, block[1] / 255.f,
                               static_cast<float>(code - 1) / static_cast<float>(steps));
    } else if (ramp.format == dds::Format::Bc2) {
        alpha = ((block[texel / 2] >> (4 * (texel % 2))) & 15) / 15.f;
    }
    const auto* rgb = block + (ramp.format == dds::Format::Bc1 ? 0 : 8);
    const int first = rgb[0] | (rgb[1] << 8);
    const int last = rgb[2] | (rgb[3] << 8);
    const int code = (rgb[4 + texel / 4] >> (2 * (texel % 4))) & 3;
    const bool three = ramp.format == dds::Format::Bc1 && first <= last;
    if (three && code == 3) return {};
    const float weight = code < 2 ? static_cast<float>(code)
                                 : three ? 0.5f : static_cast<float>(code - 1) / 3.f;
    return {std::lerp((first >> 11) / 31.f, (last >> 11) / 31.f, weight),
            std::lerp(((first >> 5) & 63) / 63.f, ((last >> 5) & 63) / 63.f, weight),
            std::lerp((first & 31) / 31.f, (last & 31) / 31.f, weight), alpha};
}

} // namespace

void setImpactLight(Particle& particle, const WeaponMaterial& material) noexcept {
    // The ramp's ends are often transparent. Integrate the bright middle
    // of the chosen row once at birth; the light then fades with the sprite.
    std::array<float, 3> energy{1, 1, 1};
    const auto& ramp = material.ramp;
    if (!ramp.data.empty()) {
        energy = {};
        const int row = std::clamp(static_cast<int>(particle.animation[2] * static_cast<float>(ramp.height)),
                                   0, ramp.height - 1);
        for (int step = 1; step <= 3; ++step) {
            const auto sample = rampTexel(ramp, step * ramp.width / 4, row);
            for (std::size_t c = 0; c < 3; ++c) energy[c] += sample[c] * sample[3] / 3.f;
        }
    }
    const float opacity = (material.startColour[3] + material.endColour[3]) * 0.5f;
    for (std::size_t c = 0; c < 3; ++c) {
        const float tint = (material.startColour[c] + material.endColour[c]) * 0.5f;
        const float channel = std::clamp(energy[c] * tint * opacity, 0.f, 1.f);
        particle.flags |= static_cast<std::uint32_t>(channel * 255.f + 0.5f) << (8 * (c + 1));
    }
}

void advanceParticles(std::vector<Particle>& particles, float seconds) {
    if (seconds < 0.0f) {
        return;  // a clock that went backwards is not this function's business
    }

    for (Particle& particle : particles) {
        particle.age += seconds;
    }

    std::erase_if(particles, [](const Particle& particle) {
        return particle.age >= particle.lifetime;
    });
}

std::array<BlastLight, kBlastLightCount>
selectBlastLights(std::span<const Particle> particles) noexcept {
    // Rank by current reach and intensity, not birth size: a dying flash
    // shouldn't keep a new explosion out of the three light slots.
    struct Candidate {
        float score = 0.0f;
        float size = 0.0f;
        float intensity = 0.0f;
        std::size_t index = 0;
        std::array<float, 3> colour{};
    };
    std::array<Candidate, kBlastLightCount> best{};
    for (std::size_t i = 0; i < particles.size(); ++i) {
        const Particle& particle = particles[i];
        if (particle.age >= particle.lifetime) continue;
        const bool textured = particle.material != UINT32_MAX;
        std::array<float, 3> colour;
        if (textured) {
            // Trails also carry zero alpha; unlike a procedural flash this
            // says nothing about whether their material emits light.
            if ((particle.flags >> 8) == 0) continue;
            for (std::size_t c = 0; c < 3; ++c)
                colour[c] = static_cast<float>((particle.flags >> (8 * (c + 1))) & 255u) / 255.f;
        } else {
            if (particle.colour[3] != 0.f) continue;
            std::copy_n(particle.colour.begin(), 3, colour.begin());
        }
        const float size = particle.size + particle.growth * particle.age;
        const float brightness = std::max({colour[0], colour[1], colour[2]});
        const float intensity = brightness * (1.0f - particle.age / particle.lifetime);
        const float score = size * intensity;
        if (score <= best.back().score) continue;
        // A layered impact can contain several coincident flares. Keep the
        // strongest one rather than blowing out one hit with all three slots.
        if (textured) {
            bool covered = false;
            for (auto& candidate : best) {
                if (candidate.score <= 0.f) break;
                const auto& other = particles[candidate.index];
                if (other.material == UINT32_MAX || other.origin != particle.origin) continue;
                if (score <= candidate.score) covered = true;
                else candidate.score = 0.f;
                break;
            }
            if (covered) continue;
        }
        // Insertion into a sorted top three, shifting down: replacing in place
        // would drop whatever sat below the insertion point.
        for (std::size_t s = 0; s < kBlastLightCount; ++s) {
            if (score > best[s].score) {
                auto next = Candidate{score, size, intensity, i, colour};
                for (; s < kBlastLightCount && next.score > 0.f; ++s) std::swap(best[s], next);
                break;
            }
        }
    }
    std::array<BlastLight, kBlastLightCount> lights{};
    for (std::size_t s = 0; s < kBlastLightCount; ++s) {
        if (best[s].score <= 0.0f) {
            continue;
        }
        const Particle& particle = particles[best[s].index];
        lights[s] = BlastLight{
            .radius = best[s].size * 4.0f,
            .colour = best[s].colour,
            .intensity = best[s].intensity,
        };
        const float t = particle.age;
        const float travel = particle.drag > 0.f ? -std::expm1(-particle.drag * t) / particle.drag : t;
        for (std::size_t c = 0; c < 3; ++c)
            lights[s].position[c] = particle.origin[c] + particle.velocity[c] * travel
                                   + 0.5f * particle.acceleration[c] * t * t;
    }
    return lights;
}

void emitDust(std::vector<Particle>& particles, std::span<const DustEmitter> emitters,
              const HeightField& field, float seconds, float& debt, std::uint32_t& seed) {
    if (seconds <= 0.0f || emitters.empty()) {
        return;
    }

    // How many puffs this frame owes, across all emitters, carried between frames
    // as a fraction. A 60 Hz frame at 12 puffs a second is 0.2 of a puff per
    // moving unit — truncating that to zero every frame would emit nothing at all.
    debt += seconds * kDustPerSecond;
    if (debt < 1.0f) {
        return;
    }

    // Emitters that are actually under way, since the debt is spent among those.
    const auto raisesDust = [](const DustEmitter& emitter) {
        return emitter.moving && emitter.topSpeedElmosPerSecond >= kDustSpeedThreshold;
    };

    std::size_t moving = 0;
    for (const DustEmitter& emitter : emitters) {
        if (raisesDust(emitter)) {
            ++moving;
        }
    }
    if (moving == 0) {
        // Nobody is moving, so nothing is owed. Cleared rather than banked: a
        // squad that stops for a minute and starts again should not exhale a
        // minute's worth of dust in one frame.
        debt = 0.0f;
        return;
    }

    const auto puffsEach = static_cast<int>(debt);
    debt -= static_cast<float>(puffsEach);

    for (const DustEmitter& emitter : emitters) {
        if (!raisesDust(emitter)) {
            continue;
        }

        for (int i = 0; i < puffsEach; ++i) {
            if (particles.size() >= kMaxParticles) {
                return;  // dropped rather than grown — see kMaxParticles
            }

            // Born at ground level under the unit, scattered across its footprint
            // rather than at its centre: a trail from one point is a dotted line,
            // and a wide unit throws dust from under all of it.
            const float spread = emitter.radiusElmos * 0.8f;
            const float x = emitter.position[0] + jitter(seed) * spread;
            const float z = emitter.position[2] + jitter(seed) * spread;

            // Height from the GROUND, not from the unit. A unit on a slope has its
            // origin at the surface under its centre, and dust thrown from the
            // downhill edge of a wide one would otherwise hang in the air.
            const float y = field.heightAtWorld(x, z) + kDustLiftElmos;

            // Faster units throw dust harder, up to a point. Scaled against the
            // threshold rather than an absolute speed, so it does not need to know
            // what a fast unit is.
            const float vigour =
                std::min(2.0f, emitter.topSpeedElmosPerSecond / kDustSpeedThreshold);

            particles.push_back(Particle{
                .origin = {x, y, z},
                .age = 0.0f,
                .velocity = {jitter(seed) * kDustSpreadElmosPerSecond,
                             kDustRiseElmosPerSecond * vigour,
                             jitter(seed) * kDustSpreadElmosPerSecond},
                .lifetime = kDustLifetimeSeconds,
                // Premultiplied: the shader blends these straight over the scene,
                // and an additive particle would carry alpha 0 instead.
                .colour = {kDustColour[0] * kDustAlpha, kDustColour[1] * kDustAlpha,
                           kDustColour[2] * kDustAlpha, kDustAlpha},
                .size = emitter.radiusElmos * 1.3f,
                .growth = kDustGrowthElmosPerSecond,
            });
        }
    }
}



// --- Ambient effects ---------------------------------------------------------
// Every number below is ours. A map states WHERE its lava steams and WHICH effect
// that is, and nothing else; the appearance lives in the engine's Lua. Named
// stand-ins, the same arrangement ADR-018 made for the water and the sky.

namespace {

/// What one ambient effect looks like.
struct AmbientLook {
    std::array<float, 3> colour;
    float alpha;
    float lifetimeSeconds;
    float risePerSecond;      ///< elmos; negative sinks
    float driftPerSecond;     ///< elmos, sideways and random
    float spreadElmos;        ///< how far from the marker a particle is born
    float sizeElmos;
    float growthPerSecond;
    float perSecond;          ///< particles from one marker
};

[[nodiscard]] AmbientLook lookOf(prop::Effect effect) noexcept {
    switch (effect) {
        case prop::Effect::Steam:
            // Rises hard and lives long, because a steam column is the tallest thing
            // any of these make and the one a player would notice from a distance.
            return {{0.86f, 0.84f, 0.82f}, 0.30f, 3.4f, 26.0f, 4.0f, 14.0f, 26.0f, 20.0f, 5.0f};
        case prop::Effect::Mist:
            // Low and slow, hugging the surface: mist that climbed would read as
            // smoke, which is a different weather entirely.
            return {{0.88f, 0.90f, 0.92f}, 0.16f, 5.0f, 2.5f, 6.0f, 34.0f, 44.0f, 14.0f, 3.0f};
        case prop::Effect::Bubbles:
            // Small, fast and tight — bubbles are the one effect whose particles read
            // individually rather than as a cloud, so they barely grow.
            return {{0.80f, 0.90f, 0.95f}, 0.34f, 2.2f, 34.0f, 2.0f, 6.0f, 5.0f, 2.0f, 7.0f};
        case prop::Effect::BlowingSand:
            return {{0.80f, 0.68f, 0.48f}, 0.18f, 3.0f, 4.0f, 30.0f, 26.0f, 30.0f, 26.0f, 6.0f};
        case prop::Effect::BlowingSnow:
            // The same, paler and slower: snow is carried, sand is thrown.
            return {{0.94f, 0.95f, 0.97f}, 0.22f, 4.0f, 2.0f, 22.0f, 30.0f, 24.0f, 20.0f, 6.0f};
        case prop::Effect::None:
            break;
    }
    return {{0.0f, 0.0f, 0.0f}, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
}

} // namespace

void emitAmbient(std::vector<Particle>& particles, std::span<const AmbientEmitter> emitters,
                 float seconds, float& debt, std::uint32_t& seed) {
    if (seconds <= 0.0f || emitters.empty()) {
        return;
    }

    // One rate for the whole set, as the dust does, rather than a debt per effect:
    // the rates differ by less than a factor of two and a map's markers are a
    // handful, so per-effect bookkeeping would be state for nothing.
    debt += seconds * 6.0f;
    if (debt < 1.0f) {
        return;
    }
    const auto each = static_cast<int>(debt);
    debt -= static_cast<float>(each);

    for (const AmbientEmitter& emitter : emitters) {
        const AmbientLook look = lookOf(emitter.effect);
        if (!(look.alpha > 0.0f)) {
            continue;  // an effect this reader does not know
        }

        for (int i = 0; i < each; ++i) {
            if (particles.size() >= kMaxParticles) {
                return;  // dropped rather than grown — see kMaxParticles
            }

            // Scattered across the marker's patch rather than issuing from a point:
            // one of these marks an area of ground, not a nozzle.
            const float x = emitter.position[0] + jitter(seed) * look.spreadElmos;
            const float z = emitter.position[2] + jitter(seed) * look.spreadElmos;
            // Height from the MARKER, not from the ground: bubbles are under the
            // water and mist is on it, and both are placed where the map wants them.
            const float y = emitter.position[1];

            particles.push_back(Particle{
                .origin = {x, y, z},
                .age = 0.0f,
                .velocity = {jitter(seed) * look.driftPerSecond,
                             look.risePerSecond * (0.7f + 0.3f * std::abs(jitter(seed))),
                             jitter(seed) * look.driftPerSecond},
                .lifetime = look.lifetimeSeconds,
                .colour = {look.colour[0] * look.alpha, look.colour[1] * look.alpha,
                           look.colour[2] * look.alpha, look.alpha},
                .size = look.sizeElmos,
                .growth = look.growthPerSecond,
            });
        }
    }
}

} // namespace rm
