#include "core/scene/CombatEffects.hpp"

#include "core/sim/Combat.hpp"

#include <cmath>
#include <algorithm>

namespace rm {
namespace {

/// The flash: one additive particle at the muzzle. Additive — colour with zero alpha, per
/// the Particle contract — because a flash is LIGHT: it brightens what is behind it and
/// obscures nothing, which is also what lets it share the dust's pipeline and draw.
///
/// Short. A muzzle flash that outlives two frames reads as a lamp; at 0.1 seconds it is a
/// glint the eye catches without ever seeing the shape of.
inline constexpr float kFlashLifetime = 0.1f;
inline constexpr float kFlashSize = 7.0f;

/// Per-class flash and recoil smoke for the fallback path — the shots whose weapon
/// authored no `FxMuzzleFlash` bundle. Size is the flash's, smoke counts the puffs
/// drifting back off the muzzle against the shot's own direction: a launch blows
/// back hard, a gun kicks, a rifle barely smokes.
inline constexpr float kGunFlashSize = 13.0f;
inline constexpr float kMissileFlashSize = 5.0f;
inline constexpr float kRecoilSmokeLifetime = 0.5f;
inline constexpr float kMissileSmokeLifetime = 1.1f;

/// The impact: a puff of smoke and a spark. The smoke is ordinary premultiplied grey that
/// drifts up and fades; the spark is the flash's additive cousin, smaller and hotter.
/// The beam: a chain of additive particles along the muzzle-to-strike line, dense enough
/// to read as one bar of light at battle zoom, alive for a quarter second — a pulse, not a
/// lamp. Spacing in elmos decides the particle count, so a long-range beam costs more
/// particles exactly when it is the most visible thing on screen.
inline constexpr float kBeamLifetime = 0.25f;
inline constexpr float kBeamSize = 3.5f;
inline constexpr float kBeamSpacingElmos = 4.0f;

inline constexpr float kPuffLifetime = 0.55f;
inline constexpr float kPuffSize = 5.0f;
inline constexpr float kSparkLifetime = 0.12f;
inline constexpr float kSparkSize = 4.0f;

/// The initial flash, fireball, smoke and flying fragments. A death with no other visual
/// is the common case (most units have no authored death weapon), and silence there
/// reads as a bug — every kill should bloom on screen the way retail's do.
///
/// Sizes in radii, clamped so a scout pops and an experimental does not fill the map.
inline constexpr float kDeathFallbackRadius = 2.0f;
inline constexpr float kDeathFlashLifetime = 0.15f;
inline constexpr float kDeathFireLifetime = 0.45f;
inline constexpr float kDeathSmokeLifetime = 2.5f;
inline constexpr float kPlumePuffsPerSecond = 10.0f;
inline constexpr float kGoldenAngle = 2.39996323f;

// Successive bursts start at the wreck, not at the rising head of the column.
void emitDeathPuff(std::vector<Particle>& into, const DeathPlume& plume, int puff) {
    const float age = static_cast<float>(puff) / kPlumePuffsPerSecond;
    const float heat = 1.0f - age / kPlumeDurationSeconds;
    const float angle = plume.angle + static_cast<float>(puff) * kGoldenAngle;
    const float spread = plume.radius * 0.55f;
    const std::array<float, 3> origin{plume.at[0] + spread * std::cos(angle),
                                      plume.at[1] + plume.radius * 0.25f,
                                      plume.at[2] + spread * std::sin(angle)};
    const float alpha = 0.18f + heat * 0.38f;
    const float grey = alpha * (0.40f - 0.25f * heat);
    into.push_back(Particle{
        .origin = origin,
        .velocity = {1.5f, 7.0f + heat * plume.radius, -0.7f},
        .lifetime = 1.4f + heat,
        .colour = {grey, grey * 0.95f, grey * 0.9f, alpha},
        .size = 1.4f * plume.radius, .growth = 2.0f * plume.radius,
    });
    if ((puff == 4 && plume.radius >= 3.0f) || (puff == 8 && plume.radius >= 7.0f)) {
        into.push_back(Particle{
            .origin = origin, .age = 0.04f,
            .velocity = {0.0f, 5.0f, 0.0f}, .lifetime = 0.35f,
            .colour = {1.0f, 0.42f, 0.09f, 0.0f},
            .size = 2.0f * heat * plume.radius, .growth = 3.0f * plume.radius,
        });
    }
}

[[nodiscard]] std::array<float, 3> atOf(const sim::Event& event) {
    return {sim::fxToFloat(event.at[0]), sim::fxToFloat(event.at[1]),
            sim::fxToFloat(event.at[2])};
}

// The water's response is separate from the projectile's own impact material.
void splash(std::vector<Particle>& into, std::array<float, 3> at, float blastRadius) {
    const float size = std::min(4.0f + 0.5f * blastRadius, 18.0f);
    into.push_back(Particle{
        .origin = at,
        .velocity = {},
        .lifetime = 1.5f,
        .colour = {0.52f, 0.76f, 0.82f, 0.85f},
        .size = 1.5f * size,
        .growth = 4.5f * size,
        .flags = kParticleWaterSurface | kParticleFlat | kParticleRing,
    });
    // The tight central jet rises above a lower, outward-breaking crown.
    constexpr std::array<std::array<float, 2>, 5> jets{{
        {0, 0}, {1, 0.25f}, {-1, -0.25f}, {-0.25f, 1}, {0.25f, -1},
    }};
    for (const auto& jet : jets) {
        const float rise = jet[0] == 0 ? 6.0f : 4.0f;
        into.push_back(Particle{
            .origin = at,
            .velocity = {jet[0] * size, rise * size, jet[1] * size},
            .lifetime = 0.65f,
            .colour = {0.58f, 0.76f, 0.82f, 0.85f},
            .size = size,
            .growth = size,
            .acceleration = {0, -3.0f * rise * size, 0},
            .flags = kParticleWaterSurface,
        });
    }
}

} // namespace

void emitCombatEffects(std::vector<Particle>& into, std::span<const sim::Event> events,
    const WeaponVisuals* visuals, CombatEffectState* state, float seconds,
    std::function<float(sim::UnitId)> unitRadius,
    std::function<ShotClass(sim::UnitId, std::string_view)> shotClass,
    std::function<std::uint8_t(sim::Fx, sim::Fx)> terrainTypeAt,
    const std::array<float,3>* eye, const float* waterLevelElmos) {
    CombatEffectState immediate;
    if (visuals && !state) state = &immediate;
    if (state) state->attachments.clear();
    using Kind = CombatAttachment::Kind;
    const auto burst = [&](const std::string& key, std::array<float,3> position,
                           std::array<float,3> direction, sim::UnitId owner = {},
                           const std::string& weapon = "", std::uint8_t muzzleIndex = 0,
                           int weaponIndex = -1, float scale = 1.0f, sim::UnitId target = {}) {
        if (!visuals || !visuals->contains(key)) return false;
        for (const auto id : visuals->find(key)) {
            const auto& material = visuals->materials[id];
            if (eye != nullptr && material.lodCutoffElmos > 0.0f) {
                const float dx = position[0] - (*eye)[0];
                const float dy = position[1] - (*eye)[1];
                const float dz = position[2] - (*eye)[2];
                if (dx * dx + dy * dy + dz * dz > material.lodCutoffElmos * material.lodCutoffElmos) continue;
            }
            std::array<float,3> origin = position;
            if (waterLevelElmos != nullptr) {
                if (material.onlyEmitOnWater && origin[1] > *waterLevelElmos) continue;
                if (material.snapToWaterline) origin[1] = *waterLevelElmos;
            }
            state->bursts.push_back({id, origin, 0, ++state->seed,
                visuals->scale(key) * scale, owner, weapon, direction, muzzleIndex, target, false, weaponIndex});
        }
        return true;
    };
    const bool sequenced = state && state->charges.has_value();
    if (sequenced) {
        for (const CombatCharge& charge : *state->charges) {
            if (charge.rack)
                (void)burst(charge.weapon + "#FxChargeEffects", charge.position, charge.direction,
                            charge.owner, charge.weapon, charge.muzzleIndex, charge.weaponIndex);
            if (charge.muzzle)
                (void)burst(charge.weapon + "#FxChargeMuzzleFlash", charge.position, charge.direction,
                            charge.owner, charge.weapon, charge.muzzleIndex, charge.weaponIndex);
        }
        state->charges->clear();
    }
    for (const sim::Event& event : events) {
        const std::array<float,3> direction{sim::fxToFloat(event.visualDirection[0]),
            sim::fxToFloat(event.visualDirection[1]), sim::fxToFloat(event.visualDirection[2])};
        switch (event.kind) {
        case sim::EventKind::WeaponFired: {
            const std::array<float,3> muzzle{sim::fxToFloat(event.at2[0]),
                sim::fxToFloat(event.at2[1]), sim::fxToFloat(event.at2[2])};
            const bool fired = burst(event.visualId + "#FxMuzzleFlash", muzzle, direction,
                                     event.unit, event.visualId, event.visualMuzzleIndex, event.visualWeaponIndex);
            if (!sequenced) {
                (void)burst(event.visualId + "#FxChargeMuzzleFlash", muzzle, direction,
                            event.unit, event.visualId, event.visualMuzzleIndex, event.visualWeaponIndex);
                (void)burst(event.visualId + "#FxChargeEffects", muzzle, direction,
                            event.unit, event.visualId, event.visualMuzzleIndex, event.visualWeaponIndex);
            }
            if (fired) break;
            {
            const ShotClass cls =
                shotClass ? shotClass(event.unit, event.visualId) : ShotClass::Shell;
            // The flash sits at the POSED muzzle — `at2`, where the projectile actually
            // spawned — not a constant height over the hull. Events that carry no muzzle
            // (a hand-built one in a test) fall back to the unit plus the spawn height.
            std::array<float, 3> at = muzzle;
            if (muzzle == std::array<float, 3>{0.0f, 0.0f, 0.0f}) {
                at = atOf(event);
                at[1] += sim::fxToFloat(sim::kMuzzleHeight);
            }
            const auto firstFlash = into.size();
            const float flashSize = cls == ShotClass::Artillery ? kGunFlashSize
                                    : cls == ShotClass::Missile ? kMissileFlashSize
                                                              : kFlashSize;
            into.push_back(Particle{
                .origin = at,
                .age = 0.0f,
                .velocity = {0.0f, 0.0f, 0.0f},
                .lifetime = kFlashLifetime,
                // Warm white-yellow, additive: (rgb, 0) adds light and hides nothing.
                .colour = {1.0f, 0.85f, 0.45f, 0.0f},
                .size = flashSize,
            });
            // The halo the flash is the core of — wider and dimmer, the same pairing
            // the beam chain wears below. The core alone reads as a spark; the halo
            // is what reads as a gunshot at battle zoom.
            into.push_back(Particle{
                .origin = at,
                .age = 0.0f,
                .velocity = {0.0f, 0.0f, 0.0f},
                .lifetime = kFlashLifetime,
                .colour = {0.5f, 0.36f, 0.15f, 0.0f},
                .size = flashSize * 2.4f,
            });
            if (state && event.unit.generation != 0) {
                state->attachments.push_back({Kind::Muzzle, firstFlash, into.size() - firstFlash,
                    event.unit, {}, event.visualId, event.visualMuzzleIndex, at, {}, event.visualWeaponIndex});
            }
            // The recoil smoke: premultiplied grey drifting BACK along the bore, the
            // direction the shot did not go. A missile's backblast is bigger and
            // slower to clear; a rifle's is a wisp; artillery rolls.
            const int puffs = cls == ShotClass::Shell ? 1 : 2;
            const float blowback = cls == ShotClass::Missile ? 14.0f : 7.0f;
            const float smokeLife =
                cls == ShotClass::Missile ? kMissileSmokeLifetime : kRecoilSmokeLifetime;
            const float smokeSize = cls == ShotClass::Shell ? 4.0f : 8.0f;
            const float len = std::sqrt(direction[0] * direction[0]
                                        + direction[1] * direction[1]
                                        + direction[2] * direction[2]);
            const std::array<float, 3> back = len > 0.0f
                ? std::array{-direction[0] / len, -direction[1] / len, -direction[2] / len}
                : std::array{0.0f, 0.0f, 0.0f};
            for (int i = 0; i < puffs; ++i) {
                const float step = static_cast<float>(i);
                into.push_back(Particle{
                    .origin = {at[0] + back[0] * step * 2.0f,
                               at[1] + step * 1.0f,
                               at[2] + back[2] * step * 2.0f},
                    .age = 0.0f,
                    .velocity = {back[0] * blowback, 4.0f, back[2] * blowback},
                    .lifetime = smokeLife,
                    .colour = {0.25f, 0.23f, 0.20f, 0.5f},
                    .size = smokeSize,
                });
            }
            }
            break;
        }
        case sim::EventKind::BeamFired: {
            // The line itself, muzzle to strike. Both ends ride the event because by the
            // time anything draws, either unit's slot may already be someone else.
            const std::array<float, 3> to = atOf(event);
            const std::array<float, 3> from = {sim::fxToFloat(event.at2[0]),
                                               sim::fxToFloat(event.at2[1]),
                                               sim::fxToFloat(event.at2[2])};
            (void)burst(event.visualId + "#FxMuzzleFlash", from, direction, event.unit,
                        event.visualId, event.visualMuzzleIndex, event.visualWeaponIndex);
            if (!sequenced) {
                (void)burst(event.visualId + "#FxChargeMuzzleFlash", from, direction,
                            event.unit, event.visualId, event.visualMuzzleIndex, event.visualWeaponIndex);
                (void)burst(event.visualId + "#FxChargeEffects", from, direction,
                            event.unit, event.visualId, event.visualMuzzleIndex, event.visualWeaponIndex);
            }
            // The collision beam's endpoint emitters hang at the bones
            // (`CollisionBeam.lua:98-112` `CreateBeamEffects`): `FxBeamStartPoint`
            // at bone 0 (the muzzle), `FxBeamEndPoint` at bone 1 (the strike) —
            // e.g. `ZapperCollisionBeam` (`defaultcollisionbeams.lua:64-67`) ends
            // on `cannon_muzzle_flash_01` plus `sparks_07`.
            (void)burst(event.visualId + "#FxBeamStartPoint", from, direction, event.unit,
                        event.visualId, event.visualMuzzleIndex, event.visualWeaponIndex);
            // No muzzle binding: a ground strike must stay at the event position.
            (void)burst(event.visualId + "#FxBeamEndPoint", to, direction,
                        event.unit, {}, 0, -1, 1.0f, event.instigator);
            // A projectile-backed instant hit crosses the path once, not once
            // per tick of the persistent strip. Keep sprites out of beam geometry.
            if (visuals) {
                for (const auto id : visuals->find(event.visualId + "#FxTrails"))
                    emitWeaponParticles(into, visuals->materials[id], id, from, to,
                                        0, seconds, ++state->seed);
            }
            if (visuals && state && !visuals->find(event.visualId).empty()) {
                // A weapon fires one beam at a time: a new shot replaces the live one rather
                // than stacking a second strip on top of it. The strips themselves are drawn
                // below, one per tick, so the endpoints can move while the beam lasts.
                std::erase_if(state->beams, [&](const CombatBeam& live) {
                    return live.owner == event.unit && live.weapon == event.visualId
                           && live.weaponIndex == event.visualWeaponIndex;
                });
                state->beams.push_back(CombatBeam{.weapon = event.visualId, .owner = event.unit,
                    .target = event.instigator, .from = from, .to = to,
                    .remaining = std::max(sim::fxToFloat(event.visualDuration), seconds),
                    .weaponIndex = event.visualWeaponIndex, .muzzleIndex = event.visualMuzzleIndex});
            } else {
                const float dx = to[0] - from[0];
                const float dy = to[1] - from[1];
                const float dz = to[2] - from[2];
                const float length = std::sqrt(dx * dx + dy * dy + dz * dz);
                const int steps = std::max(2, static_cast<int>(length / kBeamSpacingElmos));
                const auto firstNode = into.size();
                for (int i = 0; i <= steps; ++i) {
                    const float t = static_cast<float>(i) / static_cast<float>(steps);
                    const std::array<float, 3> node{from[0] + dx * t, from[1] + dy * t,
                                                    from[2] + dz * t};
                    into.push_back(Particle{
                        .origin = node,
                        .age = 0.0f,
                        .velocity = {0.0f, 0.0f, 0.0f},
                        .lifetime = kBeamLifetime,
                        // Hot blue-white, additive — a laser is light and nothing else.
                        .colour = {0.55f, 0.75f, 1.0f, 0.0f},
                        .size = kBeamSize,
                    });
                    // The halo: the same node two and a half times wider at a third
                    // the brightness. A bare chain reads as beads at battle zoom;
                    // the halo merges them into one bar of light.
                    into.push_back(Particle{
                        .origin = node,
                        .age = 0.0f,
                        .velocity = {0.0f, 0.0f, 0.0f},
                        .lifetime = kBeamLifetime,
                        .colour = {0.18f, 0.25f, 0.33f, 0.0f},
                        .size = kBeamSize * 2.5f,
                    });
                }
                if (state && event.unit.generation != 0) {
                    state->attachments.push_back({Kind::BeamNodes, firstNode, into.size() - firstNode,
                        event.unit, event.instigator, event.visualId, event.visualMuzzleIndex,
                        from, to, event.visualWeaponIndex});
                }
            }
            if (burst(event.visualId + "#FxImpactUnit", to, direction)) break;
            // And the spark where it lands, so the strike point reads even when the line
            // is foreshortened to nothing by the camera.
            into.push_back(Particle{
                .origin = to,
                .age = 0.0f,
                .velocity = {0.0f, 2.0f, 0.0f},
                .lifetime = kSparkLifetime,
                .colour = {0.7f, 0.85f, 1.0f, 0.0f},
                .size = kSparkSize,
            });
            break;
        }
        case sim::EventKind::ProjectileImpact: {
            auto at = atOf(event);
            // A seabed strike is a Terrain event, but shouldn't throw dry dirt.
            const auto impactType = event.impactType == sim::ImpactType::Terrain
                                   && waterLevelElmos && at[1] < *waterLevelElmos
                               ? sim::ImpactType::Underwater : event.impactType;
            const char* field = "FxImpactNone";
            switch (impactType) {
            case sim::ImpactType::Terrain: field="FxImpactLand"; break;
            case sim::ImpactType::Water:
                if (waterLevelElmos) at[1] = *waterLevelElmos;
                splash(into, at, sim::fxToFloat(event.blastRadiusElmos));
                field = "FxImpactWater";
                break;
            case sim::ImpactType::Underwater:
            case sim::ImpactType::UnitUnderwater: field="FxImpactUnderWater"; break;
            case sim::ImpactType::Projectile: field="FxImpactProjectile"; break;
            case sim::ImpactType::ProjectileUnderwater: field="FxImpactProjectileUnderWater"; break;
            case sim::ImpactType::Prop: field="FxImpactProp"; break;
            case sim::ImpactType::Shield: field="FxImpactShield"; break;
            case sim::ImpactType::Unit: field="FxImpactUnit"; break;
            case sim::ImpactType::UnitAir: field="FxImpactAirUnit"; break;
            default: break;
            }
            const auto firstImpact = state ? state->bursts.size() : 0;
            const bool lightsImpact = event.impactType == sim::ImpactType::Terrain
                                   || event.impactType == sim::ImpactType::Prop
                                   || event.impactType == sim::ImpactType::Unit
                                   || event.impactType == sim::ImpactType::UnitAir
                                   || event.impactType == sim::ImpactType::Projectile;
            const bool classAuthored = burst(event.visualId + "#" + field, at, direction);
            if (impactType == sim::ImpactType::Water) break;
            if (impactType == sim::ImpactType::Underwater || impactType == sim::ImpactType::UnitUnderwater
                || impactType == sim::ImpactType::ProjectileUnderwater) {
                if (classAuthored) break;
                // Keep the pressure cloud at the strike, not at the waterline.
                const float rise = waterLevelElmos ? std::clamp(*waterLevelElmos - at[1], 0.0f, 8.0f)
                                                   : 8.0f;
                into.push_back(Particle{
                    .origin = at,
                    .velocity = {0, rise, 0},
                    .lifetime = 1.0f,
                    .colour = {0.20f, 0.54f, 0.65f, 0.70f},
                    .size = 5.0f,
                    .growth = 10.0f,
                });
                break;
            }
            bool terrainAuthored = false;
            if (event.impactType == sim::ImpactType::Terrain && visuals != nullptr) {
                if (const auto spec = visuals->terrainImpact.find(foldedVisualKey(event.visualId));
                    spec != visuals->terrainImpact.end()) {
                    constexpr std::uint8_t kDefaultCode = 1;  // TerrainTypes.lua Default.
                    const std::uint8_t code = terrainTypeAt
                        ? terrainTypeAt(event.at[0], event.at[2]) : kDefaultCode;
                    std::string key = "terrain:" + spec->second.kind + ":" + std::to_string(code);
                    if (!visuals->contains(key)) {
                        key = "terrain:" + spec->second.kind + ":" + std::to_string(kDefaultCode);
                    }
                    terrainAuthored = burst(key, at, direction, {}, "", 0, -1, spec->second.scale);
                }
            }
            if (classAuthored || terrainAuthored) {
                if (lightsImpact) {
                    for (auto i = firstImpact; i < state->bursts.size(); ++i) {
                        auto& layer = state->bursts[i];
                        layer.impactLight = visuals->materials[layer.material].blend == EffectBlend::Add;
                    }
                }
                break;
            }
            // No authored list: scale the flash with the damage footprint. An
            // explicit empty list above is silence, not a missing definition.
            const float blast = lightsImpact ? sim::fxToFloat(event.blastRadiusElmos) : 0.0f;
            const float flashSize = std::clamp(blast * 2.0f, kSparkSize, 36.0f);
            into.push_back(Particle{
                .origin = at,
                .age = 0.0f,
                .velocity = {0.0f, 9.0f, 0.0f},
                .lifetime = kPuffLifetime,
                .colour = {0.22f, 0.20f, 0.18f, 0.55f},
                .size = std::max(kPuffSize, flashSize),
            });
            into.push_back(Particle{
                .origin = at,
                .age = 0.0f,
                .velocity = {0.0f, 2.0f, 0.0f},
                .lifetime = kSparkLifetime,
                .colour = {1.0f, 0.6f, 0.3f, 0.0f},
                .size = flashSize,
            });
            break;
        }
        case sim::EventKind::ShieldDamaged: {
            into.push_back(Particle{
                .origin = atOf(event),
                .age = 0.0f,
                .velocity = {0.0f, 2.0f, 0.0f},
                .lifetime = kBeamLifetime,
                .colour = {0.25f, 0.75f, 1.0f, 0.0f},
                .size = kFlashSize,
            });
            // The ripple: six sparks on a horizontal hexagon, all leaving the
            // impact at the same speed — an expanding ring on the bubble wall.
            // Fixed angles, so every replay draws the same ring.
            const std::array<float, 3> at = atOf(event);
            for (int i = 0; i < 6; ++i) {
                const float angle = static_cast<float>(i) * 1.0471976f;
                into.push_back(Particle{
                    .origin = at,
                    .age = 0.0f,
                    .velocity = {12.0f * std::cos(angle), 0.0f, 12.0f * std::sin(angle)},
                    .lifetime = kBeamLifetime,
                    .colour = {0.25f, 0.75f, 1.0f, 0.0f},
                    .size = kSparkSize,
                });
            }
            break;
        }
        case sim::EventKind::UnitDestroyed: {
            const std::array<float, 3> at = atOf(event);
            const float radius = unitRadius ? std::clamp(unitRadius(event.unit), 2.0f, 12.0f)
                                            : kDeathFallbackRadius;
            const float flash = 3.0f * radius;
            const float fire = 2.0f * radius;
            const float smoke = 2.5f * radius;
            into.push_back(Particle{
                .origin = at,
                // Start past the shader's fade-in, or a flash shorter than one tick vanishes.
                .age = kDeathFlashLifetime * 0.15f,
                .velocity = {0.0f, 0.0f, 0.0f},
                .lifetime = kDeathFlashLifetime,
                .colour = {1.0f, 0.95f, 0.8f, 0.0f},
                .size = flash,
            });
            into.push_back(Particle{
                .origin = at,
                .age = 0.0f,
                .velocity = {0.0f, 3.0f, 0.0f},
                .lifetime = kDeathFireLifetime,
                .colour = {1.0f, 0.55f, 0.2f, 0.0f},
                .size = fire,
            });
            for (int i = 0; i < 2; ++i) {
                into.push_back(Particle{
                    .origin = {at[0], at[1] + fire * 0.25f * static_cast<float>(i), at[2]},
                    .age = 0.0f,
                    .velocity = {0.0f, 9.0f, 0.0f},
                    .lifetime = kDeathSmokeLifetime,
                    .colour = {0.22f, 0.20f, 0.18f, 0.55f},
                    .size = smoke,
                });
            }
            // Fixed fan of sparks: deterministic — no RNG state threads through here,
            // and a death that rolled differently every replay would be a lie.
            const std::array<std::array<float, 3>, 3> fan{{{6.0f, 8.0f, 0.0f},
                                                           {-5.0f, 10.0f, 3.0f},
                                                           {1.0f, 7.0f, -6.0f}}};
            for (const auto& velocity : fan) {
                into.push_back(Particle{
                    .origin = at,
                    .age = 0.0f,
                    .velocity = velocity,
                    .lifetime = kSparkLifetime,
                    .colour = {1.0f, 0.6f, 0.3f, 0.0f},
                    .size = kSparkSize,
                });
            }
            // A submerged kill still flashes, but no burning debris or smoke column.
            if (waterLevelElmos && at[1] < *waterLevelElmos) break;
            const float angle = static_cast<float>(event.unit.index % 256u) * kGoldenAngle;
            const int fragments = 4 + static_cast<int>(radius * 0.5f);
            for (int i = 0; i < fragments; ++i) {
                const float bearing = angle + static_cast<float>(i) * kGoldenAngle;
                const float speed = 7.0f + radius + static_cast<float>(i % 3) * 3.0f;
                into.push_back(Particle{
                    .origin = {at[0], at[1] + radius * 0.25f, at[2]},
                    .velocity = {speed * std::cos(bearing), 12.0f + 2.5f * static_cast<float>(i % 5),
                                 speed * std::sin(bearing)},
                    .lifetime = 1.1f,
                    .colour = {0.12f, 0.075f, 0.04f, 0.95f},
                    .size = 0.7f + 0.18f * radius,
                    .acceleration = {0.0f, -40.0f, 0.0f},
                });
            }
            if (state != nullptr) {
                if (state->plumes.size() >= kMaxPlumes) {
                    state->plumes.erase(state->plumes.begin());
                }
                state->plumes.push_back(DeathPlume{.at = at, .radius = radius, .angle = angle});
            }
            break;
        }
        default:
            break;
        }
        }
    if (state && visuals) {
        for (auto& emitter : state->bursts) {
            const auto& material = visuals->materials[emitter.material];
            const auto first = into.size();
            const float end = emitter.started ? emitter.age+seconds : emitter.age;
            emitWeaponParticles(into, material, emitter.material, emitter.position, emitter.position,
                emitter.age, end, emitter.seed, emitter.direction, !emitter.started);
            for (auto i=first; i<into.size(); ++i) {
                auto& particle = into[i];
                particle.size *= emitter.scale;
                particle.growth *= emitter.scale;
                for (std::size_t axis=0; axis<3; ++axis) {
                    particle.origin[axis] = emitter.position[axis]
                        + (particle.origin[axis]-emitter.position[axis])*emitter.scale;
                    particle.velocity[axis] *= emitter.scale;
                    particle.acceleration[axis] *= emitter.scale;
                }
            }
            if (emitter.impactLight && into.size() != first) {
                setImpactLight(into[first], material);
                emitter.impactLight = false;
            }
            if (into.size() != first && emitter.owner.generation != 0
                && (!emitter.weapon.empty() || emitter.target.generation != 0)) {
                state->attachments.push_back({
                    emitter.target.generation != 0 ? Kind::Strike : Kind::Muzzle,
                    first, into.size() - first, emitter.owner, emitter.target,
                    emitter.weapon, emitter.muzzleIndex, emitter.position, {}, emitter.weaponIndex});
            }
            emitter.age = end;
            emitter.started = true;
        }
        std::erase_if(state->bursts, [&](const auto& emitter) {
            const auto& material = visuals->materials[emitter.material];
            return material.emitterLifetime >= 0 && emitter.age >= material.emitterLifetime;
        });
        for (auto& beam : state->beams) {
            // One strip that lives exactly until the next tick redraws it. Its age starts
            // where the previous strip's ended, which is what keeps texture scrolling smooth.
            const auto first = into.size();
            appendWeaponVisual(into, *visuals, beam.weapon, beam.from, beam.to, 0.0f, true,
                beam.age + seconds);
            for (auto i = first; i < into.size(); ++i) into[i].age = beam.age;
            if (beam.owner.generation != 0 && into.size() != first) {
                state->attachments.push_back({Kind::Beam, first, into.size() - first,
                    beam.owner, beam.target, beam.weapon, beam.muzzleIndex, beam.from, beam.to, beam.weaponIndex});
            }
            beam.age += seconds;
            beam.remaining -= seconds;
        }
        // Half a tick of slack so 0.3 s at 0.1 s ticks draws three strips, not a fourth
        // from floating-point residue.
        std::erase_if(state->beams, [&](const CombatBeam& beam) {
            return beam.remaining < seconds * 0.5f;
        });
    }

    // Count crossed intervals: at 5 Hz release two puffs per tick, at 50 Hz one in five.
    if (state != nullptr) {
        for (DeathPlume& plume : state->plumes) {
            const int before = static_cast<int>(std::lround(plume.age * kPlumePuffsPerSecond));
            plume.age = std::min(plume.age + seconds, kPlumeDurationSeconds);
            const int after = static_cast<int>(std::lround(plume.age * kPlumePuffsPerSecond));
            for (int puff = before + 1; puff <= after; ++puff) {
                emitDeathPuff(into, plume, puff);
            }
        }
        std::erase_if(state->plumes, [](const DeathPlume& plume) {
            return plume.age >= kPlumeDurationSeconds;
        });
    }
}

} // namespace rm
