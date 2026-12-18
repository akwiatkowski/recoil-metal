#pragma once

#include "app/Scene.hpp"

namespace rm::app {

// retireDead walks slots in order and clears their radii before the renderer runs.
// Resolve only the requested visible event; a new unit can already occupy its slot.
[[nodiscard]] inline float deathRadius(const sim::TickReport& report, sim::UnitId id) {
    const auto death = std::ranges::lower_bound(report.died, id.index, {},
        [](const sim::Death& d) { return d.ref.index; });
    return death != report.died.end() && death->ref == id
        ? sim::fxToFloat(death->radiusElmos) : 2.0f;
}

inline void emitDamageEffects(std::vector<rm::Particle>& out, const UnitScene& scene,
                              rm::sim::UnitId id, const rm::unitdef::UnitDef& def,
                              const rm::Model& model, const rm::HeightField&, rm::TickIndex tick) {
    const auto& hull = scene.store.health()[id.index];
    if (!hull.alive() || hull.current >= hull.maximum) return;

    // Health changes bucket at quarters of the live maximum (including veterancy).
    const float fraction = sim::magToFloat(hull.current) / sim::magToFloat(hull.maximum);
    if (fraction >= 0.75f) return;
    const bool burning = fraction < 0.25f;
    const bool heavy = fraction < 0.50f;
    const unsigned perSecond = burning ? 5 : heavy ? 4 : 2;
    const unsigned hz = gAppTickRate.ticksPerSecond();
    // Stagger the vents across a formation, without a clock per unit or a sim RNG draw.
    const auto phase = tick * perSecond + id.index * 2654435761u;
    if (phase % hz >= perSecond) return;

    const auto& at = scene.store.transforms()[id.index];
    const auto type = scene.store.typeAt(id.index);
    const float scale = type < scene.typeScale.size() ? scene.typeScale[type] : 1.0f;
    const float side = (id.index & 1u) ? -1.0f : 1.0f;
    const auto vent = rm::boneWorldPosition({.translation = {
        side * (model.boundsMax[0] - model.boundsMin[0]) * 0.14f,
        model.boundsMax[1] * 0.85f,
        -(model.boundsMax[2] - model.boundsMin[2]) * 0.12f}}, {
        .position = {sim::fxToFloat(at.x), sim::fxToFloat(at.y), sim::fxToFloat(at.z)},
        .rotationX = sim::radiansFromBrad(at.pitch), .rotationY = sim::radiansFromBrad(at.heading),
        .rotationZ = sim::radiansFromBrad(at.roll), .scale = scale});
    if (scene.hasWater && vent[1] < scene.waterLevelElmos) return;

    const float radius = std::clamp(def.collisionRadiusElmos, 1.5f, 11.0f);
    const float flicker = static_cast<float>((phase / hz * 37u) % 17u) / 16.0f;
    out.push_back(Particle{
        .origin = vent,
        .velocity = {1.0f + flicker, 6.0f + radius, side * (flicker - 0.5f)},
        .lifetime = heavy ? 1.8f : 1.3f,
        .colour = heavy ? std::array{0.065f, 0.057f, 0.05f, 0.68f}
                        : std::array{0.19f, 0.19f, 0.18f, 0.38f},
        .size = radius * (heavy ? 1.5f : 1.0f),
        .growth = radius * 1.8f,
    });
    if (burning) {
        out.push_back(Particle{
            .origin = vent, .age = 0.06f,
            .velocity = {side * (flicker - 0.5f), 3.0f + radius * 1.5f, 0.0f},
            .lifetime = 0.48f,
            .colour = {1.0f, 0.21f + 0.25f * flicker, 0.035f, 0.0f},
            .size = radius * (1.2f + 0.7f * flicker), .growth = -radius,
        });
    }
}

} // namespace rm::app
