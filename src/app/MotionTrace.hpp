#pragma once

#include "app/Scene.hpp"

#include <cstdio>

namespace rm::app {

// A headless sequence gathers at alpha=1. Compare the instance submitted for drawing
// with the independent simulation pose, and the final particles with that instance.
struct MotionTrace {
    struct Anchor {
        std::size_t particle;
        rm::sim::UnitId owner;
        int weapon;
        int muzzle;
        std::array<float, 3> tip;
        std::array<float, 3> offset;
    };
    std::vector<Anchor> anchors;

    MotionTrace(const UnitScene& scene, std::span<const rm::Particle> frame) {
        using Kind = rm::CombatAttachment::Kind;
        for (const auto& binding : scene.combatEffectState.attachments) {
            if (binding.kind != Kind::Muzzle && binding.kind != Kind::Beam
                && binding.kind != Kind::BeamNodes) continue;
            const auto where = scene.drawnAt(binding.owner);
            if (!where) continue;
            const auto& pose = scene.batches[where->batch].instances[where->instance];
            const auto tip = scene.weaponMuzzle(binding.owner, binding.weapon, binding.muzzleIndex,
                                                &pose, binding.weaponIndex);
            if (!tip) continue;
            // Of the procedural nodes only the first core/halo pair belongs at the gun.
            const auto count = binding.kind == Kind::BeamNodes ? 2U : binding.count;
            for (std::size_t i = binding.first; i < binding.first + count; ++i) {
                const auto& particle = frame[i];
                std::array<float, 3> offset{};
                if (binding.kind == Kind::Muzzle) {
                    // Preserve authored spawn jitter, not the displacement added by posing.
                    for (std::size_t axis = 0; axis < 3; ++axis)
                        offset[axis] = particle.origin[axis] - binding.from[axis];
                    if (scene.hasWater && particle.material < scene.weaponVisuals.materials.size()
                        && scene.weaponVisuals.materials[particle.material].snapToWaterline)
                        offset[1] += scene.waterLevelElmos - (*tip)[1];
                }
                anchors.push_back({i, binding.owner, binding.weaponIndex, binding.muzzleIndex,
                                   *tip, offset});
            }
        }
    }

    void write(const UnitScene& scene, std::span<const rm::Particle> frame) const {
        for (const auto& unit : scene.drawUnits) {
            const auto where = scene.drawnAt(unit.id);
            if (!where || unit.armyIndex != 0) continue;
            const auto& batch = scene.batches[where->batch];
            if (!batch.turretAim.exists() || !batch.animation) continue;
            const auto& pose = batch.instances[where->instance];
            // The release controller includes ballistic elevation; compare
            // against its tick sample, not the sim's line-of-sight angles.
            const auto tickAim = scene.primaryPose(unit.id);
            const float cyclesPerTick = batch.animationWalkRate * gAppTickRate.secondsPerTick()
                                        / batch.animation->duration;
            std::printf("motion-pose %llu %s %u:%u %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g\n",
                        static_cast<unsigned long long>(scene.snapshotCurrent.tick),
                        scene.catalog.def(unit.type)->name.c_str(), unit.id.index, unit.id.generation,
                        pose.turretYaw, pose.turretPitch, tickAim.yaw,
                        tickAim.pitch, pose.position[0], pose.position[2],
                        pose.animationPhase, unit.speedPerTick, cyclesPerTick);
            const auto poses = scene.secondaryAim.find(unit.id.index);
            if (poses == scene.secondaryAim.end() || poses->second.id != unit.id) continue;
            for (const auto& mount : batch.secondaryTurrets.mounts) {
                const auto& angles = poses->second.byWeapon.at(mount.weapon);
                std::printf("motion-mount %u:%u %zu %.9g %.9g %.9g %.9g\n",
                            unit.id.index, unit.id.generation, mount.weapon,
                            angles.shown.yaw, angles.shown.pitch, angles.current.yaw, angles.current.pitch);
            }
        }
        for (const auto& anchor : anchors) {
            const auto& origin = frame[anchor.particle].origin;
            std::printf("motion-effect %u:%u %d:%d %.9g %.9g %.9g %.9g %.9g %.9g\n",
                        anchor.owner.index, anchor.owner.generation, anchor.weapon, anchor.muzzle,
                        anchor.tip[0], anchor.tip[1], anchor.tip[2], origin[0] - anchor.offset[0],
                        origin[1] - anchor.offset[1], origin[2] - anchor.offset[2]);
        }
    }
};

} // namespace rm::app
