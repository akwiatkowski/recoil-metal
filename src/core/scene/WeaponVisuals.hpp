#pragma once

#include "core/scene/Particles.hpp"
#include "core/texture/Dds.hpp"
#include "core/vfs/Vfs.hpp"

#include <map>
#include <set>
#include <string>
#include <string_view>

namespace rm {

// Retail EmitterBlueprint/TrailBlueprint/BeamBlueprint use the same numeric modes.
enum class EffectBlend : std::uint32_t {
    Alpha, ModulateInverse, Modulate2xInverse, Add, Premultiplied, Refract,
};

struct EffectCurve {
    float range = 1;
    std::vector<std::array<float, 3>> keys; // time, value, random range
    /// Phase is the fraction of the emitter cycle; random is uniform in [0,1].
    [[nodiscard]] float sample(float phase, float random = 0.5f) const;
    [[nodiscard]] float integral(float phase) const;
};

struct WeaponMaterial {
    std::string emitter;
    dds::Texture texture;
    dds::Texture ramp;
    float width = 0;
    float length = 0;
    EffectBlend blend = EffectBlend::Alpha;
    float emitterLifetime = -1; // seconds; negative means until its owner stops
    float repeatTime = 1;
    float sortOrder = 0;
    EffectCurve emitRate, particleLifetime, startSize, endSize;
    EffectCurve initialRotation, rotationRate, frameRate, textureSelection, rampSelection;
    EffectCurve velocity, spawnRadius;
    std::array<EffectCurve, 3> direction, acceleration, position;
    bool gravity = false;
    bool flat = false;
    /// `ParticleResistance` + `ResistanceCurve` (retail `EmitterBlueprint`):
    /// velocity-proportional drag sampled over the emitter cycle. False on
    // 1930 of 2724 shipped emitters; true with an authored curve on 256
    // (e.g. `aeon_being_built_ambient_03_emit.bp` at 0.018), zero curve when
    // the flag is set without one.
    EffectCurve resistanceCurve;
    bool resistance = false;
    /// `AlignRotation` (retail `EmitterBlueprint`, documented in FAF's
    /// `engine/Core/Blueprints/EmitterBlueprint.lua` as "Align the rotation
    /// of the particle with direction?"): the birth sprite's long axis
    /// faces its birth velocity. True on 332 of 2923 shipped emitters
    /// (e.g. `watersplash_m.bp`).
    bool alignRotation = false;
    /// `OnlyEmitOnWater` / `SnapToWaterline` (retail `EmitterBlueprint`):
    /// water-gated emission. 891 of 2724 shipped emitters snap their origin
    /// to the waterline (e.g. `seraphim_lancer_missile_hit_02_flat`); 15 emit
    /// only on water (e.g. `cannon_muzzle_water_shock_01_emit.bp`).
    bool onlyEmitOnWater = false;
    bool snapToWaterline = false;
    /// `LODCutoff` (retail `EmitterBlueprint`, FAF
    /// `engine/Core/Blueprints/EmitterBlueprint.lua`: "Distance at which
    /// emission cuts out"), in elmos — game units times the same 8-elmos-per-ogrid
    /// scale the prop LODs use (`PropBlueprint.cpp`). Zero means unauthored:
    float lodCutoffElmos = 0.0f;

    /// A TrailBlueprint: drawn as a ribbon over the projectile's recorded path by
    /// ProjectileTrails, not as one straight strip. `length` is its TrailLength in elmos.
    bool ribbon = false;
    bool localVelocity = false;
    bool localAcceleration = false;
    std::uint32_t frames = 1, strips = 1;
    // Same layout as WeaponMaterialIn in the shader: tints, then ramp/beam/repeat/scroll.
    std::array<float, 4> startColour{1,1,1,1};
    std::array<float, 4> endColour{1,1,1,1};
    std::array<float, 4> sampling{0,0,1,0};
};

/// Projectile.lua's separate GetTerrainEffects channel: impact class from the
/// projectile blueprint, emitter scale from Display.ImpactEffects.Scale.
struct TerrainImpactSpec {
    std::string kind;
    float scale = 1.0f;
};

/// Presentation-only definitions. Keys are projectile blueprint paths or UNIT:WeaponLabel
/// for beams without a projectile. No inference from faction colours or ballistic arcs.
struct WeaponVisuals {
    std::vector<WeaponMaterial> materials;
    std::map<std::string, std::vector<std::uint32_t>, std::less<>> definitions;
    /// Lua queries with a resolved class, including empty lists. Missing weapon labels
    /// suppress the generic flash too, but have no entry here (scale() still returns 1).
    std::map<std::string, float, std::less<>> scales;
    /// Keyed by projectile blueprint path; `definitions` also holds
    /// "terrain:<kind>:<TypeCode>" emitter lists from TerrainTypes.lua.
    std::map<std::string, TerrainImpactSpec, std::less<>> terrainImpact;
    std::vector<std::string> unavailable;
    /// Definitions drawn as an original mesh (case-folded projectile keys). The app loads
    /// and draws those through the unit pipeline; the bolt strip stays out of their way.
    std::set<std::string, std::less<>> meshed;

    [[nodiscard]] std::span<const std::uint32_t> find(std::string_view key) const;
    [[nodiscard]] float scale(std::string_view key) const;
    [[nodiscard]] bool contains(std::string_view key) const;
    [[nodiscard]] bool hasMesh(std::string_view key) const;
};

/// The case-folded form every key is stored under.
[[nodiscard]] std::string foldedVisualKey(std::string_view key);

/// Execute original script declarations, then load their original emitter/DDS data.
/// Missing content is reported in unavailable; unknown weapons keep the generic fallback.
[[nodiscard]] WeaponVisuals loadWeaponVisuals(const vfs::Vfs& content);
void loadWeaponMaterials(WeaponVisuals& result, const vfs::Vfs& content,
    std::string_view key, std::span<const std::string> emitters);

/// Sample emitter curves at birth. Random state belongs to presentation, never simulation.
[[nodiscard]] Particle makeWeaponParticle(const WeaponMaterial& material, std::uint32_t id,
    float phase, std::array<float, 3> position, std::uint32_t& seed);

void emitWeaponParticles(std::vector<Particle>& out, const WeaponMaterial& material,
    std::uint32_t id, std::array<float, 3> from, std::array<float, 3> to,
    float begin, float end, std::uint32_t seed, std::array<float,3> direction = {},
    bool initial = true);

/// A camera-facing bolt or beam strip. Direction and length are independent of motion.
/// Ribbon materials are drawn as straight strips only when `straightRibbons` is set — the
/// gallery's preview; the live path leaves them to ProjectileTrails.
void appendWeaponVisual(std::vector<Particle>& out, const WeaponVisuals& visuals,
    std::string_view key, std::array<float, 3> from, std::array<float, 3> to,
    float elmosPerPoint, bool beam = false, float duration = 0.25f, bool previewEmitters = true,
    bool straightRibbons = true);

} // namespace rm
