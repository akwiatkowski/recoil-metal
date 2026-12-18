#pragma once

// The tick's combat, as particles: a muzzle flash for every WeaponFired, an impact puff for
// every ProjectileImpact.
//
// EVENT-DRIVEN, which is what P6.3 asked for and the whole reason it is this small: the sim
// already says what happened and where, so an effect is a translation rather than a second
// simulation. The events are a per-tick notification (Events.hpp) — a consumer reads them
// during the tick or misses them — so the caller invokes this once per advanced tick, right
// where it advanced it.
//
// Pure over its inputs and tested without a renderer, like every other particle source: how
// many particles an event earns and what they carry is arithmetic; whether they LOOK like a
// shot landing is the screenshot's job.

#include "core/scene/Particles.hpp"
#include "core/scene/WeaponVisuals.hpp"
#include "core/sim/Events.hpp"

#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace rm {

struct CombatEffectBurst {
    std::uint32_t material = 0;
    std::array<float,3> position{};
    float age = 0;
    std::uint32_t seed = 1;
    float scale = 1;
    sim::UnitId owner{};
    std::string weapon;
    std::array<float,3> direction{};
    std::uint8_t muzzleIndex = 0;
    /// Beam strike emitters follow the victim, not the gun that owns their lifetime.
    sim::UnitId target{};
    bool started = false;
    int weaponIndex = -1;
};
/// A beam that is still being drawn. The firing event fixes its lifetime; the app moves
/// `from` to the shooter's muzzle and `to` to the target each tick, and every tick draws
/// one fresh strip between them. The strip's age keeps counting from the shot so a
/// scrolling beam texture runs continuously rather than restarting each tick.
struct CombatBeam {
    std::string weapon;          ///< UNIT:WeaponLabel, the visual definition key
    sim::UnitId owner{};
    sim::UnitId target{};
    std::array<float,3> from{};
    std::array<float,3> to{};
    float age = 0;               ///< seconds since the shot
    float remaining = 0;         ///< seconds still to draw
    int weaponIndex = -1;
    std::uint8_t muzzleIndex = 0;
};

/// A death still smoking: position, corpse size, and age. Ticks exhale one puff
/// each until the duration runs out, so a kill builds a column instead of a
/// single puff that was already gone. Capped — a hundred-kill battle keeps the
/// youngest sixteen columns and lets the oldest go.
struct DeathPlume {
    std::array<float,3> at{};
    float radius = 2.0f;
    float age = 0.0f;
};
inline constexpr float kPlumeDurationSeconds = 2.0f;
inline constexpr std::size_t kMaxPlumes = 16;

/// A render-only trigger. Charging is not a shot: it must never reach audio,
/// projectile creation or the simulation's event queue.
struct CombatCharge {
    sim::UnitId owner;
    std::string weapon;
    std::array<float, 3> position;
    std::array<float, 3> direction;
    std::uint8_t muzzleIndex;
    bool muzzle;
    bool rack;
    int weaponIndex = -1;
};

/// Ranges in the most recent tick's particle output. They expire before the next
/// compaction, so smoke already in flight never follows a later turret turn.
struct CombatAttachment {
    enum class Kind { Muzzle, Strike, Beam, BeamNodes, Exhaust, Contrail };
    Kind kind;
    std::size_t first;
    std::size_t count;
    sim::UnitId owner;
    sim::UnitId target;
    std::string weapon;
    std::uint8_t muzzleIndex;
    std::array<float,3> from;
    std::array<float,3> to{};
    int weaponIndex = -1;
};

struct CombatEffectState {
    std::vector<CombatEffectBurst> bursts;
    std::vector<CombatBeam> beams;
    std::vector<CombatAttachment> attachments;
    std::vector<DeathPlume> plumes;
    std::uint32_t seed = 1;
    /// The match supplies this tick's charge lists, including cold starts.
    /// A standalone shot preview has no clock and plays both lists on fire.
    std::optional<std::vector<CombatCharge>> charges;
};

/// What kind of muzzle a shot left, for the fallback flash. The authored
/// `FxMuzzleFlash` bundle already states its own flash and smoke — this classifies
/// only the shots that arrive with nothing, so a tank's shell, a howitzer's blast
/// and a missile's backblast do not share one generic glint.
enum class ShotClass : std::uint8_t {
    Shell,      ///< direct fire: a compact flash and a wisp of smoke off the barrel
    Artillery,  ///< the heavy gun: a bigger flash and a heavier rolling smoke
    Missile,    ///< a launch: little flash, a hot backblast that keeps rising
};

/// Appends the particles `events` earn: muzzle flashes and beams, impact smoke and
/// sparks, shield flashes, and death bursts scaled by the corpse's size. Kinds with
/// no visual (construction and the rest) earn nothing.
///
/// `unitRadius` answers a corpse's collision radius in elmos for UnitDestroyed; the
/// caller reads it from the dead slot, which outlives the unit. Absent, deaths fall
/// back to tank scale rather than skipping the burst — a silent death reads as a bug.
///
/// `shotClass` answers a WeaponFired's class for the fallback flash — the caller
/// resolves the event's `UNIT:LABEL` visual id back to its weapon. Absent, every
/// fallback shot reads as a shell: the flash still appears, just unparticular.
/// `terrainTypeAt` samples the current map's one-ogrid type under a ground
/// impact, so Projectile.lua's separate TerrainTypes.lua effects can join FxImpactLand.
/// `eye` is the camera position in world elmos. An emitter whose authored
/// `LODCutoff` does not reach the eye emits nothing — C-299's only
/// unimplemented LOD threshold, camera-side like mesh and sound. Null emits all.
/// `waterLevelElmos` is the map's water plane in world elmos. An emitter with
/// authored `OnlyEmitOnWater` emits nothing above it; one with `SnapToWaterline`
/// moves its origin down/up to it. Null (dry map, gallery) emits all, unsnapped.
void emitCombatEffects(std::vector<Particle>& into, std::span<const sim::Event> events,
                       const WeaponVisuals* visuals = nullptr,
                       CombatEffectState* state = nullptr, float seconds = 0.1f,
                       std::function<float(sim::UnitId)> unitRadius = {},
                       std::function<ShotClass(sim::UnitId, std::string_view)> shotClass = {},
                       std::function<std::uint8_t(sim::Fx, sim::Fx)> terrainTypeAt = {},
                       const std::array<float,3>* eye = nullptr,
                       const float* waterLevelElmos = nullptr);

} // namespace rm
