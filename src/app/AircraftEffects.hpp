#pragma once

#include "app/Scene.hpp"

namespace rm::app {

// Only the new segment follows the interpolated airframe. Its far end and
// all older segments stay where the wingtip was on the preceding ticks.
inline void poseAircraftStrip(Particle& strip, const CombatAttachment& binding,
                              const InstancePlacement& hull) {
    strip.origin = boneWorldPosition({.translation = binding.from}, hull);
    if (binding.kind == CombatAttachment::Kind::Exhaust) {
        const float back = -std::cos(hull.rotationX);
        strip.axis = {back * std::sin(hull.rotationY), std::sin(hull.rotationX),
                      back * std::cos(hull.rotationY)};
        return;
    }
    auto& axis = strip.axis;
    for (std::size_t i = 0; i < 3; ++i) axis[i] = binding.to[i] - strip.origin[i];
    strip.length = std::hypot(axis[0], axis[1], axis[2]);
    if (strip.length > 0) {
        for (auto& component : axis) component /= strip.length;
    } else {
        strip.size = 0; // At interpolation alpha zero the new segment has no area.
    }
}

inline void emitAircraftEffects(std::vector<Particle>& out, UnitScene& scene, sim::UnitId id,
                                const unitdef::UnitDef& def, const Model& model,
                                const HeightField&, TickIndex) {
    if (def.aircraftEmitters.empty() || out.size() >= kMaxParticles) return;
    const auto& motion = scene.store.motion()[id.index];
    if (!motion.airborne || motion.attached || motion.belowWater) return;
    const auto& v = motion.velocity;
    const float speed = std::hypot(sim::fxToFloat(v[0]), sim::fxToFloat(v[2]));
    const float cruise = def.speedElmosPerSecond;
    if (speed < 0.1f * cruise || cruise <= 0) return;

    const auto hull = hullPlacement(scene.visualHull(id));
    const auto* previous = speed >= 0.5f * cruise
        ? snapshotTransform(scene.snapshotPrevious, id) : nullptr;
    const float span = (model.boundsMax[0] - model.boundsMin[0]) * def.meshToElmos;
    const float width = std::clamp(span * 0.12f, 0.65f, 3.5f);
    const float throttle = std::min(speed / cruise, 1.0f);
    for (const auto& marker : def.aircraftEmitters) {
        if (out.size() >= kMaxParticles) break;
        if (!marker.offsetElmos || (marker.contrail && !previous)) continue;
        using Kind = CombatAttachment::Kind;
        auto& binding = scene.combatEffectState.attachments.emplace_back();
        binding.kind = marker.contrail ? Kind::Contrail : Kind::Exhaust;
        binding.first = out.size();
        binding.count = 1;
        binding.owner = id;
        binding.from = *marker.offsetElmos;
        auto& strip = out.emplace_back();
        if (marker.contrail) {
            binding.to = boneWorldPosition({.translation = binding.from}, hullPlacement(*previous));
            strip.lifetime = 0.9f;
            strip.size = width * 0.55f;
            strip.growth = width;
            strip.colour = {0.34f, 0.40f, 0.44f, 0.46f};
            strip.flags = 2u;
        } else {
            strip.lifetime = gAppTickRate.secondsPerTick();
            strip.size = width * 1.4f;
            strip.length = width * (1.0f + 3.0f * throttle);
            // Emissive, but not an explosion light (reserved for zero alpha).
            strip.colour = {0.30f, 0.72f, 1.15f, 0.20f};
        }
        poseAircraftStrip(strip, binding, hull);
    }
}

} // namespace rm::app
