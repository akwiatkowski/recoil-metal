#pragma once

// Everything in one scene: the units, their definitions, their batches, and the projection that
// turns a tick into instances.
//
// EXTRACTED FROM `main.mm` FOR PLAN2.md §7 P7.5. This is the layer above `app/Content.hpp` — it
// knows what a unit is and what an army is, and it still knows nothing about a window.
//
// §10 WARNED ABOUT THIS ONE: "`main.mm` holds real knowledge, not just mess — the spawn logic,
// the extractor ordering, the passability cache keying — those encode decisions that took work.
// P7.5 moves them; the move has to be read rather than mechanical." So the comments came with
// the code unchanged, and where the move itself needed a decision (the two globals below) it is
// recorded here rather than left as a diff.

#include "app/Content.hpp"
#include "core/sim/Enhancement.hpp"

#include "core/data/Opening.hpp"
#include "core/data/MoveDef.hpp"
#include "core/data/Roster.hpp"
#include "core/scene/GroundDecals.hpp"
#include "core/scene/ShieldVisuals.hpp"
#include "core/scene/WeaponVisuals.hpp"
#include "core/scene/CombatEffects.hpp"
#include "core/scene/ProjectileTrails.hpp"
#include "core/TaskPool.hpp"
#include "core/scene/Selection.hpp"
#include "core/scene/UnitBatch.hpp"
#include "core/scene/UnitDraw.hpp"
#include "core/sim/Army.hpp"
#include "core/sim/Command.hpp"
#include "core/sim/Economy.hpp"
#include "core/sim/FeatureStore.hpp"
#include "core/sim/Movement.hpp"
#include "core/sim/Pathfinding.hpp"
#include "core/sim/Skirmish.hpp"
#include "core/sim/SimCallbacks.hpp"
#include "core/sim/Snapshot.hpp"
#include "core/sim/UnitCatalog.hpp"
#include "core/sim/UnitStore.hpp"
#include "core/unit/UnitDef.hpp"

#include <memory>
#include <array>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <algorithm>
#include <deque>
#include <expected>
#include <map>
#include <set>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace rm::app {

// THE TWO FILE-SCOPE MUTABLES, and moving them made them `extern` rather than removing them.
//
// That is a real decision and §7 P2.3 already argued it: 21 sites convert a content rate
// through `gAppTickRate`, and threading a parameter to all of them is work this phase throws
// away — the sim itself holds no such thing (`check_no_sim_globals.sh` enforces that), which is
// what lets the four-rate test run four rates in one process. They are the app's, they are set
// once from argv before anything reads them, and they are declared here so that the files that
// read them do so through a header rather than by luck.

/// The rate this run of the app steps its sim at, from `--tick-rate`.
///
/// **A MUTABLE FILE-SCOPE VALUE, AND THAT IS A COMPROMISE.** It is stated plainly rather than
/// hidden: `core/sim` may hold no such thing (PLAN2 §5.4, enforced by
/// `tools/check_no_sim_globals.sh`) and does not — a `TickRate` is a value passed to the passes
/// that need it, which is what makes the multi-rate test able to run four rates in one process.
/// This is the APP, which the check does not cover.
///
/// Why it is here anyway: twenty-one sites in this file convert a content rate, and threading a
/// parameter to all of them would be work thrown away when P7.5 moves the spawn logic, the
/// scripted opponent and the draw gather out of `main.mm` altogether. At that point each of
/// them takes the rate from whatever owns it and this disappears.
///
/// Set ONCE, by `setAppTickRate`, before anything reads it. Not a `const` because a
/// command-line flag has to be able to change it; not a settable-at-any-time knob because a
/// match whose rate changed halfway would be incoherent.
extern rm::sim::TickRate gAppTickRate;

/// Whether the renderer blends the last two snapshots (§7 P7.2). `--no-interpolate` clears it.
///
/// File-scope for the same reason `gAppTickRate` is, and with the same accounting: it is read
/// once per scene build, it changes nothing in the sim, and P7.5 moves this code out.
extern bool gInterpolate;

/// Snapshots are packed by slot; a new generation must not inherit a bank or a trail.
[[nodiscard]] inline const sim::Transform* snapshotTransform(const sim::Snapshot& snapshot,
                                                              sim::UnitId id) {
    const auto it = std::ranges::lower_bound(snapshot.units, id.index, {},
                                             [](const auto& unit) { return unit.id.index; });
    return it != snapshot.units.end() && it->id == id ? &it->transform : nullptr;
}

[[nodiscard]] inline InstancePlacement hullPlacement(const sim::Transform& transform) {
    return {.position = {sim::fxToFloat(transform.x), sim::fxToFloat(transform.y),
                         sim::fxToFloat(transform.z)},
            .rotationX = sim::radiansFromBrad(transform.pitch),
            .rotationY = sim::radiansFromBrad(transform.heading),
            .rotationZ = sim::radiansFromBrad(transform.roll)};
}

// Everything the renderer needs to draw units, owned in one place.
//
// models and instances are held in deques, NOT vectors: the batches point into
// them, and a vector that reallocates while later models load would leave every
// batch built so far dangling. A deque never moves what it already holds.
struct UnitScene {
    rm::WeaponVisuals weaponVisuals;
    rm::CombatEffectState combatEffectState;
    rm::ProjectileTrails projectileTrails;

    /// Sample after the secondary joints advance, before another tick can
    /// change the pose. A headless trial may draw only its very last tick.
    bool trialAlignmentDebug = false;
    [[nodiscard]] std::expected<float, const char*> trialAlignment(const rm::sim::Event& shot) const;
    /// Independent draw-side check for a frame gathered at the release tick.
    [[nodiscard]] std::optional<float> drawnAlignment(const rm::sim::Event& shot) const;
    void logTrialAlignment() const;

    [[nodiscard]] const sim::Transform& visualHull(sim::UnitId id) const {
        if (store.motion()[id.index].airWinged) {
            if (const auto* pose = snapshotTransform(snapshotCurrent, id)) return *pose;
        }
        return store.transforms()[id.index];
    }

    // The sim solves line of sight. A released projectile can have a different
    // tangent (gravity, bank, or a rack displaced from the aim marker).
    struct LaunchPose {
        sim::UnitId owner;
        BuilderAimAngles angles;
    };
    std::unordered_map<UnitIndex, LaunchPose> launchPoses;
    [[nodiscard]] BuilderAimAngles primaryPose(sim::UnitId id) const;
    void publishLaunchPoses();
    void copyLaunchPoses();

    /// The posed tip of one weapon's muzzle. After the primary tip, indices
    /// select the dual arm or linked exits. Tick consumers use the published hull. For a live
    /// frame, use the very instance sent to Metal, including its interpolated hull.
    [[nodiscard]] std::optional<std::array<float,3>> weaponMuzzle(rm::sim::UnitId id,
                                                                std::string_view key,
                                                                int muzzleIndex = 0,
                                                                const rm::UnitInstance* drawnPose = nullptr,
                                                                int weaponIndex = -1) const {
        if (!store.alive(id)) return std::nullopt;
        const auto* def = catalog.def(store.typeAt(id.index));
        if (!def) return std::nullopt;
        for (std::size_t wi = 0; wi < def->weapons.size(); ++wi) {
            const auto& weapon = def->weapons[wi];
            if (weaponIndex >= 0 ? static_cast<int>(wi) != weaponIndex
                                 : def->name + ":" + weapon.label != key) continue;
            const auto batch = batchOf(store.typeAt(id.index));
            const bool rack = batch < batches.size()
                && wi < batches[batch].secondaryTurrets.rackMuzzles.size()
                && !batches[batch].secondaryTurrets.rackMuzzles[wi].empty();
            if (!weapon.visualMuzzleOffset && !rack) continue;
            const bool second = muzzleIndex == 1 && weapon.visualMuzzle2Offset.has_value();
            std::array<float,3> local =
                second ? *weapon.visualMuzzle2Offset : weapon.visualMuzzleOffset.value_or(std::array<float,3>{});
            // Units: the offset arrives in elmos, the rig lives in mesh units.
            // Pose in mesh space (pivots, slide travel) and convert back, or a
            // unit 5.6x off pivots its barrels around a point near its boots.
            const auto type = store.typeAt(id.index);
            const float scale = static_cast<std::size_t>(type) < typeScale.size()
                                    ? typeScale[static_cast<std::size_t>(type)]
                                    : 1.0f;
            const float inv = scale != 0.0f ? 1.0f / scale : 1.0f;
            // The LIVE turret pose, not the rest one: a traversed ring carries
            // its muzzle with it, and a flash or trail origin that ignores the
            // slew draws where the barrel was, not where it is. Same
            // pitch-then-yaw hierarchy the shader applies, through the same
            // pivots — fixed guns skip this and keep the heading below.
            if (batch < batches.size()) {
                const UnitBatch& drawn = batches[batch];
                const bool primary = drawn.turretAim.exists() && drawn.turretWeapon == wi;
                if ((primary || weapon.turreted || rack) && drawn.model != nullptr) {
                    const std::string& boneName =
                        second && !weapon.turretDualMuzzleBone.empty()
                            ? weapon.turretDualMuzzleBone
                            : weapon.muzzleBone;
                    std::uint32_t flags = primary ? rm::kTurretYawBone
                        | (second ? rm::kTurretPitch2Bone : rm::kTurretPitchBone) : 0U;
                    std::size_t muzzleBone = drawn.model->bones.size();
                    const auto& exits = drawn.secondaryTurrets.rackMuzzles;
                    if (rack) {
                        muzzleBone = exits[wi][static_cast<std::size_t>(muzzleIndex) % exits[wi].size()];
                        const auto& offset = drawn.model->bones[muzzleBone].globalOffset;
                        local = {offset[0] * scale, offset[1] * scale, offset[2] * scale};
                        flags = muzzleBone < drawn.turretAim.boneFlags.size()
                            ? drawn.turretAim.boneFlags[muzzleBone] : 0U;
                    } else if (!boneName.empty()) {
                        for (std::size_t bone = 0; bone < drawn.model->bones.size();
                             ++bone) {
                            const std::string& have = drawn.model->bones[bone].name;
                            if (have.size() == boneName.size()
                                && std::equal(have.begin(), have.end(),
                                              boneName.begin(), [](unsigned char a,
                                                                             unsigned char b) {
                                      return std::tolower(a) == std::tolower(b);
                                  })) {
                                if (bone < drawn.turretAim.boneFlags.size()) {
                                    flags = drawn.turretAim.boneFlags[bone];
                                }
                                muzzleBone = bone;
                                break;
                            }
                        }
                    }
                    // A frame uses the interpolated instance; tick effects
                    // use the same release pose that went into its snapshot.
                    rm::BuilderAimAngles angles{};
                    const std::span<const rm::sim::MoveState> motion = store.motion();
                    if (drawnPose) {
                        angles.yaw = drawnPose->turretYaw;
                        angles.pitch = drawnPose->turretPitch;
                        angles.yaw2 = drawnPose->turretYaw2;
                        angles.pitch2 = drawnPose->turretPitch2;
                    } else {
                        angles = primaryPose(id);
                    }
                    std::array<float,3> mesh{local[0] * inv, local[1] * inv,
                                             local[2] * inv};
                    // A secondary barrel may still ride the primary yaw ring.
                    // Pose its own joints first, just as the vertex shader does.
                    if (muzzleBone < drawn.secondaryTurrets.boneJoints.size()) {
                        poseSecondaryMuzzle(mesh, drawn, muzzleBone, id, drawnPose != nullptr, angles);
                    }
                    // Authored racks already rode the joint palette. Legacy
                    // instances translate on +Z before the same aim rotations.
                    if (!rack && muzzleBone < drawn.recoilFlags.size()) {
                        rm::RecoilSlide slide;
                        if (drawnPose) {
                            slide = {drawnPose->recoil, drawnPose->recoilTelescope};
                        } else if (const auto it = recoilShown.find(id.index); it != recoilShown.end()) {
                            slide = it->second;
                        }
                        const auto bits = drawn.recoilFlags[muzzleBone];
                        if (bits & rm::kBuilderRecoilBone)
                            mesh[2] += slide.rack * drawn.recoilDistanceElmos * inv;
                        if (bits & rm::kBuilderTelescopeBone)
                            mesh[2] += slide.telescope * drawn.telescopeDistanceElmos * inv;
                    }
                    std::array<float,3> posed =
                        rm::applyBuilderAim(mesh, flags, drawn.turretAim, angles);
                    if ((flags & rm::kTurretYawBone) != 0 && !drawn.turretWalk.empty()) {
                        const auto& state = motion[id.index];
                        const float phase = drawnPose ? drawnPose->animationPhase : drawn.walkPhase(
                            rm::sim::fxToFloat(state.distanceTravelledElmos),
                            rm::sim::fxToFloat(state.speedPerTick)
                                * static_cast<float>(gAppTickRate.ticksPerSecond()));
                        const auto offset = rm::walkOffsetAt(drawn.turretWalk, phase);
                        for (std::size_t axis = 0; axis < 3; ++axis) posed[axis] += offset[axis];
                    }
                    local = {posed[0] * scale, posed[1] * scale, posed[2] * scale};
                }
            }
            if (drawnPose) {
                return rm::boneWorldPosition({.translation=local}, {
                    .position=drawnPose->position, .rotationX=drawnPose->rotationX,
                    .rotationY=drawnPose->rotationY, .rotationZ=drawnPose->rotationZ});
            }
            return rm::boneWorldPosition({.translation=local}, hullPlacement(visualHull(id)));
        }
        return std::nullopt;
    }

    /// The simulation can aim at a marker between tubes. A flash and the
    /// first ribbon segment must instead agree on the physical barrel.
    [[nodiscard]] bool separateExit(rm::UnitTypeIndex type, std::size_t weapon, int muzzle) const {
        const auto batch = batchOf(type);
        if (batch >= batches.size()) return false;
        const auto& rig = batches[batch];
        const auto& exits = rig.secondaryTurrets.rackMuzzles;
        return (weapon == rig.turretWeapon && (!rig.turretWalk.empty() || rig.turretAim.sharedPitch))
            || (muzzle == 1 && rig.turretAim.independentArm)
            || (weapon < exits.size() && !exits[weapon].empty());
    }

    [[nodiscard]] rm::sim::Event combatVisualEvent(rm::sim::Event event) const {
        if (event.kind != rm::sim::EventKind::WeaponFired
            && event.kind != rm::sim::EventKind::BeamFired) {
            return event;
        }
        if (!store.alive(event.unit)) {
            return event;
        }
        const auto type = store.typeAt(event.unit.index);
        const auto* def = catalog.def(type);
        const auto& mount = catalog.turretMount(type);
        if (def == nullptr) {
            return event;
        }
        for (std::size_t wi = 0; wi < def->weapons.size(); ++wi) {
            if (event.visualWeaponIndex >= 0 ? static_cast<int>(wi) != event.visualWeaponIndex
                                             : def->name + ":" + def->weapons[wi].label != event.visualId) {
                continue;
            }
            event.visualMuzzleIndex = firingExit(event.unit, wi, event.visualMuzzleIndex);
            // A banked wing, separate ring or physical rack exit can move
            // the visible muzzle away from the simulation's launch marker.
            if (def->airWinged || launchPoses.contains(event.unit.index) || !(mount.present && mount.weapon == wi)
                || separateExit(type, wi, event.visualMuzzleIndex)) {
                if (const auto position = weaponMuzzle(event.unit, event.visualId,
                        event.visualMuzzleIndex, nullptr, static_cast<int>(wi)))
                    for (std::size_t axis=0; axis<3; ++axis)
                        event.at2[axis] = rm::sim::fxFromFloat((*position)[axis]);
            }
            break;
        }
        return event;
    }

    /// One gameplay notification can fire several linked racks. Expand only
    /// the presentation list, never the damage, audio or reload queues.
    void appendLinkedFlashes(std::vector<rm::sim::Event>& shots) const {
        const auto count = shots.size();
        for (std::size_t i = 0; i < count; ++i) {
            const auto& shot = shots[i];
            if (shot.kind != rm::sim::EventKind::WeaponFired || shot.visualWeaponIndex < 0
                || !store.alive(shot.unit)) continue;
            const auto type = store.typeAt(shot.unit.index);
            const auto batch = batchOf(type);
            if (batch >= batches.size()) continue;
            const auto& exits = batches[batch].secondaryTurrets.rackMuzzles;
            const auto wi = static_cast<std::size_t>(shot.visualWeaponIndex);
            if (wi >= exits.size() || exits[wi].size() < 2) continue;
            const auto& gun = catalog.def(type)->weapons[wi];
            const auto& rig = batches[batch].secondaryTurrets;
            const auto fired = shot.visualMuzzleIndex % exits[wi].size();
            for (std::size_t exit = 0; exit < exits[wi].size(); ++exit) {
                if (exit == fired || !rig.firedExit(gun, wi, fired, exit)) continue;
                // push_back can relocate shots; re-fetch by index for every exit.
                auto flash = shots[i];
                flash.visualMuzzleIndex = static_cast<std::uint8_t>(exit);
                shots.push_back(combatVisualEvent(std::move(flash)));
            }
        }
    }

    /// The posed barrel tip a new ribbon trail reaches back to, by projectile.
    /// Resolves the shooter's weapon from the projectile it loosed and answers
    /// through weaponMuzzle — turret slew included. Null when the shooter is
    /// gone, the weapon is unknown, or no muzzle resolved: the trail keeps the
    /// sim's own visual origin then.
    [[nodiscard]] std::optional<std::array<float,3>> trailOrigin(
        rm::sim::UnitId id, std::string_view projectileKey, int weaponIndex = -1,
        int muzzleIndex = 0) const {
        if (!store.alive(id)) return std::nullopt;
        const auto* def = catalog.def(store.typeAt(id.index));
        if (!def) return std::nullopt;
        const auto& mount = catalog.turretMount(store.typeAt(id.index));
        for (std::size_t wi = 0; wi < def->weapons.size(); ++wi) {
            const auto& weapon = def->weapons[wi];
            if (weaponIndex >= 0 && static_cast<int>(wi) != weaponIndex) continue;
            if (weapon.projectileId == projectileKey
                && (weapon.visualMuzzleOffset || separateExit(store.typeAt(id.index), wi, muzzleIndex))) {
                // A mounted weapon's shot already carries its launch point as
                // `visualOrigin` — the EXACT posed muzzle, dual barrel and all,
                // which no re-pose here could improve on. Deferring lets the
                // trail start there rather than guessing which barrel fired.
                if (!def->airWinged && !launchPoses.contains(id.index) && mount.present && mount.weapon == wi
                    && !separateExit(store.typeAt(id.index), wi, muzzleIndex)) return std::nullopt;
                return weaponMuzzle(id, {}, firingExit(id, wi, static_cast<std::uint8_t>(muzzleIndex)),
                                    nullptr, static_cast<int>(wi));
            }
        }
        return std::nullopt;
    }

    /// Pose the most recent emission on a frame copy, never on the simulation
    /// event or the persistent particle pool. Call after gatherForDrawing.
    void poseCombatParticles(std::span<rm::Particle> frame) const;
    void emitUnitEffects(std::vector<rm::Particle>& out, const rm::HeightField& field);

    void updateCombatAttachments() {
        std::erase_if(combatEffectState.bursts, [&](const auto& emitter) {
            return emitter.owner.generation != 0 && !store.alive(emitter.owner);
        });
        // Both the strip and its strike emitters hold the last contact if the
        // target dies. A recycled slot must not move either end of a beam.
        const auto followTarget = [&](rm::sim::UnitId target, std::array<float,3>& position) {
            if (!store.alive(target)) return;
            const auto& at = store.transforms()[target.index];
            position = {rm::sim::fxToFloat(at.x), rm::sim::fxToFloat(at.y), rm::sim::fxToFloat(at.z)};
        };
        for (auto& emitter : combatEffectState.bursts) {
            if (emitter.target.generation != 0) {
                followTarget(emitter.target, emitter.position);
            } else if (!emitter.weapon.empty()) {
                if (const auto muzzle = weaponMuzzle(emitter.owner, emitter.weapon,
                        emitter.muzzleIndex, nullptr, emitter.weaponIndex))
                    emitter.position = *muzzle;
            }
        }
        // A live beam follows its shooter's muzzle and its target; it dies with the shooter,
        // and a target that dies leaves the beam pointing where it last stood.
        std::erase_if(combatEffectState.beams, [&](const rm::CombatBeam& beam) {
            return beam.owner.generation != 0 && !store.alive(beam.owner);
        });
        for (auto& beam : combatEffectState.beams) {
            if (const auto muzzle = weaponMuzzle(beam.owner, beam.weapon, beam.muzzleIndex,
                                                 nullptr, beam.weaponIndex)) beam.from = *muzzle;
            followTarget(beam.target, beam.to);
        }
    }
    std::deque<rm::Model> models;
    std::deque<rm::sca::Animation> animations;
    std::vector<rm::UnitBatch> batches;
    TextureRegistry textures;

    // EVERY UNIT, flat, addressed by handle. Was three parallel deques of per-batch
    // vectors — `instances[batch][i]`, `motion[batch][i]`, `health[batch][i]` — which made
    // a unit's identity its position in a draw call (PLAN2.md §1.1).
    // Created after scene construction, once its address is stable. These precede the
    // store so command queues can destroy their tasks while host and work still exist.
    std::vector<rm::sim::EnhancementWork> enhancementWork;

    /// Per-slot deficit-covering production rates (`C-263`, the Paragon's
    /// `ResourceOn`): recomputed every 0.5 s inside `recomputeIncome` and
    /// serialized as SaveState v42. Indexed by unit slot like `motion()`.
    std::vector<rm::sim::Resources> productionOverrides;
    std::unique_ptr<rm::sim::EnhancementTasks> enhancementTasks;
    rm::sim::UnitStore store;

    /// Silo-build components are distinct from units, matching CAiSiloBuildImpl (`C-081`).
    std::vector<rm::sim::SiloAmmo> siloAmmo;

    /// The per-unit missile build queues (`C-241`): entries name an owner and a slot and
    /// run strictly head-first. Player `IssueSiloBuild*` clicks and the auto-refill share
    /// the one `queueSiloBuild` admission rule.
    std::vector<rm::sim::SiloBuild> siloQueue;

    /// Self-destruct countdowns (`C-345`): match-owned like `siloQueue`. The
    /// `SelfDestruct` command toggles an entry on and off; the tick counts each
    /// down and kills the unit on zero through the ordinary death path.
    std::vector<rm::sim::SelfDestructWork> selfDestructs;

    /// Missile-redirector components, likewise distinct from units (`C-088`).
    std::vector<rm::sim::MissileRedirect> redirects;

    /// The sim-owned emitter pool — retail's `CEffectManagerImpl` at
    /// `Sim+0x8C0` (`C-296`): records the sim authors on weapon fire
    /// (`C-298`), serialized as SaveState v45. The scene keeps the storage;
    /// `Match::effects` points here.
    std::vector<rm::sim::SimEmitter> effects;

    // What each unit TYPE is. A batch is exactly one unit type, so a type index and a batch
    // index are THE SAME NUMBER and deliberately so: it keeps the render batching and the
    // sim's type numbering in step without a mapping table, and `batches[type]` is how a
    // unit reaches its model.
    rm::sim::UnitCatalog catalog;

    // Per TYPE movement domains and limits. Keeping the complete value matters: surface ships
    // use the inverse water grid, while air and unsupported submarines use neither ground grid.
    std::vector<rm::data::MoveDef> moveDefForType;

    /// Map water metadata, copied once at scene construction so every sim-side Terrain view
    /// agrees with rendering and passability about the physical water plane.
    bool hasWater = false;
    float waterLevelElmos = 0.0f;

    /// `C-019`: the map's deep/abyss water levels and declared playable rect,
    /// applied to every `Terrain` view the scene hands out. Zero means "not
    /// declared" — the queries fall back to the water level / whole map.
    float deepLevelElmos = 0.0f;
    float abyssLevelElmos = 0.0f;
    bool hasPlayableRect = false;
    float playableX0 = 0.0f, playableZ0 = 0.0f, playableX1 = 0.0f, playableZ1 = 0.0f;

    /// The map's per-square terrain-type grid (C-288), `.scmap` only — plus
    /// the runtime writes C-289 adds: `SetTerrainTypeRect` and the tarmac
    /// stamps structures lay under their footprints. `PassabilitySet` builds
    /// its ground grids against `types()` and re-derives when `version()`
    /// moves; `Match::terrainTypes` points here so the tick can sweep dead
    /// owners' stamps. Empty on every other map family.
    rm::sim::TerrainTypeGrid terrainTypeGrid;

    /// Per TYPE, whether the blueprint carries `Display.Tarmacs` — the flag
    /// `CreateTarmac` (defaultunits.lua:78) gates on before it would stamp
    /// the footprint. Index-aligned with `moveDefForType`/`typeScale`;
    /// `setTypeTraits` keeps the size.
    std::vector<std::uint8_t> tarmacForType;

    /// The map's max-height pyramid, built once at scene construction for the flyers'
    /// terrain look-ahead (`C-246`). Shared because scenes are copied; null in the synthetic
    /// scenes tests build, where the terrain view falls back to scanning corners.
    std::shared_ptr<const rm::MaxHeightPyramid> lookAhead;
    std::vector<rm::sim::ResourceDeposit> resourceDeposits;
    /// Grid by default — the game's rule; `--placement free` for the exact-coordinate mode.
    rm::sim::PlacementMode placementMode = rm::sim::PlacementMode::Grid;

    /// The waterline `emitCombatEffects` gates `OnlyEmitOnWater` /
    /// `SnapToWaterline` on: the scene's level on a wet map, null on a dry
    /// one (emit all, the gallery behaviour).
    [[nodiscard]] const float* waterLevelForEffects() const noexcept {
        return hasWater ? &waterLevelElmos : nullptr;
    }

    [[nodiscard]] rm::sim::Terrain terrain(const rm::HeightField& field) const noexcept {
        rm::sim::Terrain terrain{field, hasWater, waterLevelElmos, lookAhead.get(),
                                 resourceDeposits, placementMode};
        if (deepLevelElmos != 0.0f || abyssLevelElmos != 0.0f) {
            terrain.setWaterLevels(deepLevelElmos, abyssLevelElmos);
        }
        if (hasPlayableRect) {
            terrain.setPlayableRect(rm::sim::fxFromFloat(playableX0),
                                    rm::sim::fxFromFloat(playableZ0),
                                    rm::sim::fxFromFloat(playableX1),
                                    rm::sim::fxFromFloat(playableZ1));
        }
        return terrain;
    }

    /// How much to scale each type's mesh by, from its blueprint's `meshToElmos`.
    ///
    /// Per TYPE, and here rather than in the store, because a scale is presentation: the sim
    /// has a collision radius and does not care how big the model that represents it is. It
    /// moved out of `UnitInstance` when the store stopped holding one (P2.2), and this is
    /// where the draw projection reads it.
    std::vector<float> typeScale;

    /// The last two ticks, as the renderer may see them (§7 P7.1).
    ///
    /// TWO, because interpolation needs both. `publish` rotates them: what was current becomes
    /// previous and a fresh snapshot is taken. A frame then draws somewhere between the two,
    /// which is what turns a 10 Hz sim into continuous motion on a 120 Hz screen.
    rm::sim::Snapshot snapshotPrevious;
    rm::sim::Snapshot snapshotCurrent;
    std::uint64_t snapshotRevision = 0;

    /// Where each unit is being DRAWN this frame — interpolated, float, derived, never read
    /// back. Kept between frames so the steady state allocates nothing.
    std::vector<rm::DrawUnit> drawUnits;

    /// Active ordinary bubbles, rebuilt beside the interpolated unit instances each frame.
    std::vector<rm::ShieldInstance> shieldScratch;
    struct ShieldReaction {
        sim::UnitId owner;
        std::array<ShieldWave, 2> waves{kQuietWave, kQuietWave};
        float collapseLeft = 0; // seconds
    };
    std::unordered_map<UnitIndex, ShieldReaction> shieldReactions;
    void advanceShieldEffects();

    /// Whether to interpolate at all. `--no-interpolate` turns it off, which is what a golden
    /// screenshot wants: a capture of tick N should be tick N rather than a blend that depends
    /// on when the frame happened to land.
    bool interpolate = true;

    // Scratch for drawing: one contiguous instance array per batch, refilled from the store
    // each frame. The store is flat and the GPU wants a run per model, so somebody has to
    // gather — this is P7's snapshot in embryo, arriving here because the renderer's upload
    // has to stay a memcpy.
    std::vector<std::vector<rm::UnitInstance>> drawScratch;

    /// LOD: for a type with a coarse mesh, which batch draws it far away and past what
    /// camera distance. `kLodElmosPerCutoff` scales the blueprint's own LODCutoff figure
    /// into elmos — a CALIBRATION against how the retail game reads at distance, not a
    /// decoded unit; tune it, don't trust it.
    struct LodLevel {
        std::size_t batch = 0;
        float cutoffElmos = 0.0f;
    };
    std::map<rm::UnitTypeIndex, LodLevel> lodOfType;
    static constexpr float kLodElmosPerCutoff = 2.0f;

    /// Generation last drawn coarse in each slot. A replacement starts fine
    /// inside the transition band, even if its predecessor was far away.
    std::vector<rm::Generation> coarseGenerations;

    // Where each live unit ended up in `drawScratch`, by slot: which batch, and which index
    // within it. Empty for a slot that is dead or was never filled. This is what turns a
    // handle back into something the renderer can outline.
    std::vector<rm::SelectionEntry> drawIndexOf;

    // The reverse: which slot each drawn instance came from, parallel to `drawScratch`.
    // Picking happens against what is DRAWN — that is what the ray can see — and this is
    // what turns the hit back into a unit the sim knows about.
    std::vector<std::vector<rm::UnitIndex>> drawSlotOf;

    // --- Per-instance builder-arm aiming: presentation only --------------------------------
    //
    // Once the sim has moved a mobile builder into its exact build reach, the active
    // construction parks it there. Retail's BuilderArmManipulator aims the authored yaw and
    // pitch bone subtrees at the work; the hull does not turn. These maps are presentation
    // projections only: `Transform::heading` remains hashed sim state and is untouched.
    //
    // `builderTarget` is rebuilt from active constructions (slot → x, z, height above the
    // builder). `builderShownAim` persists across frames so each instance slews at its authored
    // rates and returns to rest when work ends, then is forgotten.
    std::unordered_map<rm::UnitIndex, std::array<float, 3>> builderTarget;
    std::unordered_map<rm::UnitIndex, rm::BuilderAimAngles> builderShownAim;

    // Secondary aim never feeds the simulation. The two samples follow the
    // snapshot clock even when a headless match advances without drawing.
    struct SecondaryAim {
        rm::BuilderAimAngles previous, current, shown;
        const rm::sim::Event* shot = nullptr; // Borrowed and consumed within advanceSecondaryTurrets.
    };
    struct TurretPoses {
        rm::sim::UnitId id;
        std::vector<SecondaryAim> byWeapon;
    };
    std::unordered_map<rm::UnitIndex, TurretPoses> secondaryAim;
    void advanceSecondaryTurrets(rm::TickIndex tick);
    void gatherSecondaryTurrets(float alpha, std::span<const rm::sim::UnitId> currentUnits);
    void poseSecondaryMuzzle(std::array<float, 3>& point, const rm::UnitBatch& batch,
                             std::size_t bone, sim::UnitId id, bool drawn,
                             rm::BuilderAimAngles primary) const;

    struct RackMotion {
        struct Slide {
            float travelMesh = 0;
            float returnMeshPerTick = 0;
        };
        sim::UnitId id;
        std::vector<Slide> slides;
        // Only single-shot, non-dual guns need a persistent exit cursor.
        std::vector<int> lastExit;

        void kick(std::uint32_t channel, float travel, float fraction) {
            if (!channel || travel == 0) return;
            if (slides.size() < channel) slides.resize(channel);
            slides[channel - 1] = {travel, std::abs(travel) * fraction};
        }
    };
    std::unordered_map<UnitIndex, RackMotion> rackMotion;

    [[nodiscard]] const RackMotion* rackPose(sim::UnitId id) const {
        const auto it = rackMotion.find(id.index);
        return it != rackMotion.end() && it->second.id == id ? &it->second : nullptr;
    }

    [[nodiscard]] std::uint8_t firingExit(sim::UnitId id, std::size_t weapon,
                                          std::uint8_t muzzle) const {
        if (muzzle != 0) return muzzle;
        const auto* pose = rackPose(id);
        if (!pose || weapon >= pose->lastExit.size() || pose->lastExit[weapon] < 0) return muzzle;
        return static_cast<std::uint8_t>(pose->lastExit[weapon]);
    }

    /// Legacy single-slide batches without a resolved joint palette.
    std::unordered_map<rm::UnitIndex, rm::RecoilSlide> recoilShown;
    /// The last beam strike each slot's shooter noted, so a dwelling beam lays
    /// a trail along its tracked end (C-290 `ScorchThread`): retail lays one
    /// `CreateSplat` per pass at the end's current position, and a dragged end
    /// draws a continuous line rather than one point per shot. Keyed by slot
    /// with the firing handle's generation — a recycled slot's first strike
    /// notes but does not bridge to its predecessor's end. Presentation only,
    /// erased with the slot, never hashed.
    std::unordered_map<rm::UnitIndex, std::pair<rm::Generation, std::array<float, 2>>> beamLastEnd;
    /// The tick each slot's unit deployed (construction finished), for one-shot
    /// deploy animations. Absent means match start — pre-placed units unfold as
    /// the match opens. Erased with the slot, like every other per-slot map.
    std::unordered_map<rm::UnitIndex, rm::TickIndex> deployedTick;
    struct RackReload {
        TickIndex tick;
        float seconds;
    };
    std::unordered_map<UnitIndex, RackReload> rackReloads;

    /// Only weapons with timed charge effects need a clock. The sim's actual
    /// cooldown, including burst gaps and rate modifiers, drives both edges.
    struct PendingCharge {
        sim::UnitId owner;
        sim::UnitId target;
        TickIndex fired;
        TickCount muzzleLead;
        TickCount rackLead;
        bool muzzleShown = false;
        bool rackShown = false;
    };
    std::map<std::pair<UnitIndex, std::size_t>, PendingCharge> pendingCharges;

    /// What happened that the player should look at: own units dying under fire,
    /// big things exploding. Recorded per tick from the sim's events, drawn on
    /// the minimap, jumped to by hotkey — presentation only, never the sim.
    enum class AlertKind : std::uint8_t { UnderAttack, BigExplosion };
    struct Alert {
        TickIndex tick = 0;
        float x = 0.0f;
        float z = 0.0f;
        AlertKind kind = AlertKind::UnderAttack;
        /// Whose view this was recorded for (kNoAlliance sees all). An observer
        /// flipping seats must not inherit another side's alarms.
        int viewer = kNoAlliance;
    };
    /// Capped ring: the newest thirty-two alarms, oldest dropped. A battle that
    /// stopped being news stops taking space.
    static constexpr std::size_t kMaxAlerts = 32;
    std::vector<Alert> alerts;

    /// Factory rally points, by builder slot: where a factory's products walk on
    /// completion instead of the default roll-off. Set by right-clicking the map
    /// with exactly one factory selected; forgotten with the slot.
    std::unordered_map<rm::UnitIndex, std::array<float, 2>> rallyPoints;

    /// How long an alarm stays on the minimap, in seconds. Authored, not ticked
    /// (§5.1): the caller derives ticks from the run rate.
    static constexpr float kAlertLifetimeSeconds = 30.0f;

    /// The back-th newest alarm for this viewer (0 is the latest), or nothing.
    /// An observer sees every side's alarms; a player only their own.
    [[nodiscard]] std::optional<Alert> alertNewest(std::size_t back) const {
        const int viewer = viewingAlliance();
        std::size_t seen = 0;
        for (auto it = alerts.rbegin(); it != alerts.rend(); ++it) {
            if (it->viewer != viewer && viewer != kNoAlliance) {
                continue;
            }
            if (seen == back) {
                return *it;
            }
            ++seen;
        }
        return std::nullopt;
    }
    // than beside it because every question that needs an army — may I select this,
    // may I shoot that, who banks the mass — starts from a unit.
    std::vector<rm::sim::Army> armies;

    /// What each faction fields, by role — so the opponent can ask for "a T1 extractor"
    /// instead of naming `/units/UEB1103/UEB1103_unit.bp` (P3.3).
    rm::data::Roster roster;

    /// The opponent's plan, from `data/opening.lua`. Falls back to `defaultOpening()`, which
    /// states the same thing in C++ so a build with no data directory still plays.
    rm::data::Opening opening = rm::data::defaultOpening();

    /// Every order this match has been given (P2.5).
    ///
    /// With the initial state this IS the match — §1.3's "the same command log produces the
    /// same match" naming something that exists rather than something intended. Written by
    /// `--command-log`.
    rm::sim::CommandLog commands;

    /// Transport awaiting one of the match's two deterministic command phases. This is not
    /// authoritative state: IDs are allocated at submission, while accepted issues become
    /// authoritative only when the phase dispatcher applies and records them.
    rm::sim::CommandBuffer commandInput;

    /// Who is participating, and which army each drives (P2.4).
    ///
    /// This replaces nothing yet — `playerArmy` below is still what the mouse and the HUD
    /// read — and that is deliberate: the level now EXISTS and is populated, so the code that
    /// needs it can start using it, but rewriting selection and the HUD to walk a player list
    /// is P2.5's job, where input becomes a command source with a player attached.
    std::vector<rm::sim::Player> players;

    /// The army the mouse belongs to. Only its units may be selected.
    ///
    /// Derived from `players` — the human's army, or `kNoArmy` when nobody is at the keyboard.
    /// Kept as a field because it is read in the frame loop and deriving it per frame would be
    /// a search for a value that cannot change mid-match.
    int playerArmy = rm::sim::kNoArmy;
    /// Manual all-unit showcase: the opposing army stays idle until attacked.
    bool allUnitsShowcase = false;

    /// The definitions themselves, owned here so the catalog's pointers stay valid.
    std::deque<rm::unitdef::UnitDef> definitions;

    /// The strategic icon glyphs loaded so far, in insertion order — which IS the pack's
    /// slot order, so `base + index` names an atlas cell (`ensureStrategicIconArt`). Names
    /// that failed to load are remembered apart, or a missing file would be re-read on
    /// every pack for the whole match.
    std::vector<std::pair<std::string, rm::dds::Texture>> strategicIconArt;
    std::set<std::string, std::less<>> strategicIconMissing;

    /// Shots in flight.
    std::vector<rm::sim::Projectile> projectiles;

    /// What the sim reported this tick (§7 P6.1). Owned here and handed to `Match`, like the
    /// projectile list — cleared by the tick, so nothing accumulates.
    rm::sim::EventQueue events;

    /// What each alliance can see (ADR-037). Empty — and therefore "everything is seen" —
    /// until `configureIntel` sizes it, which a skirmish does and a `--units` crowd does not.
    rm::sim::Intel intel;

    /// Reused across frames so plotting the minimap's blips is not an allocation a frame.
    /// Mutable because building the display out of a const scene is what every other draw
    /// path here does.
    mutable std::vector<rm::sim::Contact> contactScratch;

    /// Generation of the `Seen` contact occupying each unit slot, or zero when the viewer
    /// knows only a blip (or nothing). Rebuilt with `contactScratch`: indexing avoids an
    /// O(units x contacts) scan while the draw gather walks every snapshot entry.
    mutable std::vector<rm::Generation> seenContactGenerations;
    mutable std::optional<std::uint64_t> contactRevision;
    mutable int contactViewer = kNoAlliance;

    /// One economy per army, indexed by army. Empty outside a skirmish.
    std::vector<rm::sim::Economy> economies;

    /// `SimCallbacks.lua`'s module-local tables (`C-319`/`C-346`): pending
    /// diplomacy offers, ignored-offer lists, live map markers and the ping
    /// debounce. Scene-owned like `armies` because the callbacks negotiate over
    /// them; `rm::sim::doSimCallback` mutates it through `SimCallbackContext`.
    rm::sim::SimCallbackState simCallbacks;

    /// `ScenarioInfo.TeamGame` (`simInit.lua:162`): `Options.TeamLock ==
    /// 'locked'` refuses `BreakAlliance` and `RequestAlliedVictory` outright.
    /// Set from the scenario options at match build; false everywhere else.
    bool teamLock = false;
    std::vector<rm::sim::UnitResourceFlow> resourceFlows;

    /// Everything under construction, all armies together. Partitioned per army each tick
    /// rather than held per army, because a build is a thing in the world and belongs with
    /// the others rather than filed under its owner.
    std::vector<rm::sim::Construction> building;

    /// Who lent build power to which `building` row this tick — the sim's own answer to
    /// "is anyone helping", rewritten every tick. Presentation state the build streams
    /// are drawn from; never saved or hashed.
    std::vector<rm::sim::AssistLink> assistLinks;

    /// Funded unit-capture tasks, all armies together — the same world-thing reasoning
    /// as construction above. The sim reconciles, funds and applies them; the scene
    /// owns the vector so it survives across ticks.
    std::vector<rm::sim::CaptureWork> captures;

    /// `buildable` USED TO BE HERE, and its absence is the fix (`#3090`).
    ///
    /// It was a second registry of definitions, indexed 0..N in registration order and typed
    /// `rm::UnitTypeIndex` — the same type name the catalog uses for a completely different
    /// number. `Construction::blueprintIndex` meant "an index into `scene.buildable`" while
    /// `sim::applyCommand` read `catalog.def(command.buildType)`, so routing a build order
    /// through the one order path turned a 36-mass extractor into an 18,000-mass experimental
    /// and the economy never paid it off. The doc comment on `resolveBuildable` described the
    /// unified design for weeks; the code never caught up.
    ///
    /// Now there is one registry. `resolveBuildable` registers into `definitions` + `catalog`
    /// like everything else and returns a REAL type index, so the sim, the catalog and the draw
    /// gather all mean the same number by it.

    /// The VFS path behind each registered type, indexed BY TYPE INDEX. What a FINISHED
    /// construction spawns from: a definition alone cannot resolve a model.
    ///
    /// Sparse in the sense that a type registered from a model rather than a blueprint has an
    /// empty entry — that is a legitimate state (`--units` spawns bare models), not a hole.
    std::vector<std::string> pathForType;

    /// The draw batch each TYPE is rendered by, indexed by type index, or `kNoBatch`.
    ///
    /// WHY THIS EXISTS. The gather used to read `batch = unit.type` — the two index spaces were
    /// the same number by construction, and `resolveUnits` asserted it. That assertion is what
    /// made a buildable type impossible to register before something of it spawned, because
    /// doing so would have shifted every later type past its batch.
    ///
    /// With a real mapping, a type may exist with nothing to draw it — which is exactly what a
    /// blueprint that is buildable but not yet built IS. The gather skips those, as it already
    /// did for a type past the end of `drawScratch`; the difference is that now that state is
    /// representable on purpose rather than by running off the end of an array.
    static constexpr std::size_t kNoBatch = static_cast<std::size_t>(-1);

    // Kept between frames like drawScratch. Every lane invalidates its slot
    // before fog/LOD checks; stale coordinates cannot resurrect a hidden unit.
    struct StagedDraw {
        rm::UnitInstance instance{};
        std::array<float, 3> shieldCentre{};
        float shieldRadius = 0;
        std::size_t batch = kNoBatch;
    };
    std::vector<StagedDraw> stagedDraws;
    std::vector<std::size_t> batchForType;

    /// Records that `type` draws with `batch`, growing the map as types are registered.
    void setBatchForType(rm::UnitTypeIndex type, std::size_t batch) {
        if (batchForType.size() <= static_cast<std::size_t>(type)) {
            batchForType.resize(static_cast<std::size_t>(type) + 1, kNoBatch);
        }
        batchForType[static_cast<std::size_t>(type)] = batch;
    }

    /// The batch for a type, or `kNoBatch` when it has none.
    [[nodiscard]] std::size_t batchOf(rm::UnitTypeIndex type) const noexcept {
        const auto index = static_cast<std::size_t>(type);
        return index < batchForType.size() ? batchForType[index] : kNoBatch;
    }

    /// The VFS path a type was loaded from, or empty.
    [[nodiscard]] std::string_view pathOf(rm::UnitTypeIndex type) const noexcept {
        const auto index = static_cast<std::size_t>(type);
        return index < pathForType.size() ? std::string_view{pathForType[index]}
                                          : std::string_view{};
    }

    /// Records the path a type was loaded from.
    void setPathForType(rm::UnitTypeIndex type, std::string_view path) {
        if (pathForType.size() <= static_cast<std::size_t>(type)) {
            pathForType.resize(static_cast<std::size_t>(type) + 1);
        }
        pathForType[static_cast<std::size_t>(type)] = std::string{path};
    }

    /// Records the per-type facts the passability grids and the draw scale read.
    ///
    /// INDEXED RATHER THAN APPENDED, and that is the whole point. These three were
    /// `push_back`ed at the batch-creation sites, which worked only while every type WAS a
    /// batch. The moment `resolveBuildable` began registering a type with no batch (`#3090`),
    /// appending fell one behind and every later type read the wrong slope limit and the wrong
    /// model scale — which moved a screenshot, because `instanceFor` reads `typeScale[type]`.
    ///
    /// That is the same parallel-array hazard the third batch site's own comment records having
    /// been bitten by before. Setting by index cannot fall behind, whatever order types are
    /// registered in.
    void setTypeTraits(rm::UnitTypeIndex type, rm::data::MoveDef move, float scale) {
        const auto index = static_cast<std::size_t>(type);
        if (moveDefForType.size() <= index) {
            moveDefForType.resize(index + 1);
            typeScale.resize(index + 1, 1.0f);
            tarmacForType.resize(index + 1);
        }
        moveDefForType[index] = move;
        typeScale[index] = scale;
    }

    /// The TYPE each spawned blueprint reuses, so twenty tanks are one type, one batch and
    /// one draw call rather than twenty. Keyed by VFS path, same as the cache in
    /// spawnCommanders is keyed by faction.
    ///
    /// **THIS HELD A BATCH INDEX AND WAS READ AS A TYPE INDEX** (`#3090`) —
    /// `static_cast<rm::UnitTypeIndex>(found->second)` in `spawnUnit`, which was correct only
    /// while the two numbers were the same by construction. It is the type now; the batch comes
    /// from `batchOf`. This was the regression the screenshot caught when the index spaces were
    /// separated, and it is exactly the class of bug that separating them exists to prevent.
    std::map<std::string, rm::UnitTypeIndex, std::less<>> typeForBlueprint;

    /// Set when a spawn added instances mid-simulation, so the tick loop knows its
    /// collision spans point at moved storage and rebuilds them.
    bool grewThisTick = false;

    /// What the dead left behind, as OBJECTS (§7 P6.2).
    ///
    /// This used to be `std::vector<rm::DecalVertex>` — GPU vertices accumulated per death —
    /// which made a triangle list the only record that anything had died there. The sim owns
    /// the fact now (`sim::FeatureStore`) and the decals are a projection of it, rebuilt from
    /// `wreckDecals()` when the count changes. Same shape as the units: state in the sim,
    /// geometry derived at the boundary.
    rm::sim::FeatureStore features;

    /// The scorch marks, projected from `features`. Rebuilt when a wreck is added rather than
    /// every frame — a wreck does not move, so there is nothing to recompute otherwise.
    std::vector<rm::DecalVertex> wreckDecals;

    /// How many features `wreckDecals` was built from, so the rebuild happens exactly when
    /// there is something new to draw.
    std::uint64_t wreckDecalsFrom = 0;  ///< the FeatureStore revision the decals were built at

    /// Which scorch table laid a mark: retail's base explosion path or one of
    /// the per-weapon `OnImpact` overrides laying its own decal beside it
    /// (C-484: `AIFSonanceShell02`/suthanus crater pair at 10/12 elmos,
    /// `CIFArtilleryProton01` scorch_011 at 10, napalm scorch_001 at 3.75-5,
    /// EMP nuke_scorch_001 at 28, frag scorch_004 at 2.25-3.75, zhanasee
    /// Scorch_012 at 40, quantum `Crater01_*` pair at 50). Carries the corpus
    /// texture projection. Elmos and seconds; texture names in corpus files.
    enum class ImpactMarkScript : std::uint8_t {
        BaseScorch,  ///< `defaultexplosions.lua` splat/decal split (C-290)
        SonanceCrater,  ///< `AIFSonanceShell02`/`SIFSuthanusArtilleryShell02` (12 elmos)
        ProtonScorch,  ///< `CIFArtilleryProton01_script.lua:15` (10 elmos)
        NapalmScorch,  ///< `TIFNapalmCarpetBomb01/02_script.lua` (3.75-5 elmos)
        EmpScorch,  ///< `CIFEMPFluxWarhead02_script.lua:116` (28 elmos)
        FragScorch,  ///< `AIFFragmentationSensorShell03_script.lua:20` (2.25-3.75 elmos)
        AntimatterScorch,  ///< `TIFHETacticalNuclearShell01` (`terranprojectiles.lua:94-95`, 16 elmos, 50 s)
        AntimatterShellScorch,  ///< `TIFAntiMatterShells01` (`terranprojectiles.lua:117-118`, 16 elmos, 30 s)
        AntimatterSmallScorch,  ///< `TIFAntiMatterShells02` (`terranprojectiles.lua:117-118` at `FxSplatScale` 4, 8 elmos, 30 s)
        SmallYieldScorch,  ///< `TIFSmallYieldNuclearBomb01` (`terranprojectiles.lua:284`, 6 elmos, 200 s)
        QuarkSplat,  ///< `AIFBombQuark01` (`aeonprojectiles.lua:600`, scale 3 splat, 12 elmos)
        ZhanaseeScorch,  ///< `SBOZhanaseeBomb01_script.lua:29` (40 elmos)
        CybranProtonScorch,  ///< `CIFProtonBomb01` (`cybranprojectiles.lua:79`, 12 elmos, 200 s)
        StrategicNukeCrater,  ///< `TIFMissileNuke01/02` via `UEFNukeEffectController01_script.lua:50-52` (`Crater01_*` pair at 50, permanent)
        QuantumCrater,  ///< `AIFQuantumWarhead02_script.lua:119-120` (`Crater01_*` pair, 50 elmos)
        SeraphimNukeCrater,  ///< `SIFExperimentalStrategicMissile01`/`SBOInfernoExperimentalStrategicBomb01` via `SeraphimNukeEffectController01_script.lua:187-188` (`Scorch_012` at 300, permanent)
        OhwalliScorch,  ///< `SBOOhwalliStrategicBomb01` + `SIFInainoStrategicMissile01/02` via `SBOOhwalliBombEffectController01`/`InainoEffectController01:75-76` (`Scorch_012_albedo` at 80, permanent)
        ScuDeathCrater,  ///< `SCUDeath01_script.lua` (`Crater01_*` pair at 20, `nuke_scorch_003_albedo` at 20, permanent)
    };
    /// Where shots hit ground that killed nothing. Retail scorches terrain hits, and
    /// a battle that only marks its kills forgets most of what happened there.
    /// Capped: oldest drop out as new ones land, or a long bombardment grows this
    struct ImpactMark {
        /// App tick the shot landed on, so the projection can retire the
        /// mark at retail's scorch lifetime. App-side (presentation), never
        /// hashed — the sim stays bit-identical.
        TickIndex tick = 0;
        float x = 0.0f;
        float z = 0.0f;
        /// The shot's blast radius in elmos (`Combat.hpp` C-290: retail scales
        /// scorch by explosion size). Zero for a direct hit with no blast.
        /// Carried so the projection draws the scorch over the blast area.
        float blastRadiusElmos = 0.0f;
        /// Retail's texture pick for this scorch (`defaultexplosions.lua`
        /// C-290): one of 10 splat textures (`scorch_001`-`010_albedo`) at
        /// splat scale, one of 10 decal textures (same names, past the 1.2
        /// scale split). Derived from the mark's own position bits like the
        /// rotation angle — replay-identical, off the sim RNG (C-297). Selects
        /// the mounted albedo when projecting the mark onto the terrain.
        int textureIndex = 0;
        /// Retail's LOD pick for this scorch (`defaultexplosions.lua:211,215`
        /// C-290): both paths pass `GetRandomFloat(200,350)`. Derived from the
        /// mark's own position bits like the rotation angle — replay-identical,
        /// off the sim RNG (C-297), so the future FA-PRESENT LOD projection
        /// culls what retail would have culled.
        int lod = 200;
        /// Retail's scripted decal for this mark (C-484): `BaseScorch` rides
        /// the blast-derived splat/decal split, any other value draws the
        /// weapon's own authored texture at its authored size in elmos.
        ImpactMarkScript script = ImpactMarkScript::BaseScorch;
        /// Retail's `ScorchThread` `CreateSplat` lifetime for this mark, in
        /// seconds (`lua/sim/collisionbeams/*_collisionbeam.lua` C-290):
        /// per-class — quantum 150, hiro 70, ultra pair 50, the rest 100.
        /// Read only when `beamThread` is set. Presentation only, never hashed.
        float beamLifetimeSeconds = 100.0f;
        /// Retail's `ScorchThread` `CreateSplat` draw size for this mark, in
        /// elmos (`lua/sim/collisionbeams/*_collisionbeam.lua` C-290): the
        /// `size` local per pass — 3.5+Random*3.5 opening on the
        /// quantum/orbital bodies, 4+Random*1 on the experimental phason,
        /// 1.5+Random*1.5 on the microwave/phason/hiro openings, 1.1+Random*1.1
        /// on the lightning surface, 1+Random*1 on the ultra pair.
        float beamSizeElmos = 0.0f;
        /// True when laid by a dwelling collision beam's `ScorchThread`
        /// (`lua/sim/collisionbeams/*_collisionbeam.lua` C-290): the thread's
        /// `CreateSplat` carries its own fixed lifetime (the 7th arg,
        /// per-class), not the 300-600 s explosion spread. Presentation only.
        bool beamThread = false;
    };
    static constexpr std::size_t kMaxImpactMarks = 512;
    std::vector<ImpactMark> impactMarks;
    std::uint64_t impactMarksRevision = 0;
    std::uint64_t impactDecalsFrom = 0;

    /// Death explosions set off, and the damage they dealt. BOTH, because they answer
    /// different questions: a blast that goes off and hurts nothing is the ordinary case when
    /// two commanders kill each other in the same tick, and reporting only the damage would
    /// make that look like the explosions never happened.
    std::size_t deathBlasts = 0;
    rm::sim::Mag deathBlastDamage{};

    /// How many commanders each army STARTED with, indexed by army. The win condition
    /// needs it to tell "lost its commander" from "never had one" — a `--units` crowd must
    /// not be declared a draw on the first tick.
    std::vector<int> commandersEver;

    /// Living commanders per army, recounted each tick.
    ///
    /// Delegates now: the sim owns the definition of "a living commander of army N", and this
    /// used to be a second copy of it walking a different layout. `UnitCensus` (P1.3) makes
    /// the same answer O(1), and wiring it here is P3's job — the scan is still cheap next to
    /// a tick, and swapping it now would be a second change riding on this one.
    [[nodiscard]] std::vector<int> countCommanders() const {
        return rm::sim::countCommanders(store, catalog, armies.size());
    }

    /// Rotates the snapshots and takes a fresh one (§7 P7.1).
    ///
    /// Called once per SIM TICK, not once per frame — the whole point is that the two snapshots
    /// are a tick apart. Called outside the tick too, after a spawn, and there `previous` and
    /// `current` end up equal, which is exactly right: a unit that has just appeared has not
    /// travelled anywhere, so there is nothing for any alpha to blend.
    void publish(rm::TickIndex tick) {
        std::swap(snapshotPrevious, snapshotCurrent);
        rm::sim::snapshotInto(store, tick, snapshotCurrent);
        // Pose the presentation copy before interpolation. A positive turn
        // (toward +X) lowers the right wing: the shader needs negative roll.
        // Derive demand from the shortest yaw delta, never an unsigned roll.
        for (auto& unit : snapshotCurrent.units) {
            const auto* def = catalog.def(unit.type);
            if (!def || !def->airWinged) continue;
            const auto& motion = store.motion()[unit.id.index];
            if (!motion.airborne || motion.attached) continue;
            const auto* before = snapshotTransform(snapshotPrevious, unit.id);
            if (!before) continue;
            auto& hull = unit.transform;
            if (snapshotPrevious.tick == tick) {
                // A headless capture publishes the final tick again.
                hull.pitch = before->pitch;
                hull.roll = before->roll;
                continue;
            }
            constexpr float radiansPerBrad = 6.283185307179586f / 65536;
            const float turned = static_cast<std::int16_t>(hull.heading - before->heading)
                                 * radiansPerBrad;
            const float bank = static_cast<std::int16_t>(before->roll) * radiansPerBrad;
            const float dt = gAppTickRate.secondsPerTick();
            const float demand = std::clamp(-2.0f * def->airBankFactor * turned, -0.95f, 0.95f);
            const float step = def->airKRoll * dt / (1.0f + def->airKRollDamping * dt);
            hull.roll = sim::bradFromRadians(bank + std::clamp(demand - bank, -step, step));

            const auto& v = motion.velocity;
            const float speed = std::hypot(sim::fxToFloat(v[0]), sim::fxToFloat(v[2]));
            const float pitch = -std::atan2(sim::fxToFloat(v[1]), std::max(speed, 1.0f));
            hull.pitch = sim::bradFromRadians(std::clamp(pitch, -0.38f, 0.38f));
        }
        // A headless capture publishes the final tick again without stepping.
        if (snapshotPrevious.tick == tick) copyLaunchPoses();
        ++snapshotRevision;
    }

    /// Refills `drawScratch` and `drawIndexOf` from the store.
    ///
    /// One contiguous run per batch, because that is what the GPU is uploaded: the store is
    /// flat and a draw call wants one model's instances together. Dead units are left out —
    /// a corpse's scale is already zero so drawing it costs a collapsed mesh, but leaving it
    /// out costs nothing at all.
    ///
    /// The scratch vectors are cleared rather than freed, so a steady-state frame does no
    /// allocation after the first few.
    ///
    /// It also re-points each batch's `instances` span at its scratch vector, which is not
    /// tidiness — it is a correctness requirement with a sharp edge. `Renderer::setUnits`
    /// takes each batch's instance capacity from `batch.instances.size()`, and a batch built
    /// mid-match starts with an empty span. Before the flat store, `spawnUnit` re-pointed the
    /// span on every spawn, so a new batch was never empty by the time `setUnits` saw it;
    /// there is no per-batch vector to re-point any more. Doing it here means the invariant
    /// holds wherever the gather is called, rather than at four call sites that must
    /// remember. (The span also goes stale on its own: a scratch vector that grows past its
    /// capacity reallocates.)
    /// The alliance whose view the screen shows, or `kNoAlliance` for one that sees all.
    ///
    /// `--observer` seats nobody, and nobody is exactly who should see the whole board: that
    /// is what watching two scripted opponents play each other means. A scene with no intel
    /// configured answers the same way, which is every scene that predates ADR-037.
    static constexpr int kNoAlliance = -1;

    [[nodiscard]] int viewingAlliance() const noexcept {
        if (!intel.active() || playerArmy == rm::sim::kNoArmy) {
            return kNoAlliance;
        }
        const auto army = static_cast<std::size_t>(playerArmy);
        return army < armies.size() ? armies[army].alliance : kNoAlliance;
    }

    /// Rebuilds the presentation's exact-unit visibility from the sim's contact authority.
    /// A radar/sonar contact remains in `contactScratch` for anonymous blip drawing, but does
    /// not enter `seenContactGenerations` and therefore cannot leak a mesh, team or health.
    void refreshViewerContacts() const {
        const int viewer = viewingAlliance();
        if (contactRevision == snapshotRevision && contactViewer == viewer) {
            return;
        }
        contactRevision = snapshotRevision;
        contactViewer = viewer;
        contactScratch.clear();
        seenContactGenerations.assign(store.slotCount(), rm::Generation{0});
        if (viewer == kNoAlliance) {
            return;
        }
        rm::sim::contactsFor(viewer, store, catalog, armies, intel, snapshotCurrent.tick,
                             contactScratch);
        for (const rm::sim::Contact& contact : contactScratch) {
            if (contact.kind == rm::sim::ContactKind::Seen
                && contact.unit.index < seenContactGenerations.size()) {
                seenContactGenerations[contact.unit.index] = contact.unit.generation;
            }
        }
    }

    /// Whether the viewer's contact table identifies this exact generation as seen.
    [[nodiscard]] bool visibleToViewer(rm::sim::UnitId unit) const {
        refreshViewerContacts();
        if (viewingAlliance() == kNoAlliance) {
            return true;
        }
        return unit.generation != 0 && unit.index < seenContactGenerations.size()
            && seenContactGenerations[unit.index] == unit.generation;
    }

    /// Whether a point event or projectile is inside the viewer's current sight.
    [[nodiscard]] bool visibleToViewer(rm::sim::Fx x, rm::sim::Fx z) const noexcept {
        const int viewer = viewingAlliance();
        return viewer == kNoAlliance || intel.sees(viewer, rm::sim::IntelKind::Vision, x, z);
    }

    /// Own and allied notifications are always known, even for a zero-vision unit.
    [[nodiscard]] bool alliedWithViewer(int army) const noexcept {
        const int viewer = viewingAlliance();
        return viewer == kNoAlliance
            || (army >= 0 && static_cast<std::size_t>(army) < armies.size()
                && armies[static_cast<std::size_t>(army)].alliance == viewer);
    }

    /// Hands the viewer's vision grid to whatever draws this scene.
    ///
    /// TEMPLATED ON THE TARGET because the two paths take different types — a `Window` in
    /// the interactive loop and a bare `Renderer` in the headless capture — and both have
    /// the same two calls. The alternative was an interface with two implementations, for
    /// two call sites, to abstract over a pair of methods that already agree.
    template <typename Target>
    void applyFog(Target& target) const {
        const int viewer = viewingAlliance();
        if (viewer == kNoAlliance) {
            target.clearFog();  // an observer sees the whole board; that is what watching is
            return;
        }
        const rm::sim::IntelGrid& sight = intel.grid(viewer, rm::sim::IntelKind::Vision);
        target.setFog(sight.counts(), sight.squaresX(), sight.squaresZ(),
                      static_cast<float>(sight.squaresX())
                          * rm::sim::fxToFloat(sight.squareElmos()),
                      static_cast<float>(sight.squaresZ())
                          * rm::sim::fxToFloat(sight.squareElmos()));
    }

    /// `eye`, when given, is the camera position in world elmos and switches far
    /// instances onto their coarse batches — the windowed loop passes it; headless
    /// captures do not, and draw everything fine, which is what a screenshot wants.
    ///
    /// `dtSeconds` paces the builder-arm turn (presentation only, see the members).
    /// Zero — the headless default — means "arrive at once", which is what a screenshot
    /// wants: the same command captures the same facing every run.
    void gatherForDrawing(float alpha = 1.0f, const std::array<float, 3>* eye = nullptr,
                          std::span<const rm::sim::UnitId> currentUnits = {},
                          float dtSeconds = 0.0f, const rm::HeightField* field = nullptr) {
        // FROM THE SNAPSHOTS, not from the store (§7 P7.1/P7.2). This used to walk
        // `store.transforms()` and `store.motion()` directly, which is why motion stepped at
        // the tick rate: a frame drew wherever the sim happened to be, and there was no second
        // state to blend with.
        if (interpolate) {
            rm::interpolate(snapshotPrevious, snapshotCurrent, alpha, drawUnits);
            rm::projectCurrentUnits(snapshotCurrent, currentUnits, drawUnits);
        } else {
            rm::project(snapshotCurrent, drawUnits);
        }

        drawScratch.resize(batches.size());
        drawSlotOf.resize(batches.size());
        for (std::vector<rm::UnitInstance>& batch : drawScratch) {
            batch.clear();
        }
        for (std::vector<rm::UnitIndex>& batch : drawSlotOf) {
            batch.clear();
        }
        drawIndexOf.assign(store.slotCount(), rm::SelectionEntry{});
        const bool chooseLod = eye != nullptr && !lodOfType.empty();
        if (chooseLod) coarseGenerations.resize(store.slotCount());
        shieldScratch.clear();

        refreshViewerContacts();

        // Who is building what, by builder slot — the goal each drawn builder turns toward.
        // First entry wins: a builder works one site at a time (`startCommand` refuses
        // concurrent builds), so a second row naming the same builder is queued work.
        builderTarget.clear();
        for (const rm::sim::Construction& work : building) {
            if (work.finished() || work.upgradeOf != rm::sim::UnitId{}
                || !store.alive(work.builder)) {
                continue;  // done, an in-place upgrade, or a builder already gone
            }
            const rm::unitdef::UnitDef* product =
                catalog.def(static_cast<rm::UnitTypeIndex>(work.blueprintIndex));
            builderTarget.emplace(
                work.builder.index,
                std::array<float, 3>{rm::sim::fxToFloat(work.position[0]),
                                     rm::sim::fxToFloat(work.position[2]),
                                     product != nullptr ? product->meshHeightElmos * 0.5f
                                                        : 0.0f});
        }
        // Forget the drawn arm pose of anything no longer alive — a freed slot will be reused,
        // and the new tenant must not inherit its predecessor's aim. A default UnitId is
        // never live (generations start at 1), so `idAt` answers for a freed slot too.
        std::erase_if(builderShownAim, [this](const auto& kv) {
            return !store.alive(store.idAt(kv.first));
        });
        std::erase_if(rackMotion, [this](const auto& kv) {
            return !store.alive(kv.second.id);
        });
        std::erase_if(recoilShown, [this](const auto& kv) {
            return !store.alive(store.idAt(kv.first));
        });
        std::erase_if(beamLastEnd, [this](const auto& kv) {
            return !store.alive(store.idAt(kv.first));
        });
        std::erase_if(deployedTick, [this](const auto& kv) {
            return !store.alive(store.idAt(kv.first));
        });
        std::erase_if(rackReloads, [this](const auto& kv) {
            return !store.alive(store.idAt(kv.first));
        });

        // STAGE, fork-joined (ADR-036/D15). Everything a lane computes is a
        // pure function of its own DrawUnit plus read-only tables — fog,
        // batch/LOD maps, catalog, batch metadata — so the frame's work can
        // reorder freely. What stays serial in the merge below is everything
        // that writes shared state in draw order: `drawIndexOf` (the picking
        // answer), the ordered batch appends, `shieldScratch`, and
        // `builderShownAim`, the one map the per-unit path actually mutates.
        stagedDraws.resize(drawUnits.size());
        const auto stage = [&](std::size_t first, std::size_t last) {
            for (std::size_t i = first; i < last; ++i) {
                auto& draw = stagedDraws[i];
                draw.batch = kNoBatch;
                draw.shieldRadius = 0;
                const rm::DrawUnit& unit = drawUnits[i];
                if (!visibleToViewer(unit.id)) {
                    continue;  // ADR-037 fog: nothing staged, nothing merged
                }
                const std::size_t fineBatch = batchOf(unit.type);
                if (fineBatch >= drawScratch.size()) {
                    continue;  // a type with no batch: nothing to draw it with
                }
                draw.batch = fineBatch;
                if (chooseLod) {
                    const auto lod = lodOfType.find(unit.type);
                    if (lod != lodOfType.end() && lod->second.batch < drawScratch.size()) {
                        // Zoom moves the eye vertically. Hold the current mesh through
                        // small reversals, staggering the band from 5 to 12 percent
                        // by slot so a whole formation never switches in lockstep.
                        const float dx = unit.position[0] - (*eye)[0];
                        const float dy = unit.position[1] - (*eye)[1];
                        const float dz = unit.position[2] - (*eye)[2];
                        const auto slot = unit.id.index;
                        const bool coarse = coarseGenerations[slot] == unit.id.generation;
                        const auto stagger = (slot * 2654435761u) >> 29;
                        const float band = 0.05f + 0.01f * static_cast<float>(stagger);
                        const float cutoff = lod->second.cutoffElmos * (coarse ? 1 - band : 1 + band);
                        if (dx * dx + dy * dy + dz * dz > cutoff * cutoff) {
                            draw.batch = lod->second.batch;
                        }
                    }
                }
                draw.instance = instanceFor(unit, fineBatch, draw.batch, field);
                const rm::sim::UnitCatalog::ShieldInfo& shield =
                    catalog.shield(unit.type);
                if (shield.exists() && shield.shape == rm::unitdef::ShieldShape::Sphere
                    && (unit.shieldActive || store.health()[unit.id.index].shield.rechargeRemaining
                        || shieldReactions.contains(unit.id.index))) {
                    draw.shieldCentre = unit.position;
                    draw.shieldCentre[1] +=
                        rm::sim::fxToFloat(shield.verticalOffsetElmos);
                    draw.shieldRadius = rm::sim::fxToFloat(shield.radiusElmos);
                }
            }
        };
        // --bench-gather, 256 tracked units: 16 us inline vs 32 us on
        // eight lanes. At 1,024 the pool wins. Split at the geometric midpoint.
        constexpr std::size_t parallelThreshold = 512;
        if (drawUnits.size() < parallelThreshold) stage(0, drawUnits.size());
        else rm::parallelFor(drawUnits.size(), stage);

        // MERGE, serial and in draw order — `shieldScratch` order, per-batch
        // instance order and the instance index `drawIndexOf` records all come
        // from this walk, exactly as the single loop produced them.
        for (std::size_t i = 0; i < drawUnits.size(); ++i) {
            auto& draw = stagedDraws[i];
            if (draw.batch == kNoBatch || draw.batch >= drawScratch.size()) {
                continue;
            }
            const rm::DrawUnit& unit = drawUnits[i];
            const std::size_t batch = draw.batch;
            if (draw.shieldRadius > 0.0f) {
                const auto& shield = store.health()[unit.id.index].shield;
                const float strength = rm::sim::magToFloat(shield.current)
                                     / rm::sim::magToFloat(shield.maximum);
                ShieldInstance shell{draw.shieldCentre, draw.shieldRadius, strength};
                const auto it = shieldReactions.find(unit.id.index);
                const auto* reaction = it != shieldReactions.end() && it->second.owner == unit.id
                                           ? &it->second : nullptr;
                const float dt = gAppTickRate.secondsPerTick();
                const float elapsed = alpha * dt;
                if (reaction) {
                    shell.waves = reaction->waves;
                    for (auto& wave : shell.waves) wave[3] += elapsed / kRippleSeconds;
                }
                if (!unit.shieldActive) {
                    shell.deployment = 0;
                    if (reaction && reaction->collapseLeft > elapsed) {
                        shell.deployment = -(reaction->collapseLeft - elapsed) / kCollapseSeconds;
                    } else if (shield.rechargeRemaining > 0) {
                        // Follow paid ticks, including a stalled economy, not wall time.
                        const float remaining = static_cast<float>(shield.rechargeRemaining)
                                                - sim::fxToFloat(shield.rechargeProgress);
                        const float duration = static_cast<float>(catalog.shield(unit.type).recharge) * dt;
                        const float rebuild = std::min(kReformSeconds, duration * 0.5f);
                        if (rebuild > 0) shell.deployment = std::clamp(1 - remaining * dt / rebuild, 0.0f, 1.0f);
                    }
                    shell.radius *= std::abs(shell.deployment);
                }
                if (shell.radius > 0) shieldScratch.push_back(shell);
            }
            // Still keyed by SLOT, because that is what selection and picking name a
            // unit by, and a snapshot entry carries the id it came from.
            const auto slot = static_cast<std::size_t>(unit.id.index);
            const auto fineBatch = batchOf(unit.type);
            if (slot < drawIndexOf.size()) {
                drawIndexOf[slot] =
                    rm::SelectionEntry{.batch = batch, .instance = drawScratch[batch].size()};
                if (chooseLod) {
                    coarseGenerations[slot] = batch != fineBatch ? unit.id.generation : 0;
                }
            }
            // A simplified mesh may lack a joint. Keep driving the primary
            // rig so returning to it never restarts the arm, slide or clip.
            auto& instance = draw.instance;
            applyBuilderArm(instance, unit, fineBatch, dtSeconds);
            applyRecoil(instance, unit, fineBatch);
            const auto& pose = batches[fineBatch];
            // One-shot deploy: the phase carries cycles since the unit deployed,
            // and the shader clamps past the end to hold the last frame. Absent
            // means match start — pre-placed units unfold as the match opens.
            if (!pose.animation && pose.unpackOneshot && pose.unpackAnimation) {
                const auto deployed = deployedTick.find(unit.id.index);
                const rm::TickIndex since =
                    deployed != deployedTick.end() ? deployed->second : 0;
                instance.animationPhase = rm::unpackPhase(
                    since, snapshotCurrent.tick, gAppTickRate.secondsPerTick(),
                    pose.unpackAnimation->duration);
            } else if (!pose.animation && !pose.unpackAnimation && pose.reloadAnimation) {
                // Only stamp the phase if the renderer baked the reload clip.
                const auto reload = rackReloads.find(unit.id.index);
                if (reload != rackReloads.end()) {
                    instance.animationPhase = rm::unpackPhase(
                        reload->second.tick, snapshotCurrent.tick,
                        gAppTickRate.secondsPerTick(), reload->second.seconds);
                }
            }
            drawScratch[batch].push_back(instance);
            drawSlotOf[batch].push_back(unit.id.index);
        }

        // Shots with an original mesh. An alpha of one means "exactly the current tick" (the
        // headless capture's call); anything below it is a frame's fraction of a tick and the
        // shot is extrapolated by it, the way its strip would be.
        gatherProjectileMeshes(alpha < 1.0f ? alpha : 0.0f);
        gatherSecondaryTurrets(interpolate ? std::clamp(alpha, 0.0f, 1.0f) : 1.0f,
                               currentUnits);

        for (std::size_t batch = 0; batch < batches.size(); ++batch) {
            batches[batch].instances = drawScratch[batch];
        }
    }

    /// One original projectile mesh: the batch that draws it and its blueprint scale.
    struct ProjectileMesh {
        std::size_t batch = kNoBatch;
        float scale = 1.0f;
    };
    /// By case-folded `_proj.bp` path. Filled by `loadProjectileMeshes`; empty when the
    /// content ships none. Their batches have no unit slots, so `drawSlotOf` stays empty for
    /// them and picking never lands on a shot.
    std::map<std::string, ProjectileMesh, std::less<>> projectileMeshes;

    /// Appends one instance per visible in-flight shot whose definition has a mesh, pointed
    /// along its velocity. The unit shader yaws +Z to (sin, cos) and a positive pitch tips
    /// the nose down, so yaw is atan2(vx, vz) and pitch is minus the climb angle.
    void gatherProjectileMeshes(float ahead) {
        if (projectileMeshes.empty()) return;
        for (const rm::sim::Projectile& shot : projectiles) {
            if (shot.pendingImpact != rm::sim::ImpactType::Invalid) continue; // delivered this tick
            const auto found = projectileMeshes.find(rm::foldedVisualKey(shot.visualId));
            if (found == projectileMeshes.end() || found->second.batch >= drawScratch.size()) continue;
            const std::array<float, 3> velocity{rm::sim::fxToFloat(shot.velocity[0]),
                                                rm::sim::fxToFloat(shot.velocity[1]),
                                                rm::sim::fxToFloat(shot.velocity[2])};
            const std::array<float, 3> at{rm::sim::fxToFloat(shot.position[0]) + velocity[0] * ahead,
                                          rm::sim::fxToFloat(shot.position[1]) + velocity[1] * ahead,
                                          rm::sim::fxToFloat(shot.position[2]) + velocity[2] * ahead};
            if (!visibleToViewer(rm::sim::fxFromFloat(at[0]), rm::sim::fxFromFloat(at[2]))) continue;
            const float level = std::hypot(velocity[0], velocity[2]);
            const int owner = shot.firedByArmy;
            drawScratch[found->second.batch].push_back(rm::UnitInstance{
                .position = at,
                .rotationY = std::atan2(velocity[0], velocity[2]),
                .scale = found->second.scale,
                .teamColour = owner >= 0 && static_cast<std::size_t>(owner) < armies.size()
                                  ? rm::teamColour(static_cast<std::size_t>(owner))
                                  : rm::kTeamColours[0],
                .rotationX = -std::atan2(velocity[1], level),
            });
        }
    }

    /// Builds the GPU's view of one unit from the sim's.
    ///
    /// THE PROJECTION, and the reason `UnitInstance` is no longer sim state (P2.2). Everything
    /// here is derived: the position and angles convert from fixed point, the scale is a
    /// property of the TYPE, the colour is a property of the ARMY, and the walk-cycle phase is
    /// the ground the unit has covered divided by the stride its animation implies.
    ///
    /// One way only. Nothing reads a `UnitInstance` back into the store — that would be a
    /// float round-trip through the middle of a match, which is exactly what fixed point is
    /// for avoiding.
    /// TAKES A `DrawUnit` now, not a slot and two sim structs (§7 P7.2). The position and
    /// angles arrive already interpolated and already float; what is left here is the part that
    /// comes from the TYPE and the ARMY rather than from the tick — the scale, the colour, and
    /// the animation clip the stride is measured against.
    [[nodiscard]] rm::UnitInstance instanceFor(const rm::DrawUnit& unit,
                                               std::size_t batch, std::size_t drawnBatch,
                                               const rm::HeightField* field) const {
        rm::UnitInstance instance{};
        instance.position = unit.position;
        instance.rotationY = unit.rotationY;
        instance.rotationX = unit.rotationX;
        instance.rotationZ = unit.rotationZ;
        // The turret's scalars ride the snapshot like the hull's: the sim
        // owns the slew, this only projects it.
        instance.turretYaw = unit.turretYaw;
        instance.turretPitch = unit.turretPitch;
        instance.turretYaw2 = unit.turretYaw2;
        instance.turretPitch2 = unit.turretPitch2;

        const auto type = static_cast<std::size_t>(unit.type);
        instance.scale = type < typeScale.size() ? typeScale[type] : 1.0f;
        if (!batches[batch].groundMotion.vertices.empty()) {
            // Contact stays on the fine footprint across a LOD switch. Only read
            // wheel records when the drawn mesh has its own table.
            const auto& gear = batches[drawnBatch].groundMotion;
            rm::placeGroundVehicle(instance, batches[batch].groundMotion,
                                   gear.vertices.empty() ? 0.0f : unit.distanceTravelledElmos, field);
        }

        // The army's colour. `kNoArmy` and an out-of-range owner both get the first palette
        // entry, which is what a decorative crowd should look like — the alternative, treating
        // an unowned unit as army zero's, is the bug `kNoArmy = -1` exists to prevent, and it
        // is prevented in the SIM rather than here.
        // Indexed from the PALETTE rather than read off the army (§7 P6.3): a colour is how an
        // army is drawn and not a fact about one, so it lives with the renderer's other
        // presentation and the sim no longer carries it. Same answer, one include fewer in the
        // sim — which is the whole of P6.3's assertion.
        const int owner = unit.armyIndex;
        instance.teamColour =
            owner >= 0 && static_cast<std::size_t>(owner) < armies.size()
                ? rm::teamColour(static_cast<std::size_t>(owner))
                : rm::kTeamColours[0];

        // Both LODs use the type's primary stride. Interpolate distance before
        // converting it to cycles, so stopping or crossing a loop never rewinds.
        if (batch < batches.size()) {
            instance.animationPhase = batches[batch].walkPhase(
                unit.distanceTravelledElmos,
                unit.speedPerTick * static_cast<float>(gAppTickRate.ticksPerSecond()));
        }

        return instance;
    }

    /// Aims one drawn builder's authored bone subtrees and returns them to rest after work.
    /// Presentation only: writes per-instance shader input, never the store.
    void applyBuilderArm(rm::UnitInstance& instance, const rm::DrawUnit& unit,
                         std::size_t batch, float dtSeconds) {
        const rm::UnitIndex slot = unit.id.index;
        const auto siteIt = builderTarget.find(slot);
        const auto shownIt = builderShownAim.find(slot);
        if (siteIt == builderTarget.end() && shownIt == builderShownAim.end()) {
            return;  // not building, not returning from a build: the common case
        }

        if (batch >= batches.size() || !batches[batch].builderAim.exists()) {
            builderShownAim.erase(slot);
            return;
        }
        const rm::BuilderAimRig& rig = batches[batch].builderAim;

        rm::BuilderAimAngles goal;
        bool atWork = false;
        if (siteIt != builderTarget.end()) {
            const std::array<float, 3> worldTarget{{siteIt->second[0],
                                                    unit.position[1] + siteIt->second[2],
                                                    siteIt->second[1]}};
            const rm::InstancePlacement placement{
                .position = instance.position,
                .rotationX = instance.rotationX,
                .rotationY = instance.rotationY,
                .rotationZ = instance.rotationZ,
                .scale = instance.scale,
            };
            goal = rm::builderAimAt(rig, rm::builderTargetInModel(worldTarget, placement));
            atWork = true;
        }

        rm::BuilderAimAngles shown =
            shownIt != builderShownAim.end() ? shownIt->second : rm::BuilderAimAngles{};
        shown = rm::stepBuilderAim(shown, goal, rig, dtSeconds);
        if (!atWork && shown.yaw == 0.0f && shown.pitch == 0.0f) {
            builderShownAim.erase(slot);
            return;
        }
        builderShownAim[slot] = shown;
        instance.builderYaw = shown.yaw;
        instance.builderPitch = shown.pitch;
    }

    /// The turret pose used to live here, slewed presentation-side per frame — a
    /// second integrator that could disagree with the sim about where the barrel
    /// pointed and therefore where a shot left from. The sim slews
    /// `MoveState::turretYaw`/`turretPitch` now; `instanceFor` projects them like
    /// every other angle, and the shader reads its own instance fields.
    /// applyBuilderArm keeps its map: the build arm is still presentation-only.

    /// Copies the drawn recoil slide onto the instance. The amounts live in
    /// `recoilShown`, kicked and decayed in advanceMatch — gather only reads,
    /// the way the turret applier only reads its own map after slewing it.
    void applyRecoil(rm::UnitInstance& instance, const rm::DrawUnit& unit,
                     std::size_t batch) {
        if (batch >= batches.size() || batches[batch].recoilFlags.empty()) {
            return;
        }
        const auto shownIt = recoilShown.find(unit.id.index);
        if (shownIt != recoilShown.end()) {
            instance.recoil = shownIt->second.rack;
            instance.recoilTelescope = shownIt->second.telescope;
        }
    }
    /// The unit behind a drawn instance, or nothing when the pair names nothing drawn.
    [[nodiscard]] std::optional<rm::sim::UnitId> unitDrawnAt(std::size_t batch,
                                                             std::size_t index) const {
        if (batch >= drawSlotOf.size() || index >= drawSlotOf[batch].size()) {
            return std::nullopt;
        }
        return store.idAt(drawSlotOf[batch][index]);
    }

    /// Who owns the unit in a slot, or kNoArmy.
    [[nodiscard]] int armyOf(rm::UnitIndex slot) const noexcept {
        const std::span<const rm::sim::MoveState> motion = store.motion();
        if (slot >= motion.size()) {
            return rm::sim::kNoArmy;
        }
        return motion[slot].armyIndex;
    }

    /// Where a live unit is being drawn, or nothing when it is dead or undrawable.
    ///
    /// The bridge between a handle, which is how the sim and the UI name a unit, and a
    /// (batch, index) pair, which is the only thing the renderer can outline.
    [[nodiscard]] std::optional<rm::SelectionEntry> drawnAt(rm::sim::UnitId id) const {
        if (!store.alive(id) || id.index >= drawIndexOf.size()) {
            return std::nullopt;
        }
        const rm::SelectionEntry& where = drawIndexOf[id.index];
        if (where.batch >= drawScratch.size()
            || where.instance >= drawScratch[where.batch].size()) {
            return std::nullopt;
        }
        return where;
    }

};

// The passability grids a scene needs, one per distinct pair of limits.
//
// Keyed on the LIMITS rather than on the unit type, because the grid depends on
class PassabilitySet {
public:
    /// `terrainTypes` is the scene's mutable type grid (`C-289`), or null for
    /// a map with none — the pointer, not a span, because `SetTerrainTypeRect`
    /// and tarmac stamps mutate it at runtime and `version()` is what tells
    /// the memoised grids their answer went stale.
    PassabilitySet(const rm::HeightField& field, bool hasWater, float waterLevel,
                   const rm::sim::TerrainTypeGrid* terrainTypes = nullptr)
        : field_{&field}, hasWater_{hasWater}, waterLevel_{waterLevel},
          terrainTypes_{terrainTypes},
          terrainVersion_{terrainTypes != nullptr ? terrainTypes->version() : 0} {}

    [[nodiscard]] bool matches(const rm::HeightField& field, bool hasWater, float waterLevel,
                               const rm::sim::TerrainTypeGrid* terrainTypes = nullptr) const noexcept {
        return field_==&field && hasWater_==hasWater && waterLevel_==waterLevel
               && terrainTypes_ == terrainTypes
               && (terrainTypes_ == nullptr || terrainTypes_->version() == terrainVersion_);
    }

    [[nodiscard]] const rm::sim::PassabilityGrid& gridFor(float slopeDegrees, float depthElmos) {
        // A terrain-type write (`C-289`) changes which squares the blocking
        // LUT refuses, so every cached ground grid is stale the moment the
        // version moves. Surface-water grids are untouched — they never read
        // the type grid.
        if (terrainTypes_ != nullptr && terrainTypes_->version() != terrainVersion_) {
            grids_.clear();
            terrainVersion_ = terrainTypes_->version();
        }
        const auto key = std::make_pair(slopeDegrees, depthElmos);
        const auto existing = grids_.find(key);
        if (existing != grids_.end()) {
            return existing->second;
        }

        rm::sim::PassabilityGrid grid =
            rm::sim::buildPassability(*field_, waterLevel_, slopeDegrees, depthElmos,
                                      terrainTypes_ != nullptr ? terrainTypes_->types()
                                                               : std::span<const std::uint8_t>{});
        std::printf("passability: %d x %d cells of %.0f elmos, %zu%% walkable"
                    " (maxslope %.0f deg, maxwaterdepth %.0f)\n",
                    grid.cellsX, grid.cellsZ,
                    static_cast<double>(rm::sim::fxToFloat(grid.elmosPerCell)),
                    grid.divisor.empty()
                        ? 0u
                        : 100u * static_cast<std::size_t>(std::count_if(
                                                                     grid.divisor.begin(),
                                                                     grid.divisor.end(),
                                                                     [](std::uint8_t d) {
                                                                         return d != 0;
                                                                     }))
                              / grid.divisor.size(),
                    static_cast<double>(slopeDegrees), static_cast<double>(depthElmos));

        return grids_.emplace(key, std::move(grid)).first->second;
    }

    /// The one grid a registered type routes on. Air receives an empty grid because its command
    /// path flies directly; unsupported movement classes receive the same grid and are refused.
    [[nodiscard]] const rm::sim::PassabilityGrid& gridFor(const UnitScene& scene,
                                                           std::size_t type) {
        if (type >= scene.moveDefForType.size()) {
            return empty_;
        }
        return gridFor(scene.moveDefForType[type]);
    }

    /// Unregistered AI construction candidates use the same movement-domain cache.
    [[nodiscard]] const rm::sim::PassabilityGrid& gridFor(const rm::data::MoveDef& move) {
        if (move.usesSurfaceWaterGrid) {
            if (!hasWater_) {
                return empty_;
            }
            // One grid per DRAFT: a hull's keel rides `Physics.Elevation` below the
            // waterline, so a destroyer and a hovercraft answer different questions on
            // the same sea. Memoised on the depth — the corpus keeps the distinct
            // drafts to a handful.
            return waterAtDepth(move.minWaterDepthElmos);
        }
        if (!move.usesGroundGrid) {
            return empty_;
        }
        return gridFor(move.maxSlopeDegrees, move.maxWaterDepthElmos);
    }

    /// The grid a type routes on while SUBMERGED — the `Sub` layer's own
    /// admission (C-205), which reads the footprint's `MinWaterDepth` rather
    /// than the surfaced hull's `Elevation` draft. Falls back to the ordinary
    /// grid for anything that never dives, so a caller can ask unconditionally
    /// and only `SurfacingSub` types answer differently.
    [[nodiscard]] const rm::sim::PassabilityGrid& gridForSubmerged(const UnitScene& scene,
                                                                    std::size_t type) {
        if (type >= scene.moveDefForType.size()) {
            return empty_;
        }
        const rm::data::MoveDef& move = scene.moveDefForType[type];
        if (!move.submerges || !hasWater_) {
            return gridFor(scene, type);
        }
        return waterAtDepth(move.submergedMinWaterDepthElmos);
    }

    /// The terrain domain a new unit or structure must occupy.
    ///
    /// Mobile land and sea products use their own movement domain. Immobile land structures
    /// retain the builder-grid simplification documented by `sitePlaceable`; naval factories
    /// are the exception that forced this distinction and carry a surface-water MoveDef.
    [[nodiscard]] const rm::sim::PassabilityGrid& gridForBuild(const UnitScene& scene,
                                                                std::size_t targetType,
                                                                std::size_t builderType) {
        if (targetType < scene.moveDefForType.size()) {
            const rm::data::MoveDef& target = scene.moveDefForType[targetType];
            if (target.usesGroundGrid || target.usesSurfaceWaterGrid) {
                return gridFor(scene, targetType);
            }
        }
        return gridFor(scene, builderType);
    }

private:
    /// The memoised "navigable water at depth D" grid — the shared answer for
    /// a hull's draft AND a sub's submerged minimum, because the question is
    /// the same one: how much water must stand over the seabed.
    [[nodiscard]] const rm::sim::PassabilityGrid& waterAtDepth(float minDepthElmos) {
        auto [entry, fresh] =
            surfaceWater_.try_emplace(minDepthElmos, rm::sim::PassabilityGrid{});
        if (fresh) {
            entry->second = rm::sim::buildSurfaceWaterPassability(*field_, waterLevel_,
                                                                  minDepthElmos);
            std::printf("passability: %d x %d cells of %.0f elmos, %zu%% navigable water"
                        " (draft %.0f elmos)\n",
                        entry->second.cellsX, entry->second.cellsZ,
                        static_cast<double>(rm::sim::fxToFloat(entry->second.elmosPerCell)),
                        entry->second.divisor.empty()
                            ? 0u
                            : 100u * static_cast<std::size_t>(std::count_if(
                                            entry->second.divisor.begin(),
                                            entry->second.divisor.end(),
                                            [](std::uint8_t d) { return d != 0; }))
                                  / entry->second.divisor.size(),
                        static_cast<double>(minDepthElmos));
        }
        return entry->second;
    }

    const rm::HeightField* field_;
    bool hasWater_;
    float waterLevel_;
    /// The scene's mutable terrain-type grid (C-288/C-289), or null on every
    /// map family without one. A pointer — the scene outlives the set, and
    /// `terrainVersion_` is the last version the cached grids were built on.
    const rm::sim::TerrainTypeGrid* terrainTypes_ = nullptr;
    std::uint64_t terrainVersion_ = 0;
    std::map<std::pair<float, float>, rm::sim::PassabilityGrid> grids_;
    std::map<float, rm::sim::PassabilityGrid> surfaceWater_;
    rm::sim::PassabilityGrid empty_;
};

/// The colour of the ring drawn on the ground under a selected unit.
///
/// The ONLY selection feedback. Milestone 13 also tinted the selected unit
/// white through its team-colour slot, which was free but misleading: in an RTS
/// a unit's own colours mean allegiance, and overwriting them to mean "selected"
/// makes a unit change sides for as long as it is in the set. A marker on the
/// ground says the same thing without lying about the unit (ADR-021).
///
/// One colour for every unit rather than the unit's own team colour: a
/// selection is "mine", and the question a ring answers is which units an order
/// will reach — not which army they belong to, which the model already says.
///
/// Bright green because it is the one hue no stratum, sea or sky in either
/// game's palette occupies at this saturation, and translucent so the ground it
/// marks still reads through it.
inline constexpr std::array<float, 4> kSelectionRingColour{{0.35f, 1.0f, 0.45f, 0.55f}};

/// How much wider than the unit's collision radius the ring is drawn.
///
/// A ring exactly on the radius touches the model's feet and reads as part of
/// it. A little outside reads as a marker on the ground, which is what it is.
inline constexpr float kSelectionRingMargin = 1.35f;

/// The range ring: the longest firing weapon's reach, drawn while a unit is selected.
///
/// QUIET BY DESIGN — a thin band at low alpha in the loss family's hue, because a range is a
/// threat radius and red is what threat already means here. Selection is green and range is
/// dim red, so the two rings around one unit cannot be confused; the alpha is low enough
/// that a crowd's overlapping ranges shade the ground rather than painting it.
inline constexpr std::array<float, 4> kRangeRingColour{{0.95f, 0.45f, 0.35f, 0.28f}};
inline constexpr float kRangeRingThicknessElmos = 1.2f;

/// Intel coverage rings: a selected sensor's radar, sonar, omni and jammer reach,
/// in sensor cyan. Cyan because coverage is information, not threat (red) or
/// selection (green) — three hues that must never meet on one unit.
inline constexpr std::array<float, 4> kIntelRingColour{{0.3f, 0.8f, 0.9f, 0.3f}};

/// A factory's rally line: where its products walk to on completion. White,
/// brighter than a queue line — a standing order, not a queued one.
inline constexpr std::array<float, 4> kRallyLineColour{{1.0f, 1.0f, 1.0f, 0.55f}};

/// The drawn order queue: the line quieter than its nodes, because the nodes are the
/// decisions and the line only connects them. In the order marker's own hue — a queue is
/// orders, and this is what orders already look like on this ground.
inline constexpr std::array<float, 4> kQueueLineColour{{0.55f, 0.95f, 0.75f, 0.30f}};
inline constexpr std::array<float, 4> kQueueNodeColour{{0.55f, 0.95f, 0.75f, 0.75f}};
inline constexpr float kQueueLineWidthElmos = 1.4f;
inline constexpr float kQueueNodeHalfElmos = 4.0f;

/// The colour of the marker where a move order was given.
///
/// Amber against the rings' green, and a cross rather than a plain ring, because
/// the two appear on the same ground within a second of each other — a right-click
/// follows a left-click — and one distinction would not be enough in the one place
/// the player is looking. Two, so it survives being small or being colour-blind.
inline constexpr std::array<float, 4> kOrderMarkerColour{{1.0f, 0.72f, 0.20f, 0.85f}};

/// The build ghost's ring, where a structure would be founded.
///
/// CYAN, which is neither the selection's green nor the order marker's amber — three cues can
/// share the same ground within a second (select a commander, arm a cell, hover a site) and a
/// ghost that borrowed either colour would read as one of them. It is also the interface's own
/// hue, which is what a thing that is not yet part of the world should look like.
inline constexpr std::array<float, 4> kBuildGhostColour{{0.35f, 0.85f, 1.0f, 0.70f}};

/// The same ring where the footprint will not fit.
///
/// RED AND MORE OPAQUE, because it is a refusal and a refusal should not be the subtler of two
/// states. The pair carries the answer without a label, and the difference survives being small
/// — red against cyan differs in brightness as well as hue, so it does not rely on colour
/// vision alone, which is the same reasoning the order marker's cross records.
inline constexpr std::array<float, 4> kBuildGhostBlockedColour{{1.0f, 0.30f, 0.25f, 0.85f}};

/// One queue segment's pair of colours: the line that connects two orders and the
/// node that IS the order. The node always outshouts its line — same hue, more alpha.
struct QueueRouteColours {
    std::array<float, 4> line;
    std::array<float, 4> node;
};

/// The colour of one queued order's segment, by kind.
///
/// ONE COLOUR PER ORDER FAMILY, because a drawn queue is read back as "what did I
/// tell it to do" — with a single hue every chain looks like the same order repeated,
/// and a shift-queued attack hiding among moves is exactly the order a player wants
/// to spot. The hues extend the interface's existing vocabulary rather than inventing
/// a new one:
///
/// - MOVE and the kindless engine orders keep the queue's own green — "go here".
/// - ATTACK, OVERCHARGE and CAPTURE wear the hostile red — they end with something
///   on the ground being taken.
/// - ATTACK-MOVE sits between them in the order marker's amber: a move that fights.
/// - PATROL is yellow — a loop, distinct from every one-shot destination.
/// - BUILD borrows the ghost's cyan: the node is where a structure will stand.
/// - ASSIST, GUARD and REPAIR share a watchful blue — one unit attending another.
/// - RECLAIM is sand — taken, but for parts, which is not the attack's red.
[[nodiscard]] constexpr QueueRouteColours queueRouteColours(
    rm::sim::CommandKind kind) noexcept {
    constexpr std::array<float, 4> attack{{1.00f, 0.35f, 0.28f, 0.30f}};
    constexpr std::array<float, 4> attackNode{{1.00f, 0.35f, 0.28f, 0.75f}};
    constexpr std::array<float, 4> attackMove{{1.00f, 0.72f, 0.20f, 0.30f}};
    constexpr std::array<float, 4> attackMoveNode{{1.00f, 0.72f, 0.20f, 0.75f}};
    constexpr std::array<float, 4> patrol{{1.00f, 0.95f, 0.25f, 0.30f}};
    constexpr std::array<float, 4> patrolNode{{1.00f, 0.95f, 0.25f, 0.75f}};
    constexpr std::array<float, 4> assist{{0.45f, 0.70f, 1.00f, 0.30f}};
    constexpr std::array<float, 4> assistNode{{0.45f, 0.70f, 1.00f, 0.75f}};
    constexpr std::array<float, 4> reclaim{{0.75f, 0.60f, 0.35f, 0.30f}};
    constexpr std::array<float, 4> reclaimNode{{0.75f, 0.60f, 0.35f, 0.75f}};
    constexpr QueueRouteColours build{
        .line = {{kBuildGhostColour[0], kBuildGhostColour[1], kBuildGhostColour[2],
                  0.30f}},
        .node = kBuildGhostColour};
    switch (kind) {
        case rm::sim::CommandKind::Attack:
        case rm::sim::CommandKind::Overcharge:
        case rm::sim::CommandKind::Capture:
            return {.line = attack, .node = attackNode};
        case rm::sim::CommandKind::AttackMove:
            return {.line = attackMove, .node = attackMoveNode};
        case rm::sim::CommandKind::Patrol:
            return {.line = patrol, .node = patrolNode};
        case rm::sim::CommandKind::Build:
            return build;
        case rm::sim::CommandKind::Assist:
        case rm::sim::CommandKind::Guard:
        case rm::sim::CommandKind::Repair:
            return {.line = assist, .node = assistNode};
        case rm::sim::CommandKind::Reclaim:
        case rm::sim::CommandKind::ReclaimUnit:
            return {.line = reclaim, .node = reclaimNode};
        default:
            return {.line = kQueueLineColour, .node = kQueueNodeColour};
    }
}

// --- What the scene layer does ------------------------------------------------------------

void setAppTickRate(std::uint32_t ticksPerSecond);

/// Builds the roster from the whole blueprint corpus.
[[nodiscard]] rm::data::Roster buildRoster(const rm::vfs::Vfs& content);

/// A float world position as the fixed-point triple the geometry functions take.
[[nodiscard]] std::array<rm::sim::Fx, 3> fxPoint(const std::array<float, 3>& position);

[[nodiscard]] rm::sim::Transform transformAt(const std::array<float, 3>& position, float yaw);

/// Rebuilds the wreck decals from the features, if any have been added since the
/// last time. Retires impact marks older than retail's 300 s scorch floor
/// (`defaultexplosions.lua` C-290), derived through the tick rate, not a tick
/// literal. `now` defaults to 0 so existing callers project without ageing
/// anything out — every mark stamped at tick 0 or later then reads as fresh.
void refreshWreckDecals(UnitScene& scene, const HeightField& field, TickIndex now = 0);
/// Maps a shot's projectile id (`weapon.projectileId`, carried on the
/// `ProjectileImpact` event as `visualId`) to the per-weapon `OnImpact`
/// decal tag it lays (C-484): the four corpus scripts with their own decal
/// beside the base-class scorch — `AIFSonanceShell02` crater pair,
/// `CIFArtilleryProton01` scorch_011, `TIFNapalmCarpetBomb01` napalm scorch,
/// `CIFEMPFluxWarhead02` nuke scorch. Anything else is `BaseScorch`.
[[nodiscard]] UnitScene::ImpactMarkScript scriptTagForProjectile(std::string_view projectileId) noexcept;
/// The same mark and terrain projection are used by live fire and the impact gallery.
[[nodiscard]] UnitScene::ImpactMark makeImpactMark(float x, float z, float blastRadiusElmos,
                                                  TickIndex tick, UnitScene::ImpactMarkScript script);
void appendImpactDecals(std::vector<DecalVertex>& out, const HeightField& field,
                        const WeaponVisuals& visuals, std::span<const UnitScene::ImpactMark> marks);
/// Whether a per-weapon `OnImpact` decal also lays on a hull strike (C-484):
/// `AIFSonanceShell02` lays its crater pair unconditionally,
/// `SIFSuthanusArtilleryShell02` on anything but Shield/Water/UnitAir,
/// `TIFNapalmCarpetBomb01/02` on anything but Water,
/// `AIFFragmentationSensorShell03` unconditionally — so a ground-unit impact
/// still scorches beneath the victim. The Terrain/Prop-only writers (proton,
/// zhanasee, antimatter, small-yield, quark, Cybran proton, nuke controllers)
/// gate on their impact type and mark nothing on a hull. Presentation only.
[[nodiscard]] bool scriptTagMarksHull(UnitScene::ImpactMarkScript script) noexcept;
/// Records one non-lethal ground hit for the scorch projection, stamped with
/// the app tick so the projection can retire it at retail's scorch lifetime.
/// Drops the oldest sixty-four past the cap — amortised, so a bombardment
/// tick does no per-hit shifting. `blastRadiusElmos` sizes the scorch from
/// the shot (`defaultexplosions.lua` C-290); zero keeps the legacy 2.5-elmo
/// mark for a blast-less direct hit. `script` records a per-weapon `OnImpact`
/// decal (C-484) — drawn at its authored size, not the blast split.
void noteImpactMark(UnitScene& scene, float x, float z, float blastRadiusElmos = 0.0f,
                    TickIndex tick = 0,
                    UnitScene::ImpactMarkScript script = UnitScene::ImpactMarkScript::BaseScorch,
                    bool beamThread = false, float beamLifetimeSeconds = 100.0f);
/// Whether a collision-beam class lays scorch (C-290): retail forks
/// `ScorchThread` on a non-shield/water/air impact in 10 thread bodies across
/// `lua/sim/collisionbeams/*_collisionbeam.lua` (`QuantumBeamGenerator`, both
/// `MicrowaveLaser`, `PhasonLaser`, `UnstablePhasonLaser`, `UltraChromatic/02`,
/// `TDFHiro`, `OrbitalDeathLaser`, `ExperimentalPhasonLaser`, plus the
/// unexported `LightningSmallSurfaceCollisionBeam`). The rest — `Ginsu`,
/// `ParticleCannon`, `Zapper`, `DisruptorBeam`, the FX-only `TractorClaw` —
/// lay nothing. Unknown names scorch: an unrecognised class is a content gap,
/// not a proved opt-out. Presentation only, never hashed.
[[nodiscard]] bool beamClassScorches(std::string_view beamClass) noexcept;
/// A collision-beam class's `ScorchThread` `CreateSplat` lifetime, in seconds
/// (`lua/sim/collisionbeams/*_collisionbeam.lua` C-290, the 7th arg — the
/// `duration`): quantum 150, hiro 70, ultra pair 50, the rest 100.
/// Presentation only, never hashed.
[[nodiscard]] float beamClassLifetimeSeconds(std::string_view beamClass) noexcept;
/// A collision-beam class's `ScorchThread` `CreateSplat` LOD
/// (`lua/sim/collisionbeams/*_collisionbeam.lua` C-290, the 6th arg — the
/// `lodParam`): quantum/microwaves/phason 200, unstable phason and orbital
/// death laser 250, hiro 100, ultra pair 70, experimental phason and
/// lightning-surface 100. Presentation only, never hashed.
[[nodiscard]] int beamClassLod(std::string_view beamClass) noexcept;
/// Notes one beam strike's scorch (C-290 `ScorchThread` half): a beam is
/// hitscan — no projectile, no `ProjectileImpact` — so the `BeamFired` event
/// is the only record of where the strike landed. Retail's `OnImpact` forks
/// the thread on a non-shield/water/air impact; here the caller passes the
/// strike height and the water level and only a strike above water notes a
/// mark — the C-292 gate, with a waterless field (level 0, dry ground) never
/// refusing. The strike point is `event.at`;
/// beams carry no blast radius, so the mark is blast-less and rides the base
/// splat path. `beamClass` names the firing weapon's collision-beam class;
/// empty (or unknown) means unmapped, which scorches — see `beamClassScorches`.
/// Returns true when a mark was noted.
[[nodiscard]] bool noteBeamScorch(UnitScene& scene, const rm::sim::Event& event,
                                 float strikeHeightElmos, float waterLevelElmos,
                                 TickIndex tick = 0,
                                 std::string_view beamClass = {});

[[nodiscard]] rm::data::OpeningStep stepForRole(const rm::data::Opening& opening,
                                                rm::unitdef::Role role);
[[nodiscard]] rm::data::OpeningStep energyStep(const rm::data::Opening& o);
[[nodiscard]] rm::data::OpeningStep factoryStep(const rm::data::Opening& o);
[[nodiscard]] rm::data::OpeningStep extractorStep(const rm::data::Opening& o);

/// The blueprint path an opening step resolves to for one army, or empty.
[[nodiscard]] std::string blueprintFor(const UnitScene& scene, const rm::sim::Army& army,
                                       const rm::data::OpeningStep& step);

} // namespace rm::app
