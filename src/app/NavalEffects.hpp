#pragma once

#include "app/Scene.hpp"

namespace rm::app {

inline void emitNavalEffects(std::vector<Particle>& out, const UnitScene& scene, sim::UnitId id,
                             const unitdef::UnitDef& def, const Model& model,
                             const HeightField& field, TickIndex tick) {
    const auto& motion = scene.store.motion()[id.index];
    if (!motion.surfaceWater || !scene.hasWater || motion.attached || motion.submerged
        || motion.belowWater || out.size() + 4 > kMaxParticles) return;

    // Spread births across the fleet at up to ten sets per second. An order alone
    // doesn't move water: a ship turning in place or stuck ashore leaves no trail.
    const auto rate = gAppTickRate.ticksPerSecond();
    if (((tick + id.index) * 10) % rate >= 10) return;
    const float dx = sim::fxToFloat(motion.stepX);
    const float dz = sim::fxToFloat(motion.stepZ);
    const float distance = std::sqrt(dx * dx + dz * dz);
    if (distance == 0.0f) return;

    const auto& at = scene.store.transforms()[id.index];
    const float x = sim::fxToFloat(at.x), z = sim::fxToFloat(at.z);
    const float water = scene.waterLevelElmos;
    if (at.y != sim::fxFromFloat(water) || field.heightAtWorld(x, z) >= water) return;

    const float forwardX = dx / distance, forwardZ = dz / distance;
    const float speed = distance * static_cast<float>(rate);
    const float strength = std::min(speed / 24.0f, 1.0f);
    const float beam = std::max(def.sizeXElmos,
                               (model.boundsMax[0] - model.boundsMin[0]) * def.meshToElmos);
    const float bow = std::max(def.sizeZElmos * 0.5f, model.boundsMax[2] * def.meshToElmos);
    const float stern = std::min(-def.sizeZElmos * 0.5f, model.boundsMin[2] * def.meshToElmos);

    // Short, steep crests break away from the bow. At the stern the two lines
    // start close together and spread more slowly, lingering through a turn.
    for (bool front : {true, false}) {
        const float along = front ? bow * 0.84f : stern * 0.92f;
        const float width = std::max(beam * (front ? 0.65f : 0.8f), speed * 0.12f);
        const float alpha = strength * (front ? 0.88f : 0.62f);
        for (float side : {-1.0f, 1.0f}) {
            const float across = side * beam * (front ? 0.36f : 0.18f);
            const float px = x + forwardX * along + forwardZ * across;
            const float pz = z + forwardZ * along - forwardX * across;
            if (field.heightAtWorld(px, pz) >= water) continue;
            const float spread = side * (front ? 0.32f : 0.16f);
            out.push_back(Particle{
                .origin = {px, water, pz},
                .velocity = {forwardZ * spread * speed, 0, -forwardX * spread * speed},
                .lifetime = front ? 1.0f : 2.6f,
                .colour = {0.72f * alpha, 0.94f * alpha, alpha, alpha},
                .size = width,
                .growth = width * 0.55f,
                .axis = {forwardX - forwardZ * spread, 0, forwardZ + forwardX * spread},
                .flags = kParticleWaterSurface | kParticleFlat,
            });
        }
    }
}

} // namespace rm::app
