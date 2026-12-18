#include "app/Scene.hpp"
#include "app/AircraftEffects.hpp"
#include "app/SceneBuild.hpp"
#include "app/DamageEffects.hpp"
#include "app/NavalEffects.hpp"

#include "core/unit/UnitBlueprint.hpp"
#include "core/log/Log.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <limits>
#include <numbers>

namespace rm::app {

// Defined here, declared `extern` in the header — see the note there.
rm::sim::TickRate gAppTickRate{rm::sim::kDefaultTicksPerSecond};
bool gInterpolate = true;

void UnitScene::advanceShieldEffects() {
    const float step = gAppTickRate.secondsPerTick() / kRippleSeconds;
    for (auto it = shieldReactions.begin(); it != shieldReactions.end();) {
        auto& reaction = it->second;
        for (auto& wave : reaction.waves) wave[3] += step;
        reaction.collapseLeft = std::max(0.0f, reaction.collapseLeft - gAppTickRate.secondsPerTick());
        if (!store.alive(reaction.owner) || (reaction.waves.front()[3] >= 1 && reaction.collapseLeft == 0))
            it = shieldReactions.erase(it);
        else
            ++it;
    }
    for (const auto& event : events.all()) {
        if ((event.kind != sim::EventKind::ShieldDamaged && event.kind != sim::EventKind::ShieldCollapsed)
            || !store.alive(event.unit) || !visibleToViewer(event.unit)) continue;
        const auto& spec = catalog.shield(store.typeAt(event.unit.index));
        if (spec.shape != unitdef::ShieldShape::Sphere) continue;
        if (event.kind == sim::EventKind::ShieldCollapsed) {
            auto& reaction = shieldReactions[event.unit.index];
            reaction.owner = event.unit;
            reaction.collapseLeft = kCollapseSeconds;
            continue;
        }
        const auto& at = store.transforms()[event.unit.index];
        // Area damage can land inside a bubble. Trace back along the strike
        // line to its entry point (PBRT v4 §6.2.2, sphere intersection).
        const auto centreY = at.y + spec.verticalOffsetElmos;
        float x = sim::fxToFloat(event.at[0] - at.x);
        float y = sim::fxToFloat(event.at[1] - centreY);
        float z = sim::fxToFloat(event.at[2] - at.z);
        const float radius = sim::fxToFloat(spec.radiusElmos);
        const float inside = radius * radius - (x*x + y*y + z*z);
        if (inside > 0 && store.alive(event.instigator)) {
            const auto& source = store.transforms()[event.instigator.index];
            const float dx = sim::fxToFloat(source.x - event.at[0]);
            const float dy = sim::fxToFloat(source.y - event.at[1]);
            const float dz = sim::fxToFloat(source.z - event.at[2]);
            const float length2 = dx*dx + dy*dy + dz*dz;
            if (length2 > 0) {
                const float along = x*dx + y*dy + z*dz;
                const float t = (std::sqrt(along*along + length2*inside) - along) / length2;
                x += t*dx;
                y += t*dy;
                z += t*dz;
            }
        }
        const float distance = std::hypot(x, y, z);
        if (distance == 0) continue;
        auto& reaction = shieldReactions[event.unit.index];
        reaction.owner = event.unit;
        reaction.waves[1] = reaction.waves[0];
        reaction.waves[0] = {x / distance, y / distance, z / distance, 0};
    }
}

// Physical exit and its innermost trunnion. Neither the unit's origin nor
// a separate aim marker is a reliable endpoint for a barrel direction.
struct FiringBarrel {
    const UnitBatch& rig;
    std::size_t bone;
    std::uint32_t flags;
    std::uint32_t joint;
    std::uint32_t pitch;
    std::uint32_t yaw;
    std::array<float, 3> base;
    std::array<float, 3> tip;
};

static std::expected<FiringBarrel, const char*>
firingBarrel(const UnitScene& scene, sim::UnitId id, std::size_t wi, std::uint8_t muzzleIndex) {
    if (!scene.store.alive(id)) return std::unexpected("retired-shooter");
    const auto type = scene.store.typeAt(id.index);
    const auto* def = scene.catalog.def(type);
    if (!def || wi >= def->weapons.size()) return std::unexpected("missing-weapon");
    const auto& gun = def->weapons[wi];
    if (!gun.turreted) return std::unexpected("fixed");
    const auto batch = scene.batchOf(type);
    if (batch >= scene.batches.size() || !scene.batches[batch].model)
        return std::unexpected("missing-model");
    const auto& rig = scene.batches[batch];
    const auto& turrets = rig.secondaryTurrets;
    const auto& bones = rig.model->bones;
    std::size_t bone;
    if (wi < turrets.rackMuzzles.size() && !turrets.rackMuzzles[wi].empty()) {
        const auto& exits = turrets.rackMuzzles[wi];
        bone = exits[muzzleIndex % exits.size()];
    } else {
        const bool second = muzzleIndex == 1 && gun.visualMuzzle2Offset;
        const auto* muzzle = weaponBone(*rig.model, second ? gun.turretDualMuzzleBone : gun.muzzleBone);
        if (!muzzle) return std::unexpected("missing-muzzle");
        bone = static_cast<std::size_t>(muzzle - bones.data());
    }
    if (bone >= rig.turretAim.boneFlags.size()) return std::unexpected("missing-rig");
    const auto flags = rig.turretAim.boneFlags[bone];
    const auto joint = bone < turrets.boneJoints.size() ? turrets.boneJoints[bone] : 0U;
    const auto pitchBits = kTurretPitchBone | kTurretPitch2Bone;
    auto pitch = joint;
    while (pitch && !(turrets.joints[pitch - 1].axis & pitchBits))
        pitch = turrets.joints[pitch - 1].parent;
    if (!pitch && !(flags & pitchBits)) {
        // A collapsed aim marker can command fixed sibling tubes. A
        // detached muzzle on an ordinary articulated mount is a rig error.
        const auto* marker = weaponBone(*rig.model, gun.muzzleBone);
        if (marker && marker == weaponBone(*rig.model, gun.turretPitchBone)
            && marker == weaponBone(*rig.model, gun.turretYawBone)
            && marker->parent == bones[bone].parent) return std::unexpected("fixed-exit");
        return std::unexpected("missing-pitch");
    }

    auto base = pitch ? turrets.joints[pitch - 1].pivot
                      : (flags & kTurretPitch2Bone) ? rig.turretAim.pitch2Pivot
                                                    : rig.turretAim.pitchPivot;
    auto tip = bones[bone].globalOffset;
    if (rig.turretAim.sharedPitch && (flags & kTurretPitchBone)) {
        // The hinge spans both tubes. The bore starts at the projection of
        // this exit onto the hinge, not at the other tube's pivot (XSL0104).
        const auto& axis = rig.turretAim.pitchAxis;
        float lateral = 0;
        for (std::size_t i = 0; i < base.size(); ++i) lateral += (tip[i] - base[i]) * axis[i];
        for (std::size_t i = 0; i < base.size(); ++i) base[i] += lateral * axis[i];
    }
    if (tip == base) return std::unexpected("point-muzzle");
    // A separate aim marker may sit within export precision of its pivot.
    // Use its authored +Z frame as resolveTurretAim does, not the direction
    // of a few microunits of round-off. The physical exit remains unchanged.
    constexpr float markerToleranceMesh = 0.001f;
    if (std::hypot(tip[0] - base[0], tip[1] - base[1], tip[2] - base[2]) < markerToleranceMesh) {
        const auto forward = rotateByQuaternion(bones[bone].globalRotation, {0, 0, 1});
        for (std::size_t i = 0; i < tip.size(); ++i) tip[i] = base[i] + forward[i];
    }
    auto yaw = joint;
    while (yaw && !(turrets.joints[yaw - 1].axis & kTurretYawBone))
        yaw = turrets.joints[yaw - 1].parent;
    return FiringBarrel{rig, bone, flags, joint, pitch, yaw, base, tip};
}

static BuilderAimAngles simulatedAim(const sim::MoveState& motion) {
    return {sim::radiansFromBrad(motion.turretYaw), sim::radiansFromBrad(motion.turretPitch),
            sim::radiansFromBrad(motion.turretYaw2), sim::radiansFromBrad(motion.turretPitch2)};
}

BuilderAimAngles UnitScene::primaryPose(sim::UnitId id) const {
    const auto it = launchPoses.find(id.index);
    if (it != launchPoses.end() && it->second.owner == id) return it->second.angles;
    return simulatedAim(store.motion()[id.index]);
}

static BuilderAimAngles launchAngles(const UnitScene& scene, const FiringBarrel& barrel,
                                     sim::UnitId id, const std::array<float, 3>& direction) {
    // A shell's tangent is a vector, not a distant point. In particular it
    // already includes gravity compensation and lead. Do not subtract the
    // trunnion's position from it a second time.
    auto orientation = hullPlacement(scene.visualHull(id));
    orientation.position = {};
    auto local = builderTargetInModel(direction, orientation);
    const auto& rig = barrel.rig.turretAim;
    const auto& joints = barrel.rig.secondaryTurrets.joints;
    const auto& pitchAxis = barrel.pitch ? joints[barrel.pitch - 1].direction : rig.pitchAxis;
    const auto& yawAxis = barrel.yaw ? joints[barrel.yaw - 1].direction : rig.yawAxis;
    if (barrel.yaw) {
        // A turret on an arm or torso inherits that part's rotation. Compose
        // inverse parent rotations from the barrel out, so the outside
        // rotation is undone first when the product acts on the tangent.
        const auto primary = scene.primaryPose(id);
        BoneTransform inverse;
        for (auto index = joints[barrel.yaw - 1].parent; index != 0;) {
            const auto& joint = joints[index - 1];
            if (!joint.slide) {
                const auto& pose = joint.weapon == barrel.rig.turretWeapon ? primary
                    : scene.secondaryAim.at(id.index).byWeapon[joint.weapon].current;
                inverse = rotateJoint(inverse, {}, joint.direction, -joint.rotation(pose));
            }
            index = joint.parent;
        }
        if (barrel.flags & kTurretPitchBone)
            inverse = rotateJoint(inverse, {}, rig.pitchAxis, -primary.pitch);
        if (barrel.flags & kTurretYawBone)
            inverse = rotateJoint(inverse, {}, rig.yawAxis, -primary.yaw);
        local = rotateByQuaternion(inverse.rotation, local);
    }
    auto bore = barrel.tip;
    for (std::size_t i = 0; i < bore.size(); ++i) bore[i] -= barrel.base[i];
    return aimAlong(bore, local, yawAxis, pitchAxis);
}

static void aimBarrel(UnitScene& scene, const FiringBarrel& barrel, sim::UnitId id,
                      const std::array<float, 3>& direction) {
    const auto angles = launchAngles(scene, barrel, id, direction);
    // Bind to the actual hinges, not the label or even the weapon slot.
    // Overcharge can borrow the main gun. Linked barrels can share just yaw.
    const auto& joints = barrel.rig.secondaryTurrets.joints;
    const auto primary = barrel.rig.turretWeapon;
    const auto yawOwner = barrel.yaw ? joints[barrel.yaw - 1].weapon : primary;
    const auto pitchOwner = barrel.pitch ? joints[barrel.pitch - 1].weapon : primary;
    if (yawOwner == primary || pitchOwner == primary) {
        auto [it, inserted] = scene.launchPoses.try_emplace(id.index);
        auto& pose = it->second;
        if (inserted) pose = {id, simulatedAim(scene.store.motion()[id.index])};
        if (yawOwner == primary) pose.angles.yaw = angles.yaw;
        if (pitchOwner == primary) pose.angles.pitch = angles.pitch;
    }
    if (yawOwner != primary || pitchOwner != primary) {
        auto& poses = scene.secondaryAim.at(id.index).byWeapon;
        if (yawOwner != primary) poses[yawOwner].current.yaw = angles.yaw;
        if (pitchOwner != primary) poses[pitchOwner].current.pitch = angles.pitch;
    }
}

static void aimBeam(UnitScene& scene, sim::UnitId id, int weapon, std::uint8_t muzzle,
                    const std::array<float, 3>& target) {
    const auto barrel = firingBarrel(scene, id, static_cast<std::size_t>(weapon), muzzle);
    if (!barrel) return;
    // Unlike a projectile, a beam has a fixed endpoint. Its direction
    // changes when the gun traverses. Recompute from the posed trunnion
    // (tip - barrel length * direction) so long guns don't oscillate.
    const auto& tip = barrel->rig.model->bones[barrel->bone].globalOffset;
    const auto& base = barrel->base;
    const auto type = scene.store.typeAt(id.index);
    const float scale = type < scene.typeScale.size() ? scene.typeScale[type] : 1.0f;
    const float length = scale * std::hypot(tip[0]-base[0], tip[1]-base[1], tip[2]-base[2]);
    auto pivot = hullPlacement(scene.visualHull(id)).position;
    // Bound the parallax solve to four passes; centred pivots converge in two.
    constexpr int maxPasses = 4;
    for (int pass = 0; pass < maxPasses; ++pass) {
        const std::array<float, 3> direction{target[0] - pivot[0], target[1] - pivot[1],
                                             target[2] - pivot[2]};
        const float distance = std::hypot(direction[0], direction[1], direction[2]);
        if (distance == 0) return;
        aimBarrel(scene, *barrel, id, direction);
        if (pass + 1 == maxPasses) return;
        const auto from = scene.weaponMuzzle(id, {}, muzzle, nullptr, weapon);
        if (!from) return;
        auto previous = pivot;
        for (std::size_t i = 0; i < pivot.size(); ++i)
            pivot[i] = (*from)[i] - direction[i] * (length / distance);
        if (pivot == previous) return;
    }
}

void UnitScene::publishLaunchPoses() {
    // Between releases, slew back to the sim's tracking pose rather than
    // snapping the barrel down a tick after launching an arced shot.
    const bool newTick = snapshotCurrent.tick != snapshotPrevious.tick;
    for (auto it = launchPoses.begin(); it != launchPoses.end();) {
        auto& pose = it->second;
        if (!store.alive(pose.owner)) {
            it = launchPoses.erase(it);
            continue;
        }
        if (newTick) {
            const auto& rig = batches[batchOf(store.typeAt(it->first))].turretAim;
            const auto tracking = simulatedAim(store.motion()[it->first]);
            pose.angles = stepBuilderAim(pose.angles, tracking, rig, gAppTickRate.secondsPerTick());
            if (pose.angles.yaw == tracking.yaw && pose.angles.pitch == tracking.pitch) {
                it = launchPoses.erase(it);
                continue;
            }
        }
        ++it;
    }

    // Existing beams are updated before new releases, so a retargeted beam
    // always wins over the previous tick's endpoint.
    for (const auto& beam : combatEffectState.beams) {
        auto target = beam.to;
        if (store.alive(beam.target)) target = hullPlacement(store.transforms()[beam.target.index]).position;
        aimBeam(*this, beam.owner, beam.weaponIndex, beam.muzzleIndex, target);
    }
    for (const auto& shot : events.all()) {
        if (shot.kind != sim::EventKind::WeaponFired && shot.kind != sim::EventKind::BeamFired) continue;
        if (shot.visualWeaponIndex < 0 || !store.alive(shot.unit)) continue;
        const auto type = store.typeAt(shot.unit.index);
        const auto wi = static_cast<std::size_t>(shot.visualWeaponIndex);
        const auto muzzle = firingExit(shot.unit, wi, shot.visualMuzzleIndex);
        if (shot.kind == sim::EventKind::BeamFired) {
            aimBeam(*this, shot.unit, shot.visualWeaponIndex, muzzle,
                    {sim::fxToFloat(shot.at[0]), sim::fxToFloat(shot.at[1]), sim::fxToFloat(shot.at[2])});
            continue;
        }
        if (shot.launchVelocity == std::array<sim::Fx, 3>{}) continue;
        const auto barrel = firingBarrel(*this, shot.unit, wi, muzzle);
        if (!barrel) continue;
        const auto& gun = catalog.def(type)->weapons[wi];
        // A direct primary already passed the simulation's bore gate. The
        // physical exit can differ when a rack has a separate aim marker.
        if (gun.arc == unitdef::BallisticArc::None && !catalog.def(type)->airWinged
            && shot.visualBarrel != std::array<sim::Fx, 3>{}
            && (!separateExit(type, wi, muzzle)
                || (gun.turretDualManipulators && !barrel->rig.turretAim.sharedPitch))) {
            launchPoses.erase(shot.unit.index);
            continue;
        }
        const auto& velocity = shot.launchVelocity;
        aimBarrel(*this, *barrel, shot.unit, {sim::fxToFloat(velocity[0]), sim::fxToFloat(velocity[1]),
                                             sim::fxToFloat(velocity[2])});
    }

    copyLaunchPoses();
}

void UnitScene::copyLaunchPoses() {
    // Only the app's two interpolated snapshots change. Nothing feeds
    // back into the fixed-point simulation or changes the release tick.
    for (const auto& [slot, pose] : launchPoses) {
        const auto view = std::ranges::lower_bound(snapshotCurrent.units, slot, {},
            [](const auto& unit) { return unit.id.index; });
        if (view == snapshotCurrent.units.end() || view->id != pose.owner) continue;
        view->turretYaw = sim::bradFromRadians(pose.angles.yaw);
        view->turretPitch = sim::bradFromRadians(pose.angles.pitch);
    }
}

static std::expected<std::array<float, 3>, const char*>
trialBore(const UnitScene& scene, const sim::Event& shot) {
    const auto id = shot.unit;
    const auto wi = static_cast<std::size_t>(shot.visualWeaponIndex);
    if (shot.visualBarrel != std::array<sim::Fx, 3>{}
        && (!scene.store.alive(id) || (!scene.launchPoses.contains(id.index)
            && !scene.separateExit(scene.store.typeAt(id.index), wi, shot.visualMuzzleIndex)))) {
        return std::array{sim::fxToFloat(shot.visualBarrel[0]), sim::fxToFloat(shot.visualBarrel[1]),
                          sim::fxToFloat(shot.visualBarrel[2])};
    }
    const auto barrel = firingBarrel(scene, id, wi, scene.firingExit(id, wi, shot.visualMuzzleIndex));
    if (!barrel) return std::unexpected(barrel.error());
    auto [rig, bone, flags, joint, pitch, yaw, base, tip] = *barrel;

    // Pose both ends in mesh space. A shared recoil translation cancels,
    // as do hull translation and uniform scale. Keep short barrels precise.
    const auto primary = scene.primaryPose(id);
    if (joint) {
        scene.poseSecondaryMuzzle(base, rig, bone, id, false, primary);
        scene.poseSecondaryMuzzle(tip, rig, bone, id, false, primary);
    }
    base = applyBuilderAim(base, flags, rig.turretAim, primary);
    tip = applyBuilderAim(tip, flags, rig.turretAim, primary);
    const auto& hull = scene.visualHull(id);
    return boneWorldPosition({.translation = {tip[0] - base[0], tip[1] - base[1], tip[2] - base[2]}},
                             {.rotationX = sim::radiansFromBrad(hull.pitch),
                              .rotationY = sim::radiansFromBrad(hull.heading),
                              .rotationZ = sim::radiansFromBrad(hull.roll)});
}

std::expected<float, const char*> UnitScene::trialAlignment(const sim::Event& shot) const {
    const auto bore = trialBore(*this, shot);
    if (!bore) return std::unexpected(bore.error());
    auto direction = shot.launchVelocity;
    if (shot.kind == sim::EventKind::BeamFired) {
        // The beam starts at the same corrected exit the effects draw.
        const auto origin = combatVisualEvent(shot).at2;
        for (std::size_t axis = 0; axis < 3; ++axis) direction[axis] = shot.at[axis] - origin[axis];
    }
    if (direction == std::array<sim::Fx, 3>{}) return std::unexpected("zero-direction");
    double dot = 0, boreSquared = 0, speedSquared = 0;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const double b = (*bore)[axis];
        const double v = sim::fxToFloat(direction[axis]);
        dot += b * v;
        boreSquared += b * b;
        speedSquared += v * v;
    }
    const double length = std::sqrt(boreSquared * speedSquared);
    if (!(length > 0) || !std::isfinite(length)) return std::unexpected("invalid-bore");
    return static_cast<float>(std::acos(std::clamp(dot / length, -1.0, 1.0))
                              * 180.0 / std::numbers::pi);
}

std::optional<float> UnitScene::drawnAlignment(const sim::Event& shot) const {
    const auto where = drawnAt(shot.unit);
    if (!where) return std::nullopt;
    const auto wi = static_cast<std::size_t>(shot.visualWeaponIndex);
    const auto muzzle = firingExit(shot.unit, wi, shot.visualMuzzleIndex);
    const auto barrel = firingBarrel(*this, shot.unit, wi, muzzle);
    if (!barrel || &batches[where->batch] != &barrel->rig) return std::nullopt;
    const auto& rig = barrel->rig;
    const auto& instance = rig.instances[where->instance];
    auto base = barrel->base;
    auto tip = barrel->tip;
    if (barrel->joint) {
        // Read the actual GPU palette, not the angles that should have
        // produced it. A common translation cancels in the bore direction.
        const auto stride = rig.secondaryTurrets.joints.size();
        const auto& pose = rig.secondaryPoses.at(where->instance * stride + barrel->joint - 1);
        base = rotateByQuaternion(pose.rotation, base);
        tip = rotateByQuaternion(pose.rotation, tip);
    }
    std::array<float, 3> direction;
    if (shot.kind == sim::EventKind::BeamFired) {
        const auto from = weaponMuzzle(shot.unit, {}, muzzle, &instance, shot.visualWeaponIndex);
        if (!from) return std::nullopt;
        for (std::size_t i = 0; i < direction.size(); ++i)
            direction[i] = sim::fxToFloat(shot.at[i]) - (*from)[i];
    } else {
        for (std::size_t i = 0; i < direction.size(); ++i)
            direction[i] = sim::fxToFloat(shot.launchVelocity[i]);
    }
    return instance.barrelAlignmentErrorDegrees(rig.turretAim, barrel->bone, base, tip, direction);
}

void UnitScene::logTrialAlignment() const {
    const auto tick = static_cast<unsigned long long>(events.frame());
    for (const auto& shot : events.all()) {
        if (shot.kind != sim::EventKind::WeaponFired && shot.kind != sim::EventKind::BeamFired) continue;
        const auto degrees = trialAlignment(shot);
        if (degrees) {
            rm::log::writef(rm::log::Level::Info, "trial-aim",
                "unit=%u:%u weapon=%s metric=rig_vs_%s error_deg=%.3f draw_tick=%llu weapon_index=%d",
                shot.unit.index, shot.unit.generation, shot.visualId.c_str(),
                shot.kind == sim::EventKind::BeamFired ? "beam" : "launch",
                static_cast<double>(*degrees), tick, shot.visualWeaponIndex);
        } else {
            rm::log::writef(rm::log::Level::Info, "trial-aim",
                "unit=%u:%u weapon=%s error_deg=unavailable reason=%s draw_tick=%llu weapon_index=%d",
                shot.unit.index, shot.unit.generation, shot.visualId.c_str(),
                degrees.error(), tick, shot.visualWeaponIndex);
        }
    }
}

// One visible-unit pass per simulation tick, shared by captures and the live
// window. Spawn effects only for known contacts, not just visible ground.
void UnitScene::emitUnitEffects(std::vector<rm::Particle>& out, const rm::HeightField& field) {
    for (const auto& unit : snapshotCurrent.units) {
        if (out.size() >= rm::kMaxParticles) break;
        const auto batch = batchOf(unit.type);
        if (batch >= batches.size() || !batches[batch].model || !visibleToViewer(unit.id)) continue;
        const auto* def = catalog.def(unit.type);
        if (!def) continue;
        const auto& model = *batches[batch].model;
        emitDamageEffects(out, *this, unit.id, *def, model, field, snapshotCurrent.tick);
        if (def->canFly)
            emitAircraftEffects(out, *this, unit.id, *def, model, field, snapshotCurrent.tick);
        if (hasWater)
            emitNavalEffects(out, *this, unit.id, *def, model, field, snapshotCurrent.tick);
    }
}

/// Builds the roster from the whole blueprint corpus.
///
/// EVERY unit, once, at scene setup — because "which is the T1 extractor for this faction" is a
/// question about the whole set and cannot be answered from one file (`core/data/Roster.hpp`).
/// The 568 parses cost a few tens of milliseconds against a scene load that already reads
/// hundreds of meshes and textures.
[[nodiscard]] rm::data::Roster buildRoster(const rm::vfs::Vfs& content) {
    std::vector<rm::unitdef::UnitDef> defs;
    std::vector<std::string> ids;
    for (const std::string& path : content.list("/units", ".bp")) {
        if (!path.ends_with("_unit.bp")) {
            continue;
        }
        const std::optional<std::vector<std::byte>> bytes = content.read(path);
        if (!bytes) {
            continue;
        }
        const std::string_view source{reinterpret_cast<const char*>(bytes->data()),
                                      bytes->size()};
        auto def = rm::unitbp::load(source, path);
        if (!def) {
            continue;  // a blueprint this engine cannot read is not in the roster, and that is
                       // reported by the roster being short rather than by failing the load
        }
        for (rm::unitdef::Weapon& weapon : def->weapons) {
            if (!weapon.countedProjectile || weapon.projectileId.empty()) {
                continue;
            }
            const auto projectile = content.read(weapon.projectileId);
            if (!projectile) {
                continue;
            }
            const std::string_view projectileSource{
                reinterpret_cast<const char*>(projectile->data()), projectile->size()};
            if (auto traits = rm::unitbp::loadProjectileTraits(projectileSource)) {
                weapon.projectileTraits = *traits;
            }
        }
        ids.push_back(def->name);
        defs.push_back(std::move(*def));
    }
    return rm::data::Roster::build(defs, ids);
}

/// A float world position as the fixed-point triple the geometry functions take.
///
/// The other half of the boundary: map markers, mouse picks and construction sites are all
/// authored or produced in floats, and this is where they become sim values. Named rather than
/// written out, because a three-element brace list of conversions at a dozen call sites is
/// where a transposed axis hides.
[[nodiscard]] std::array<rm::sim::Fx, 3> fxPoint(const std::array<float, 3>& position) {
    return {rm::sim::fxFromFloat(position[0]), rm::sim::fxFromFloat(position[1]),
            rm::sim::fxFromFloat(position[2])};
}

/// A `Transform` from the float position and yaw a placement helper produced.
///
/// The boundary between the placement code — which works in floats because it reads the map
/// and the blueprints — and the store, which is fixed point. One function so the conversion
/// reads the same at every spawn site.
[[nodiscard]] rm::sim::Transform transformAt(const std::array<float, 3>& position,
                                             float yaw) {
    rm::sim::Transform transform;
    transform.x = rm::sim::fxFromFloat(position[0]);
    transform.y = rm::sim::fxFromFloat(position[1]);
    transform.z = rm::sim::fxFromFloat(position[2]);
    transform.heading = rm::sim::bradFromRadians(yaw);
    return transform;
}



/// The one writer. Throws through `TickRate`'s constructor if the rate is outside 5–50 Hz,
/// which is what makes an out-of-range `--tick-rate` a startup error rather than a clamp.
void setAppTickRate(std::uint32_t ticksPerSecond) {
    gAppTickRate = rm::sim::TickRate{ticksPerSecond};
}


/// Rebuilds the wreck decals from the features, if any have been added since the last time.
///
/// THE PROJECTION (§7 P6.2). `sim::Feature` is the fact — a place, a size, what died there —
/// and this is the geometry for it, which is the renderer's business and crosses back into
/// floats here. Rebuilt from scratch rather than appended to, because "derive the drawing from
/// the state" is the property worth having: an append-only buffer and an append-only store are
/// two records of the same thing that can disagree, and the whole point of P6.2 is that there
/// is one.
///
/// Guarded on the count so a match that kills nothing this tick does no work. Cheap even when
/// it does fire: a wreck is a handful of triangles and a long match leaves tens of them.
namespace {
/// One impact's scorch: a boot-print for a blast-less direct hit, not a crater —
/// the wrecks own the drama and hundreds of these share the ground. Twelve
/// segments keeps a full cap cheap.
inline constexpr float kImpactMarkRadiusElmos = 2.5f;  // elmos (legacy blast-less mark)
inline constexpr int kImpactMarkSegments = 12;
/// Retail sizes scorch from the explosion scale (`defaultexplosions.lua`
/// C-290): scale above 1.2 lays a decal at x3, otherwise a splat at x4. The
/// mark carries the shot's blast radius in elmos (Combat.hpp C-290), so the
/// scale is recovered by dividing back through 8 elmos per ogrid (Scmap.hpp
/// `kElmosPerOgrid`): radius/8 <= 1.2 draws x4, above draws x3.
inline constexpr float kImpactMarkScaleSplit = 1.2f;  // (C-290 `CreateScorchMark` gate)
inline constexpr float kImpactMarkSplatFactor = 4.0f;  // (C-290 splat x4)
inline constexpr float kImpactMarkDecalFactor = 3.0f;  // (C-290 decal x3)
/// Retail lays one of 10 splat textures (`scorch_001`-`010_albedo`) or one of
/// 10 decal textures (the same `scorch_001`-`010_albedo` names in
/// `ScorchDecalTextures`, `defaultexplosions.lua:234-244`) per scorch, picked
/// at random (`defaultexplosions.lua` C-290). The pick is the mark's own
/// position bits through one more splitmix32 round — replay-identical, off
/// the sim RNG (C-297), presentation only. Blast-less direct hits ride the
/// splat path. Counts, not indices into a texture this engine uploads: the
/// FA-PRESENT projection owns the sampling.
inline constexpr int kImpactMarkSplatTextures = 10;  // (C-290 `scorch_001`-`010`)
inline constexpr int kImpactMarkDecalTextures = 10;  // (C-290 `ScorchDecalTextures:234-244`)
[[nodiscard]] int impactMarkTexture(float x, float z, float blastRadiusElmos) noexcept {
    const float scale = blastRadiusElmos / 8.0f;  // ogrids (C-290 scale)
    const int choices = (blastRadiusElmos > 0.0f && scale > kImpactMarkScaleSplit)
                            ? kImpactMarkDecalTextures
                            : kImpactMarkSplatTextures;
    std::uint32_t bits = static_cast<std::uint32_t>(std::llround(
                             static_cast<double>(x) * 4096.0))  // 1/4096 elmo
                         * 0x85EBCA6Bu
                       ^ static_cast<std::uint32_t>(std::llround(
                             static_cast<double>(z) * 4096.0))  // 1/4096 elmo
                             * 0x9E3779B1u;
    bits ^= bits >> 16;  // splitmix32 finaliser
    bits *= 0x7FEB352Du;
    bits ^= bits >> 15;
    bits *= 0x846CA68Bu;
    bits ^= bits >> 16;
    bits ^= bits >> 13;  // one more round past the rotation stream
    bits *= 0x5BD1E995u;
    bits ^= bits >> 16;
    return static_cast<int>(bits % static_cast<std::uint32_t>(choices));
}
/// Retail's LOD pick for one scorch (`defaultexplosions.lua:211,215` C-290):
/// both `CreateScorchMarkSplat` and `CreateScorchMarkDecal` pass
/// `GetRandomFloat(200,350)`. The pick is the mark's own position bits
/// through one more splitmix32 round past the texture stream —
/// replay-identical, off the sim RNG (C-297), presentation only.
inline constexpr int kImpactMarkLodMin = 200;  // (C-290 `GetRandomFloat(200,350)`)
inline constexpr int kImpactMarkLodMax = 350;  // (C-290 `GetRandomFloat(200,350)`)
[[nodiscard]] int impactMarkLod(float x, float z) noexcept {
    std::uint32_t bits = static_cast<std::uint32_t>(std::llround(
                             static_cast<double>(x) * 4096.0))  // 1/4096 elmo
                         * 0x85EBCA6Bu
                       ^ static_cast<std::uint32_t>(std::llround(
                             static_cast<double>(z) * 4096.0))  // 1/4096 elmo
                             * 0x9E3779B1u;
    bits ^= bits >> 16;  // splitmix32 finaliser
    bits *= 0x7FEB352Du;
    bits ^= bits >> 15;
    bits *= 0x846CA68Bu;
    bits ^= bits >> 16;
    bits ^= bits >> 11;  // one more round past the texture stream
    bits *= 0x27D4EB2Fu;
    bits ^= bits >> 15;
    return kImpactMarkLodMin
           + static_cast<int>(bits
                              % static_cast<std::uint32_t>(kImpactMarkLodMax - kImpactMarkLodMin
                                                           + 1));
}
[[nodiscard]] float impactMarkRadius(float blastRadiusElmos) noexcept {
    if (!(blastRadiusElmos > 0.0f)) {
        return kImpactMarkRadiusElmos;  // elmos (legacy blast-less mark)
    }
    // Elmos per ogrid: 8 (Scmap.hpp `kElmosPerOgrid`), written out so this
    // app-side projection does not include a map header for one divisor.
    const float scale = blastRadiusElmos / 8.0f;  // ogrids (C-290 scale)
    const float factor = scale > kImpactMarkScaleSplit ? kImpactMarkDecalFactor
                                                      : kImpactMarkSplatFactor;
    return blastRadiusElmos * factor;  // elmos (C-290 x3/x4)
}
/// A per-weapon `OnImpact` decal's authored draw size in elmos (C-484): the
/// script lays its own texture at its own size, NOT the blast-derived
/// splat/decal split. `BaseScorch` keeps the split; every other value draws
/// what its corpus script states — the sonance crater pair's wider 12-elmo
/// albedo (the 10-elmo normals ride the same mark), proton `scorch_011` at
/// 10, napalm `scorch_001` at 3.75-5, EMP `nuke_scorch_001`
/// at 28, frag `scorch_004` at 2.25-3.75, zhanasee
/// `Scorch_012` at 40. The blast radius still sizes the base scorch when a
/// scripted shot ALSO scorches through its base class (all call their parent after).
[[nodiscard]] float impactMarkScriptedRadius(UnitScene::ImpactMarkScript script,
                                             float blastRadiusElmos, float angle) noexcept {
    using Script = UnitScene::ImpactMarkScript;
    switch (script) {
        case Script::SonanceCrater: return 12.0f;  // elmos (albedo half of :19-20)
        case Script::ProtonScorch: return 10.0f;  // elmos (`CIFArtilleryProton01:15`)
        case Script::NapalmScorch: return std::lerp(3.75f, 5.f, angle / (2.f * std::numbers::pi_v<float>));
        case Script::EmpScorch: return 28.0f;  // elmos (`CIFEMPFluxWarhead02:116`)
        case Script::FragScorch: return std::lerp(2.25f, 3.75f, angle / (2.f * std::numbers::pi_v<float>));
        case Script::ZhanaseeScorch: return 40.0f;  // elmos (`SBOZhanaseeBomb01:29`)
        case Script::AntimatterScorch: return 16.0f;  // elmos (`FxSplatScale` 8 x2 albedo, `:95`)
        case Script::AntimatterShellScorch: return 16.0f;  // elmos (`FxSplatScale` 8 x2 albedo, `:118`)
        case Script::AntimatterSmallScorch: return 8.0f;  // elmos (`FxSplatScale` 4 x2 albedo, `:118`)
        case Script::SmallYieldScorch: return 6.0f;  // elmos (`:284` splat)
        case Script::QuarkSplat: return 12.0f;  // `aeonprojectiles.lua`: CreateScorchMarkSplat(self, 3)
        case Script::StrategicNukeCrater: return 50.0f;  // elmos (`UEFNukeEffectController01:50-51`)
        case Script::QuantumCrater: return 50.0f;  // elmos (`AIFQuantumWarhead02:119-120`)
        case Script::SeraphimNukeCrater: return 300.0f;  // elmos (`SeraphimNukeEffectController01:187`)
        case Script::ScuDeathCrater: return 20.0f;  // elmos (`SCUDeath01_script.lua` crater pair)
        case Script::OhwalliScorch: return 80.0f;  // elmos (`SBOOhwalliBombEffectController01:75`)
        case Script::CybranProtonScorch: return 12.0f;  // elmos (`cybranprojectiles.lua:79`)
        case Script::BaseScorch: break;
    }
    return impactMarkRadius(blastRadiusElmos);
}
/// A scripted mark's authored decal duration, in seconds (C-484): each
/// per-weapon `OnImpact` passes its own `duration` to `CreateDecal` — napalm
/// 15 (`TIFNapalmCarpetBomb01_script.lua:13`), frag 15
/// (`AIFFragmentationSensorShell03_script.lua:20`), proton 200
/// (`CIFArtilleryProton01_script.lua:15`), zhanasee 200
/// (`SBOZhanaseeBomb01_script.lua:29`), sonance 300
/// (`AIFSonanceShell02_script.lua:19-20`), EMP 0 = permanent
/// (`CIFEMPFluxWarhead02_script.lua:116`), quantum 0 = permanent
/// (`AIFQuantumWarhead02_script.lua:119-120`). `BaseScorch` keeps the 300-600
/// s spread. Zero reads as permanent. Presentation only, never hashed.
[[nodiscard]] float impactMarkScriptedLifetimeSeconds(UnitScene::ImpactMarkScript script) noexcept {
    using Script = UnitScene::ImpactMarkScript;
    switch (script) {
        case Script::SonanceCrater: return 300.0f;  // s (`:19-20` LOD arg)
        case Script::ProtonScorch: return 200.0f;  // s (`:15`)
        case Script::NapalmScorch: return 15.0f;  // s (`:13`)
        case Script::EmpScorch: return 0.0f;  // s (`:116` permanent)
        case Script::FragScorch: return 15.0f;  // s (`:20`)
        case Script::ZhanaseeScorch: return 200.0f;  // s (`:29`)
        case Script::QuantumCrater: return 0.0f;  // s (`:119-120` permanent)
        case Script::StrategicNukeCrater: return 0.0f;  // s (`:50-52` permanent)
        case Script::SeraphimNukeCrater: return 0.0f;  // s (`SeraphimNukeEffectController01:187-188` permanent)
        case Script::AntimatterScorch: return 50.0f;  // s (`terranprojectiles.lua:95`)
        case Script::AntimatterShellScorch: return 30.0f;  // s (`terranprojectiles.lua:118`)
        case Script::AntimatterSmallScorch: return 30.0f;  // s (`terranprojectiles.lua:118`)
        case Script::SmallYieldScorch: return 200.0f;  // s (`terranprojectiles.lua:284`)
        case Script::OhwalliScorch: return 0.0f;  // s (`:75-76` permanent)
        case Script::ScuDeathCrater: return 0.0f;  // s (`SCUDeath01_script.lua` duration 0 = permanent)
        case Script::QuarkSplat: break;  // s (base 300-600 s spread, `defaultexplosions.lua:211`)
        case Script::CybranProtonScorch: return 200.0f;  // s (`cybranprojectiles.lua:79`)
        case Script::BaseScorch: break;
    }
    return -1.0f;  // (base spread, not a fixed duration)
}
/// A scripted mark's texture stream (C-484): past the base ten
/// (`scorch_001`-`010`), so the FA-PRESENT projection samples the weapon's
/// own texture rather than the splat/decal stream. Base marks keep 0..9.
[[nodiscard]] int impactMarkScriptedTexture(UnitScene::ImpactMarkScript script, int base) noexcept {
    using Script = UnitScene::ImpactMarkScript;
    switch (script) {
        case Script::SonanceCrater: return 10;  // `crater_radial01_*` pair
        case Script::ProtonScorch: return 11;  // `scorch_011_albedo`
        case Script::NapalmScorch: return 12;  // `scorch_001_albedo` scripted draw
        case Script::EmpScorch: return 13;  // `nuke_scorch_001_albedo`
        case Script::FragScorch: return 14;  // `scorch_004_albedo` scripted draw
        case Script::ZhanaseeScorch: return 15;  // `Scorch_012_albedo` scripted draw
        case Script::QuantumCrater: return 16;  // `Crater01_albedo` scripted draw
        case Script::StrategicNukeCrater: return 18;  // `Crater01_albedo` through the nuke controller (`:50-52`)
        case Script::SeraphimNukeCrater: return 15;  // `Scorch_012_albedo` through the Seraphim nuke controller (`:187`)
        case Script::AntimatterScorch: return 19;  // `nuke_scorch_002_albedo` scripted draw
        case Script::AntimatterShellScorch: return 19;  // `nuke_scorch_002_albedo` scripted draw
        case Script::AntimatterSmallScorch: return 19;  // `nuke_scorch_002_albedo` scripted draw
        case Script::SmallYieldScorch: return 20;  // `scorch_008_albedo` scripted draw
        case Script::OhwalliScorch: return 21;  // `Scorch_012_albedo` scripted draw through `SBOOhwalliBombEffectController01:75`
        case Script::ScuDeathCrater: return 16;  // `Crater01_albedo` scripted draw through `SCUDeath01`
        case Script::QuarkSplat: break;  // base ten stream, `defaultexplosions.lua:222-232`
        case Script::CybranProtonScorch: return 11;  // `scorch_011_albedo` scripted draw
        case Script::BaseScorch: break;
    }
    return base;
}
/// Retail scorch lifetime floor in seconds (`defaultexplosions.lua` C-290:
/// lifetime 300-600); each mark retires at its own point in the spread,
/// derived from the mark's own position bits like the rotation angle below —
/// replay-identical, off the sim RNG (C-297). Presentation only, never hashed.
inline constexpr float kImpactMarkLifetimeSecondsMin = 300.0f;  // s (C-290 floor)
inline constexpr float kImpactMarkLifetimeSecondsWidth = 300.0f;  // s (C-290 600-300 spread)
/// Retail's `ScorchThread` fixed lifetimes (`lua/sim/collisionbeams/*_collisionbeam.lua`
/// C-290): the thread lays `CreateSplat` directly, so the lifetime arg is the
/// class's own — per-class, via `beamClassLifetimeSeconds` (quantum 150,
/// hiro 70, ultra pair 50, the rest 100). Per-mark; this engine never floors
/// one class to another.
/// Retail rotates every scorch by 0..2pi (`defaultexplosions.lua` C-290). The
/// engine has no texture to orient — the fan is rotationally symmetric — so the
/// angle buys per-mark variety, not fidelity. Derived from the mark's own bits
/// (splitmix32 on the position hash), never the sim RNG (C-297): the same mark
/// draws the same angle on every replay. Radians (C-290's `2*math.pi` range).
[[nodiscard]] float impactMarkRotation(float x, float z) noexcept {
    std::uint32_t bits = static_cast<std::uint32_t>(std::llround(
                             static_cast<double>(x) * 4096.0))  // 1/4096 elmo
                         * 0x9E3779B1u
                       ^ static_cast<std::uint32_t>(std::llround(
                             static_cast<double>(z) * 4096.0))  // 1/4096 elmo
                             * 0x85EBCA6Bu;
    bits ^= bits >> 16;  // splitmix32 finaliser
    bits *= 0x7FEB352Du;
    bits ^= bits >> 15;
    bits *= 0x846CA68Bu;
    bits ^= bits >> 16;
    return static_cast<float>(static_cast<double>(bits) / 4294967296.0
                              * 6.283185307179586);  // rad, 0..2pi (C-290)
}
/// Each mark's own retirement point (`defaultexplosions.lua` C-290 for blast
/// marks: floor plus a 0..300 s offset from the mark's own position bits —
/// the same splitmix32 stream as the rotation angle, replay-identical and off
/// the sim RNG (C-297); beam-thread marks retire at their own thread's
/// `CreateSplat` lifetime instead). Ticks, via the tick rate rather than a
/// tick literal. Presentation only, never hashed.
[[nodiscard]] rm::TickIndex impactMarkLifetime(const UnitScene::ImpactMark& mark) noexcept {
    if (mark.beamThread) {
        return gAppTickRate.ticks(rm::sim::seconds(mark.beamLifetimeSeconds));  // ticks (C-290)
    }
    if (mark.script != UnitScene::ImpactMarkScript::BaseScorch
        && mark.script != UnitScene::ImpactMarkScript::QuarkSplat) {
        const float authored = impactMarkScriptedLifetimeSeconds(mark.script);  // s (C-484)
        if (authored <= 0.0f) {
            return std::numeric_limits<rm::TickIndex>::max();  // ticks (retail duration 0 = permanent)
        }
        return gAppTickRate.ticks(rm::sim::seconds(authored));  // ticks (C-484)
    }
    std::uint32_t bits = static_cast<std::uint32_t>(std::llround(
                             static_cast<double>(mark.x) * 4096.0))  // 1/4096 elmo
                         * 0x9E3779B1u
                       ^ static_cast<std::uint32_t>(std::llround(
                             static_cast<double>(mark.z) * 4096.0))  // 1/4096 elmo
                             * 0x85EBCA6Bu;
    bits ^= bits >> 16;  // splitmix32 finaliser
    bits *= 0x7FEB352Du;
    bits ^= bits >> 15;
    const float unit = static_cast<float>(static_cast<double>(bits) / 4294967296.0);  // 0..1
    const float seconds = kImpactMarkLifetimeSecondsMin  // s (C-290)
                          + unit * kImpactMarkLifetimeSecondsWidth;  // s (C-290 spread)
    return gAppTickRate.ticks(rm::sim::seconds(seconds));  // ticks (C-290)
}


} // namespace

UnitScene::ImpactMark makeImpactMark(float x, float z, float blastRadiusElmos,
                                     TickIndex tick, UnitScene::ImpactMarkScript script) {
    return UnitScene::ImpactMark{
        .tick = tick,
        .x = x,
        .z = z,
        .blastRadiusElmos = blastRadiusElmos,
        .textureIndex = impactMarkScriptedTexture(script, impactMarkTexture(x, z, blastRadiusElmos)),
        .lod = impactMarkLod(x, z),
        .script = script};
}

void noteImpactMark(UnitScene& scene, float x, float z, float blastRadiusElmos,
                    rm::TickIndex tick, UnitScene::ImpactMarkScript script, bool beamThread,
                    float beamLifetimeSeconds) {
    if (scene.impactMarks.size() >= UnitScene::kMaxImpactMarks) {
        scene.impactMarks.erase(scene.impactMarks.begin(),
                                scene.impactMarks.begin() + 64);
    }
    auto& mark = scene.impactMarks.emplace_back(makeImpactMark(x, z, blastRadiusElmos, tick, script));
    mark.beamLifetimeSeconds = beamLifetimeSeconds;
    mark.beamThread = beamThread;
    ++scene.impactMarksRevision;
}
UnitScene::ImpactMarkScript scriptTagForProjectile(std::string_view projectileId) noexcept {
    using Script = UnitScene::ImpactMarkScript;
    // The filename stem names the script family (`.../NAME/NAME_proj.bp`):
    // match the live corpus decal writers (C-484) — trail-thread splats
    // (`ShellTankTerran01`) lay nothing on impact, so those ride base scorch.
    // Death weapons bypass the impact drain: a commander dies through its
    // scripted effect CONTROLLER (`UEFNukeEffectController01`,
    // `SCUDeath01`), whose own stem never flies as a shot — map it alongside
    // the missile that spawns it.
    const auto stem = projectileId.substr(projectileId.find_last_of('/') + 1);
    if (stem.starts_with("AIFQuantumWarhead02")) return Script::QuantumCrater;
    if (stem.starts_with("AIFSonanceShell02")) return Script::SonanceCrater;
    if (stem.starts_with("SIFSuthanusArtilleryShell02")) return Script::SonanceCrater;
    if (stem.starts_with("CIFArtilleryProton01")) return Script::ProtonScorch;
    if (stem.starts_with("TIFNapalmCarpetBomb02")) return Script::NapalmScorch;
    if (stem.starts_with("TIFAntiMatterShells01")) return Script::AntimatterShellScorch;
    if (stem.starts_with("TIFNapalmCarpetBomb01")) return Script::NapalmScorch;
    if (stem.starts_with("CIFEMPFluxWarhead02")) return Script::EmpScorch;
    if (stem.starts_with("AIFFragmentationSensorShell03")) return Script::FragScorch;
    if (stem.starts_with("TIFHETacticalNuclearShell01")) return Script::AntimatterScorch;
    if (stem.starts_with("TIFAntiMatterShells02")) return Script::AntimatterSmallScorch;
    if (stem.starts_with("TIFSmallYieldNuclearBomb01")) return Script::SmallYieldScorch;
    if (stem.starts_with("CIFProtonBomb01")) return Script::CybranProtonScorch;
    if (stem.starts_with("AIFBombQuark01")) return Script::QuarkSplat;
    if (stem.starts_with("TIFMissileNukeCDR")) return Script::StrategicNukeCrater;
    if (stem.starts_with("TIFMissileNuke02")) return Script::StrategicNukeCrater;
    if (stem.starts_with("TIFMissileNuke01")) return Script::StrategicNukeCrater;
    if (stem.starts_with("UEFNukeEffectController01")) return Script::StrategicNukeCrater;
    if (stem.starts_with("SIFExperimentalStrategicMissile01")) return Script::SeraphimNukeCrater;
    if (stem.starts_with("SBOInfernoExperimentalStrategicBomb01")) return Script::SeraphimNukeCrater;
    if (stem.starts_with("SBOZhanaseeBomb01")) return Script::ZhanaseeScorch;
    if (stem.starts_with("SBOOhwalliStrategicBomb01")) return Script::OhwalliScorch;
    if (stem.starts_with("SIFInainoStrategicMissile01")) return Script::OhwalliScorch;
    if (stem.starts_with("SIFInainoStrategicMissile02")) return Script::OhwalliScorch;
    if (stem.starts_with("SCUDeath01")) return Script::ScuDeathCrater;
    return Script::BaseScorch;
}
[[nodiscard]] bool scriptTagMarksHull(UnitScene::ImpactMarkScript script) noexcept {
    using Script = UnitScene::ImpactMarkScript;
    switch (script) {
        // `AIFSonanceShell02_script.lua` lays the crater pair with no
        // `TargetType` test; `SIFSuthanusArtilleryShell02_script.lua` refuses
        // only Shield/Water/UnitAir, so a ground-unit strike still lays it;
        // `TIFNapalmCarpetBomb01/02_script.lua` refuses only Water; and
        // `AIFFragmentationSensorShell03_script.lua` lays with no test.
        case Script::SonanceCrater: return true;
        case Script::NapalmScorch: return true;
        case Script::FragScorch: return true;
        case Script::BaseScorch:
        case Script::ProtonScorch:
        case Script::EmpScorch:
        case Script::AntimatterScorch:
        case Script::AntimatterShellScorch:
        case Script::AntimatterSmallScorch:
        case Script::SmallYieldScorch:
        case Script::QuarkSplat:
        case Script::ZhanaseeScorch:
        case Script::CybranProtonScorch:
        case Script::StrategicNukeCrater:
        case Script::QuantumCrater:
        case Script::SeraphimNukeCrater:
        case Script::ScuDeathCrater:
        case Script::OhwalliScorch: return false;
    }
    return false;
}
/// Whether a collision-beam class forks `ScorchThread` (C-290): the 10 thread
/// bodies in `lua/sim/collisionbeams/*_collisionbeam.lua` whose `OnImpact`
/// forks the thread on a non-shield/water/air impact, plus the two subclasses
/// that inherit it (`MicrowaveLaserCollisionBeam02` from `...01`,
/// `Ultra...02` from `Ultra`). The `SCCollisionBeam` base and the 5 remaining
/// leaves state no thread. Unknown names return true — an unmapped class is a
/// content gap, not a proved opt-out. Presentation only, never hashed.
[[nodiscard]] bool beamClassScorches(std::string_view beamClass) noexcept {
    // The 5 scorch-less leaves (C-290): no `ScorchThread` in their class body
    // and no scorching parent.
    return beamClass != "GinsuCollisionBeam"
           && beamClass != "ParticleCannonCollisionBeam"
           && beamClass != "ZapperCollisionBeam"
           && beamClass != "DisruptorBeamCollisionBeam"
           && beamClass != "TractorClawCollisionBeam";
}
/// A collision-beam class's `ScorchThread` `CreateSplat` lifetime, in seconds
/// (`lua/sim/collisionbeams/*_collisionbeam.lua` C-290, the 7th arg — the
/// `duration`): quantum 150, hiro 70, ultra pair 50, orbital/unstable-phason/
/// microwaves/phason/experimental-phason/lightning-surface 100.
/// `MicrowaveLaserCollisionBeam02`/`UltraChromatic...02` inherit their
/// parent's thread. Unknown/empty names read as the 100 common case — the
/// same default the scorch gate applies. Presentation only, never hashed.
[[nodiscard]] float beamClassLifetimeSeconds(std::string_view beamClass) noexcept {
    if (beamClass == "QuantumBeamGeneratorCollisionBeam") {
        return 150.0f;  // s (`quantumbeamgeneratorcollisionbeam.lua:53`)
    }
    if (beamClass == "TDFHiroCollisionBeam") {
        return 70.0f;  // s (`tdfhirocollisionbeam.lua:50`)
    }
    if (beamClass == "UltraChromaticBeamGeneratorCollisionBeam"
        || beamClass == "UltraChromaticBeamGeneratorCollisionBeam02") {
        return 50.0f;  // s (`ultrachromaticbeamgeneratorcollisionbeam.lua:52`)
    }
    return 100.0f;  // s (orbital, microwaves, phason, unstable phason, experimental phason, lightning-surface)
}
/// A collision-beam class's `ScorchThread` `CreateSplat` LOD (C-290, the 6th
/// arg — the `lodParam`): quantum/microwaves/phason/orbital-lightning bodies
/// 200, unstable phason and orbital death laser 250, hiro 100, ultra pair 70,
/// experimental phason and lightning-surface 100. `MicrowaveLaser02`/`Ultra02`
/// inherit their parent's thread. Unknown/empty names read as the 100 common
/// case — the same default the scorch gate applies. Presentation only, never
/// hashed.
[[nodiscard]] int beamClassLod(std::string_view beamClass) noexcept {
    if (beamClass == "QuantumBeamGeneratorCollisionBeam"
        || beamClass == "MicrowaveLaserCollisionBeam01"
        || beamClass == "MicrowaveLaserCollisionBeam02"
        || beamClass == "PhasonLaserCollisionBeam") {
        return 200;  // (`quantumbeamgeneratorcollisionbeam.lua:53`, `:52` x2)
    }
    if (beamClass == "UnstablePhasonLaserCollisionBeam"
        || beamClass == "OrbitalDeathLaserCollisionBeam") {
        return 250;  // (`unstablephasonlasercollisionbeam.lua:62`, `orbitaldeathlasercollisionbeam.lua:53`)
    }
    if (beamClass == "UltraChromaticBeamGeneratorCollisionBeam"
        || beamClass == "UltraChromaticBeamGeneratorCollisionBeam02") {
        return 70;  // (`ultrachromaticbeamgeneratorcollisionbeam.lua:52`)
    }
    return 100;  // (hiro, experimental phason, lightning-surface, and the common default)
}
/// A collision-beam class's `ScorchThread` opening `CreateSplat` size, in
/// elmos (`lua/sim/collisionbeams/*_collisionbeam.lua` C-290, the 4th/5th
/// args): the `size` local's first-pass band — quantum/orbital 3.5+Random*3.5,
/// experimental phason 4+Random*1, microwaves/phason 1.5+Random*1.5,
/// lightning-surface 1.1+Random*1.1, ultra pair 1+Random*1, hiro 1.5+Random*1.5
/// (its opening; the redraw unifies at 1.2+Random*1.5). The pick is the mark's
/// own position bits through one more splitmix32 round — replay-identical,
/// off the sim RNG (C-297), presentation only, never hashed.
[[nodiscard]] float beamClassSize(float x, float z, std::string_view beamClass) noexcept {
    float base = 1.5f;  // elmos (microwave/phason/hiro opening: 1.5+Random*1.5)
    float width = 1.5f;  // elmos (1.5+Random*1.5)
    if (beamClass == "QuantumBeamGeneratorCollisionBeam"
        || beamClass == "OrbitalDeathLaserCollisionBeam") {
        base = 3.5f;  // elmos (3.5+Random*3.5)
        width = 3.5f;  // elmos
    } else if (beamClass == "ExperimentalPhasonLaserCollisionBeam") {
        base = 4.0f;  // elmos (4+Random*1)
        width = 1.0f;  // elmos
    } else if (beamClass == "LightningSmallSurfaceCollisionBeam") {
        base = 1.1f;  // elmos (1.1+Random*1.1)
        width = 1.1f;  // elmos
    } else if (beamClass == "UltraChromaticBeamGeneratorCollisionBeam"
               || beamClass == "UltraChromaticBeamGeneratorCollisionBeam02") {
        base = 1.0f;  // elmos (1+Random*1)
        width = 1.0f;  // elmos
    }
    std::uint32_t bits = static_cast<std::uint32_t>(std::llround(
                             static_cast<double>(x) * 4096.0))  // 1/4096 elmo
                         * 0x85EBCA6Bu
                       ^ static_cast<std::uint32_t>(std::llround(
                             static_cast<double>(z) * 4096.0))  // 1/4096 elmo
                             * 0x9E3779B1u;
    bits ^= bits >> 16;  // splitmix32 finaliser
    bits *= 0x7FEB352Du;
    bits ^= bits >> 15;
    bits ^= bits >> 9;  // one more round past the LOD stream
    bits *= 0x1B873593u;
    bits ^= bits >> 15;
    const float unit = static_cast<float>(static_cast<double>(bits) / 4294967296.0);  // 0..1
    return base + unit * width;  // elmos (C-290 `size` band)
}
/// A collision-beam class's `ScorchThread` redrawn `CreateSplat` size, in
/// elmos (`lua/sim/collisionbeams/*_collisionbeam.lua` C-290): the `size`
/// reassignment after every pass — quantum/orbital 3.2+Random*3.5, experimental
/// phason 4.0+Random*1.0 (unchanged), ultra pair 1.0+Random*1.0 (unchanged),
/// hiro 1.2+Random*1.5, every other thread body 1.2+Random*1.5
/// (lightning-surface redraws at 1+Random*1.1). Same position-bit splitmix32
/// pick as the opening band — replay-identical, off the sim RNG (C-297),
/// presentation only.
[[nodiscard]] float beamClassRedrawSize(float x, float z, std::string_view beamClass) noexcept {
    float base = 1.2f;  // elmos (microwaves, phason, unstable phason, hiro redraw)
    float width = 1.5f;  // elmos (1.2+Random*1.5)
    if (beamClass == "QuantumBeamGeneratorCollisionBeam"
        || beamClass == "OrbitalDeathLaserCollisionBeam") {
        base = 3.2f;  // elmos (3.2+Random*3.5)
        width = 3.5f;  // elmos
    } else if (beamClass == "ExperimentalPhasonLaserCollisionBeam"
               || beamClass == "UltraChromaticBeamGeneratorCollisionBeam"
               || beamClass == "UltraChromaticBeamGeneratorCollisionBeam02") {
        return beamClassSize(x, z, beamClass);  // elmos (redraw == opening)
    } else if (beamClass == "LightningSmallSurfaceCollisionBeam") {
        base = 1.0f;  // elmos (1+Random*1.1)
        width = 1.1f;  // elmos
    }
    std::uint32_t bits = static_cast<std::uint32_t>(std::llround(
                             static_cast<double>(x) * 4096.0))  // 1/4096 elmo
                         * 0x85EBCA6Bu
                       ^ static_cast<std::uint32_t>(std::llround(
                             static_cast<double>(z) * 4096.0))  // 1/4096 elmo
                             * 0x9E3779B1u;
    bits ^= bits >> 16;  // splitmix32 finaliser
    bits *= 0x7FEB352Du;
    bits ^= bits >> 15;
    bits ^= bits >> 9;  // one more round past the LOD stream
    bits *= 0x1B873593u;
    bits ^= bits >> 15;
    const float unit = static_cast<float>(static_cast<double>(bits) / 4294967296.0);  // 0..1
    return base + unit * width;  // elmos (C-290 `size` redraw band)
}

/// A collision-beam class's `ScorchThread` splat texture, as a mark texture
/// index (`lua/sim/collisionbeams/*_collisionbeam.lua` C-290): every thread
/// body lays `czar_mark01_albedo` (the base stream's pick) except the
/// experimental phason, which lays `scorch_004_albedo` (past the C-484
/// scripted stream, like the quantum `Crater01` pair at 16). Presentation
/// only, never hashed.
[[nodiscard]] int beamClassTextureIndex(int base, std::string_view beamClass) noexcept {
    if (beamClass == "ExperimentalPhasonLaserCollisionBeam") {
        return 17;  // `scorch_004_albedo` (`:235`)
    }
    return base;
}
///
/// One beam strike's scorch (C-290 `ScorchThread` half). Retail forks the
/// thread when the beam's `OnImpact` sees a non-shield/water/air impact
/// (`lua/sim/collisionbeams/*_collisionbeam.lua` — 10 thread bodies across the
/// exports, plus the unexported `LightningSmallSurfaceCollisionBeam`); the
/// thread lays `CreateSplat` marks at the beam's tracked end while it dwells.
/// A beam is hitscan — no projectile, no `ProjectileImpact` — so the
/// `BeamFired` event's `at` is the strike record. With water present, a strike
/// at or under the level leaves no mark (C-292); a waterless field (level 0,
/// dry ground) never refuses — the gate is water, not height. Blast-less, so
/// the mark rides the base splat path at the event's own tick —
/// replay-identical, off the sim RNG (C-297), presentation only, never hashed.
[[nodiscard]] bool noteBeamScorch(UnitScene& scene, const rm::sim::Event& event,
                                 float strikeHeightElmos, float waterLevelElmos,
                                 rm::TickIndex tick, std::string_view beamClass) {
    if (!beamClassScorches(beamClass)) {
        return false;
    }
    if (waterLevelElmos > 0.0f && strikeHeightElmos <= waterLevelElmos) {
        return false;
    }
    const float x = rm::sim::fxToFloat(event.at[0]);
    const float z = rm::sim::fxToFloat(event.at[2]);
    const float lifeSeconds = beamClassLifetimeSeconds(beamClass);  // s (C-290 7th arg)
    const int lod = beamClassLod(beamClass);  // (C-290 6th arg)
    noteImpactMark(scene, x, z, 0.0f, tick, UnitScene::ImpactMarkScript::BaseScorch, true, lifeSeconds);
    scene.impactMarks.back().lod = lod;
    scene.impactMarks.back().textureIndex = beamClassTextureIndex(scene.impactMarks.back().textureIndex, beamClass);  // (`SplatTexture` C-290)
    scene.impactMarks.back().beamSizeElmos = beamClassSize(x, z, beamClass);  // elmos (C-290 `size`)
    // Retail's `ScorchThread` lays its pass splat only when the tracked end
    // moved more than 0.25 ogrids — 2 elmos (`Scmap.hpp kElmosPerOgrid` = 8).
    // A trembling end inside it lays nothing between strikes; past it the
    // thread draws a continuous line, not one point per shot. Bridge from this
    // shooter's last noted end to the current one with midpoint splats spaced
    // one blast-less mark diameter apart (2.5 elmos, `kImpactMarkRadiusElmos`
    // x2 — the same discs the projection draws, so the trail reads unbroken).
    // Same-shooter only, matched on the firing handle's generation: a recycled
    // slot's first strike notes but bridges nothing. Presentation only, never
    // hashed.
    const auto prior = scene.beamLastEnd.find(event.unit.index);
    const bool sameShooter = prior != scene.beamLastEnd.end()
                             && prior->second.first == event.unit.generation;
    const float prevX = sameShooter ? prior->second.second[0] : x;
    const float prevZ = sameShooter ? prior->second.second[1] : z;
    scene.beamLastEnd[event.unit.index] = {event.unit.generation, {x, z}};
    if (sameShooter) {
        // Elmos per ogrid: 8 (Scmap.hpp `kElmosPerOgrid`), written out so this
        // app-side projection does not include a map header for one product.
        constexpr float kBeamScorchMoveGateElmos = 0.25f * 8.0f;  // elmos (0.25 ogrids, C-290)
        const float dx = x - prevX;
        const float dz = z - prevZ;
        const float span = std::sqrt(dx * dx + dz * dz);
        const float gated = span - kBeamScorchMoveGateElmos;  // elmos past the gate
        if (!(gated > 0.0f)) {
            return true;  // inside retail's move gate: endpoints only, no filler
        }
        const float step = kImpactMarkRadiusElmos * 2.0f;  // elmos (one splat diameter)
        const auto middles = static_cast<std::size_t>(gated / step);
        for (std::size_t i = 1; i <= middles; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(middles + 1);
            const float fillX = prevX + dx * t;
            const float fillZ = prevZ + dz * t;
            noteImpactMark(scene, fillX, fillZ, 0.0f, tick, UnitScene::ImpactMarkScript::BaseScorch, true, lifeSeconds);
            scene.impactMarks.back().lod = lod;
            scene.impactMarks.back().textureIndex = beamClassTextureIndex(scene.impactMarks.back().textureIndex, beamClass);  // (`SplatTexture` C-290)
            scene.impactMarks.back().beamSizeElmos = beamClassRedrawSize(fillX, fillZ, beamClass);  // elmos (C-290 redrawn `size`)
        }
    }
    return true;
}

void appendImpactDecals(std::vector<DecalVertex>& out, const HeightField& field,
                        const WeaponVisuals& visuals, std::span<const UnitScene::ImpactMark> marks) {
    if (marks.empty()) return;
    marks = marks.last(std::min(marks.size(), UnitScene::kMaxImpactMarks));
    // Group once on a mark revision, not on every draw. Keep the records in
    // chronological order for eviction, and break material ties in that order.
    std::array<std::pair<std::uint32_t, std::size_t>, UnitScene::kMaxImpactMarks> order;
    for (std::size_t i = 0; i < marks.size(); ++i) {
        const auto& mark = marks[i];
        int slot = mark.textureIndex;
        if (mark.beamThread && slot != 17) slot = kBeamScorchAlbedo;
        else if (mark.script == UnitScene::ImpactMarkScript::BaseScorch && !mark.beamThread
                 && mark.blastRadiusElmos / 8.0f > kImpactMarkScaleSplit)
            slot += kScorchDecalOffset;
        const auto it = visuals.definitions.find(kScorchAlbedos[slot]);
        const auto material = it == visuals.definitions.end() ? UINT32_MAX : it->second.front();
        order[i] = {material, i};
    }
    const auto sorted = std::span{order}.first(marks.size());
    std::ranges::sort(sorted);
    out.reserve(out.size() + marks.size() * rm::wreckVertexCount(kImpactMarkSegments));
    for (const auto& [material, index] : sorted) {
        const auto& mark = marks[index];
        const float angle = impactMarkRotation(mark.x, mark.z);
        const float radius = mark.beamThread ? mark.beamSizeElmos
            : impactMarkScriptedRadius(mark.script, mark.blastRadiusElmos, angle);
        const auto first = out.size();
        rm::appendWreckMark(out, field, {mark.x, 0.0f, mark.z}, radius, kImpactMarkSegments, angle);
        if (material == UINT32_MAX || first == out.size()) continue;
        // Project in the fan's own axes: rotating only the perimeter leaves
        // a world-axis texture stationary. Heights still follow the slope.
        const float u = std::cos(angle) / (2.f * radius);
        const float v = std::sin(angle) / (2.f * radius);
        for (auto& vertex : std::span{out}.subspan(first)) {
            const float dx = vertex.position[0] - mark.x;
            const float dz = vertex.position[2] - mark.z;
            vertex.uv = {0.5f + dx * u + dz * v, 0.5f + dz * u - dx * v};
            vertex.material = material;
        }
    }
}

void refreshWreckDecals(UnitScene& scene, const rm::HeightField& field,
                        rm::TickIndex now) {
    // Ageing is time, not new marks: sweep expired scorch before the
    // revision early-out, or a quiet battlefield keeps drawing stale marks
    // forever. Single pass — the size change tells whether the revision moved.
    // Each mark retires at its own point in retail's 300-600 s spread (C-290),
    // derived from the mark's own bits like the rotation angle.
    const std::size_t before = scene.impactMarks.size();
    scene.impactMarks.erase(
        std::remove_if(scene.impactMarks.begin(), scene.impactMarks.end(),
                       [now](const UnitScene::ImpactMark& mark) {
                           return now >= mark.tick && now - mark.tick >= impactMarkLifetime(mark);
                       }),
        scene.impactMarks.end());
    if (scene.impactMarks.size() != before) {
        ++scene.impactMarksRevision;
        // The old projection still holds the retired discs: drop them here
        // rather than appending the survivors beside them below.
        scene.wreckDecals.clear();
    }
    // The REVISION, not the count (unchanged): a removal above bumps it, so
    // a sweep that retired nothing still early-outs on a quiet tick.
    if (scene.features.revision() == scene.wreckDecalsFrom
        && scene.impactMarksRevision == scene.impactDecalsFrom) {
        return;
    }
    scene.wreckDecals.clear();
    // The REVISION, not the count: reclaim removes wrecks now, and "one added, one
    // removed" leaves the count where it was while the ground has changed twice. Dead
    // slots are skipped for the same reason — a reclaimed wreck is clean ground, and
    for (rm::UnitIndex slot = 0; slot < scene.features.size(); ++slot) {
        if (!scene.features.slotAlive(slot)) {
            continue;
        }
        const rm::sim::Feature& wreck = scene.features.all()[slot];
        // `C-292`: retail's `layer == 'Land'` death gate — a crashed gunship or
        // a sunk hull leaves no scorch. The flag was sampled at death; the
        // corpse's slot no longer knows its layer.
        if (!wreck.marksGround) {
            continue;
        }
        rm::appendWreckMark(scene.wreckDecals, field,
                            {rm::sim::fxToFloat(wreck.at[0]), rm::sim::fxToFloat(wreck.at[1]),
                             rm::sim::fxToFloat(wreck.at[2])},
                            rm::sim::fxToFloat(wreck.radiusElmos)
                                * rm::kWreckMarkRadiusFactor);
    }
    appendImpactDecals(scene.wreckDecals, field, scene.weaponVisuals, scene.impactMarks);
    scene.wreckDecalsFrom = scene.features.revision();
    scene.impactDecalsFrom = scene.impactMarksRevision;
}

/// The opening's step for a role, or a bare default when the plan names none.
///
/// Three named lookups rather than an index, because `StructureOrder` is an enum of three
/// specific things and the plan is a list: matching them by position would silently reorder the
/// opening if a step were inserted. When the order itself becomes data (P6), both sides become
/// the list and these go away.
[[nodiscard]] rm::data::OpeningStep stepForRole(const rm::data::Opening& opening,
                                                rm::unitdef::Role role) {
    for (const rm::data::OpeningStep& step : opening.structures) {
        if (step.role == role) {
            return step;
        }
    }
    return rm::data::OpeningStep{role, 0, {}, {}};
}

[[nodiscard]] rm::data::OpeningStep energyStep(const rm::data::Opening& o) {
    return stepForRole(o, rm::unitdef::Role::Energy);
}
[[nodiscard]] rm::data::OpeningStep factoryStep(const rm::data::Opening& o) {
    return stepForRole(o, rm::unitdef::Role::Factory);
}
[[nodiscard]] rm::data::OpeningStep extractorStep(const rm::data::Opening& o) {
    return stepForRole(o, rm::unitdef::Role::Extractor);
}

/// The blueprint path for a role, for one army's faction. Empty when the faction fields none.
///
/// THE FUNCTION THAT REPLACED FOUR CONSTANTS. `kExtractorBlueprint` was a UEF path in a header;
/// this asks the roster, so a Cybran army builds Cybran structures from the same plan.
[[nodiscard]] std::string blueprintFor(const UnitScene& scene, const rm::sim::Army& army,
                                       const rm::data::OpeningStep& step) {
    const std::optional<rm::data::RosterEntry> entry = rm::data::resolveStep(
        scene.roster, army.faction, step.role, step.tech, step.requires_, step.fallback);
    return entry ? entry->path() : std::string{};
}

// `paceAnimationByDistance` and `paceSceneAnimations` used to live here.
//
// Both are gone, and not merely moved: the walk-cycle phase is now computed inside
// `UnitScene::instanceFor`, the draw projection. It was always a DERIVED value — ground
// covered divided by the stride the animation implies — and once `UnitInstance` stopped being
// sim state there was nowhere for a separate pass to write it to. Two functions and two call
// sites became four lines in the one place that builds an instance.





} // namespace rm::app
