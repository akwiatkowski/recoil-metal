#pragma once

// Running a match: the scripted opponents, the tick the callers share, and the headless pre-run.
//
// EXTRACTED FROM `main.mm` FOR PLAN2.md §7 P7.5, and this is the layer §10's warning was really
// about — "the spawn logic, the extractor ordering, the passability cache keying — those encode
// decisions that took work". They are here, and they came across with their comments intact
// because the reasoning is not recoverable from the code.
//
// WHAT IS AND IS NOT HERE. `advanceMatch` is the CALLER's side of a tick: it paces the
// opponents, calls `sim::tickSkirmish`, and does the work the sim reports back — spawning what
// finished, marking what died, publishing the snapshot. The tick ORDER is not here; that is
// `core/sim/Skirmish.cpp`, and `tools/check_sim_boundary.sh` fails the build if this file ever
// starts calling the passes directly. That check is the reason this split is safe to make: the
// one thing that must not drift between two callers cannot.

#include "app/Cli.hpp"
#include "app/FafAi.hpp"
#include "app/MatrixReport.hpp"
#include "app/Opponent.hpp"
#include "app/SceneBuild.hpp"
#include "app/UnitScripts.hpp"

#include "core/map/ScenarioSave.hpp"
#include "core/scene/Particles.hpp"
#include "core/sim/BuildOrder.hpp"
#include "core/sim/Events.hpp"
#include "core/sim/PathService.hpp"
#include "core/sim/Skirmish.hpp"
#include "core/sim/SaveState.hpp"

#include <array>
#include <memory>
#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace rm::app {

/// What one army has ON THE MAP, gathered for the scripted opponent's decisions —
/// and for the economy, which recomputes income from this rather than accumulating
/// it, so a structure that dies takes its production with it.
struct Standing {
    bool commanderAlive = false;
    std::array<rm::sim::Fx, 3> commanderPosition{};
    float commanderBuildRate = 0.0f;

    /// WHICH commander, not just where it is (§7 P6.1). A build order is issued BY a unit, and
    /// the sim needs the builder's handle to check it can build, charge the right army and name
    /// the instigator in a `ConstructionStarted` event.
    rm::sim::UnitId commander{};

    std::size_t extractors = 0;
    std::size_t powerGenerators = 0;
    std::size_t factories = 0;
    std::array<rm::sim::Fx, 3> factoryPosition{};
    float factoryBuildRate = 0.0f;

    /// The factory that builds this army's units, for the same reason.
    rm::sim::UnitId factory{};

    std::vector<rm::sim::UnitId> tanks;
};

/// Orders every unit in the scene to a point, and runs the sim for a while.
///
/// `dust` collects the particles the march raised, so that a headless capture can
/// show a trail. Emitted DURING the ticks rather than at the end, which is the only
/// way to get one: dust marks where a unit has been, and a scene sampled after the
/// walk knows only where everything ended up.
/// One engineer on auto-expand, with the sites it has been refused so it does not ask for
/// them again every pass (`refused`) and the tick before which it is not retried.
/// A site an engineer is not offered again until `until`: the sim dropped an order there, or the
/// engineer came back idle without a construction to show for it. Expiring rather than permanent
/// because the pass cannot tell a wall of enemy tanks from a passing one, or a blocked footprint
/// from a player who interrupted the walk — after the grace period the site is simply tried again.
struct RefusedSite {
    std::array<rm::sim::Fx, 3> site{};
    rm::TickIndex until = 0;
};

struct AutoExpander {
    rm::sim::UnitId unit{};
    rm::TickIndex retryAt = 0;
    std::vector<RefusedSite> refused;
    /// The site of the last order handed out, so a refusal the sim only discovers at dispatch
    /// (the order is accepted, then dropped a beat later) is recognised: the engineer is idle
    /// again and nothing was ever built there.
    std::optional<std::array<rm::sim::Fx, 3>> lastSite;
};

// Everything one tick of a match is, from the CALLER's side.
//
// WHY THIS EXISTS. `rm::sim::tickSkirmish` owns the order the sim's own passes run in.
// This owns the order the caller's work runs in around them: the opponents decide before
// the tick, and afterwards come the two things the sim cannot do for itself — mark a
// wreck, and turn a finished construction into a unit on the map, which needs a model out
// of the VFS.
//
// It is ONE type used by both callers — the headless `--march`/`--play` pre-run and the
// windowed frame loop — because the alternative was two hand-rolled loops and they
// diverged. The windowed one ticked movement and collisions only, so a unit in the
// interactive game moved perfectly and never fired a shot, and the whole test suite stayed
// green because every rule was tested and the ASSEMBLY was not. Skirmish.cpp fixed that for
// the sim's passes; this fixes it for the caller's.
//
// What deliberately stays with each caller, because it is presentation rather than rules:
// PRINTING (the pre-run narrates the match, the frame loop draws it) and PARTICLE timing
// (the pre-run ages dust by the fixed tick, the frame loop by the frame it just drew).
// Neither changes what the match does.
//
// References rather than values, the same shape and for the same reason as
// `rm::sim::Match`: a runner is built at a call site from storage that outlives it.
struct MatchRunner {
    UnitScene& scene;
    const rm::HeightField& field;
    PassabilitySet& passability;
    const rm::vfs::Vfs& content;
    std::span<const rm::mapinfo::StartPosition> starts;
    std::span<const rm::scenario::Marker> markers;

    /// One opponent per army, behind the port (ADR-038); a human player's slot holds a
    /// `ScriptedOpponent` that is simply never asked to think.
    std::vector<std::unique_ptr<rm::ai::Opponent>> scripts;

    /// A recorded command log to play back instead of letting anything think — §1.3's
    /// "same log, same match". When set, the caller has emptied `scripts` and the spawn
    /// roll-off stands down too: every one of their orders is already IN the log, and a
    /// path that regenerated them would issue each twice. Points at storage the caller
    /// owns for the run.
    const rm::sim::CommandLog* replay = nullptr;

    /// The log's blueprint-path column, index-aligned with `replay`'s commands. A build's
    /// recorded type index was the ORIGINAL run's private numbering; the path is what this
    /// run resolves into its own catalog before applying.
    const std::vector<std::string>* replayPaths = nullptr;

    /// The FAF sandbox, when `--ai-faf` seats FAF opponents — one VM shared by all of them
    /// (FafAi's one-per-match rule), owned here because the opponents hold references into
    /// it and the runner is what outlives them. Null on the scripted path.
    std::unique_ptr<rm::ai::FafAi> fafSandbox;

    UnitScripts unitScripts;

    /// The engineers a player has put on AUTO-EXPAND (ADR-109): a standing order the app
    /// keeps, not the sim. Each pass of `runAutoExpansion` turns an idle flagged engineer into
    /// one ordinary logged Build order, so a replay of the command log reproduces the match
    /// without knowing the flag existed — the same shape as an armed rack command.
    std::vector<AutoExpander> autoExpanders;

    /// Built once and kept, because `over` has to survive between ticks — a match is
    /// decided on one tick and stays decided.
    rm::sim::Match match;

    /// The tick most recently advanced: the runner knows its own time, so a key
    /// handler with the runner but no frame scope can still stamp an order.
    rm::TickIndex tick = 0;

    /// Match-owned path work persists across ticks. Requests accepted on one beat become
    /// eligible only after that beat, so this cannot be a dispatch-local temporary.
    rm::sim::PathService pathService;

    /// The grid each unit TYPE routes on, indexed by `UnitTypeIndex`, for the sim's own
    /// advancing of queued orders (§7 P4.1).
    ///
    /// KEPT HERE rather than in the scene because it is a cache of pointers into
    /// `PassabilitySet`, which is the runner's. Refilled at the top of every tick: the catalog
    /// grows when a construction finishes and introduces a type nothing had spawned yet, and a
    /// table built once at the start would have a hole exactly where the new unit is.
    std::vector<const rm::sim::PassabilityGrid*> gridForType;

    /// The SECOND-layer table, parallel to `gridForType`: where a type routes
    /// while `MoveState::submerged` (C-205's `Sub` admission — only
    /// `SurfacingSub` entries differ from the surfaced table, and only they
    /// may hold a grid built for a shallower depth). Refilled in the same
    /// pass, for the same catalog-growth reason.
    std::vector<const rm::sim::PassabilityGrid*> gridForTypeSubmerged;

    /// Running totals, for the callers that report them at the end.
    std::size_t shotsFired = 0;
    std::size_t completedBuilds = 0;

    /// Units destroyed, accumulated from the tick's death reports.
    ///
    /// NOT counted by scanning the store at the end, which is what this used to do and what
    /// the flat store quietly broke: a corpse's slot is reused by the next spawn, so a scan
    /// for "slots whose health is zero" undercounts every death whose slot got recycled. The
    /// golden match reported 21 that way against 24 scorch marks — and the marks were right,
    /// because they are accumulated from the same reports as this. A total that only ever
    /// goes up cannot be undone by storage reusing a slot.
    std::size_t unitsDestroyed = 0;

    /// Offline matrix ledgers: every finished build and every death, with type and
    /// armies. Reporting-only — `app/MatrixReport.hpp` turns them into the end table
    /// and the JSON doc, and they never reach the sim, the hash, or the save.
    std::vector<MatrixBuilt> matrixBuilt;
    std::vector<MatrixKill> matrixKills;
    bool matchOver = false;
};

/// Advances the match by one fixed tick, and does the work the sim reports back.
///
/// `tickIndex` paces the opponents' decisions; `now` is passed through to them for their
/// own logging and reaches nothing in the sim, which counts in ticks and not in seconds.
/// `--print-events`: dump every event the sim raises, as it raises it.
///
/// §7 P6.1's stated manual check, and the cheapest possible consumer of the queue — which is the
/// point of it being the manual check. If this reads clearly, the seam is the right shape; if it
/// needs to reach back into the store to make sense of an event, the event is missing a field.
///
/// A file-scope flag rather than a parameter threaded through `advanceMatch`, for the same
/// reason `gAppTickRate` is one and with the same accounting: it is read once per tick in the
/// app, it changes nothing in the sim, and P7.5 moves this code out of `main.mm` entirely.
extern bool gPrintEvents;

/// `--ai-faf`: seat FAF opponents (app/FafOpponent.hpp) instead of the scripted ones, for
/// every non-player army. A file-scope flag for gPrintEvents' reasons, plus one of its own:
/// the seating happens inside `makeMatchRunner`, which both the headless pre-run and the
/// windowed loop call, and threading a parameter through both call chains would touch every
/// caller to carry one bit that changes no signature's meaning.
/// The match's mods, parsed from `--mods` (`C-268` mount points).
extern std::vector<rm::vfs::ActiveMod> gActiveMods;
extern bool gFafOpponents;
/// Explicit base template selected by --ai-personality, shared by all FAF armies.
extern std::string gFafBaseTemplate;
/// `--ai-personalities easy,turtle,...`: raw personality names in seat order, cycled over
/// more armies than names. Non-empty it overrides `gFafBaseTemplate` per seat; empty keeps
/// the single-template behaviour.
extern std::vector<std::string> gFafPersonalityNames;
/// `--mods dir,...`: parsed mod directories, applied to the FAF sandbox
/// at boot via `setActiveMods`. Empty keeps the match unmodded.

/// `--ai-log`: narrate the FAF opponents — every decision with the corpus builder that
/// fired it, and the corpus's own LOG/WARN lines (normally counted and discarded). The
/// analysis view of a match: `starts`/`completes` say what happened, this says why.
extern bool gFafLog;

// --- What the match layer does ------------------------------------------------------------

[[nodiscard]] bool issueMove(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                              rm::PlayerIndex player, rm::TickIndex tick, rm::sim::Fx toX,
                              rm::sim::Fx toZ, bool queued = false,
                              rm::sim::CommandKind kind = rm::sim::CommandKind::Move,
                              rm::sim::CommandPhase phase = rm::sim::CommandPhase::PreTick);
[[nodiscard]] bool issueMove(UnitScene& scene, rm::sim::UnitId unit, rm::PlayerIndex player,
                             rm::TickIndex tick, rm::sim::Fx toX, rm::sim::Fx toZ,
                             bool queued = false,
                             rm::sim::CommandKind kind = rm::sim::CommandKind::Move,
                             rm::sim::CommandPhase phase = rm::sim::CommandPhase::PreTick);

/// How wide a spread move loosens the group around its destination — each unit's
/// offset from the selection centroid, scaled by this. Three times the standing
/// spacing: an artillery shell or bomb run aimed at the click catches a fraction of
/// the group instead of the whole of it, while the formation still reads as the
/// group it was.
inline constexpr float kSpreadMoveFactor = 3.0f;

/// A move order fanned out per unit: each member of the selection keeps its bearing
/// from the group centroid but lands `kSpreadMoveFactor` times as far from the click
/// — the blob arrives loose instead of piled onto one point. Submitted as one
/// ordinary `Move` per unit, so the queue, routes and predicted times all stay those
/// of a move order. A single unit has nothing to spread from; it gets a plain move.
[[nodiscard]] bool issueSpreadMove(UnitScene& scene,
                                   std::span<const rm::sim::UnitId> units,
                                   rm::PlayerIndex player, rm::TickIndex tick,
                                   rm::sim::Fx toX, rm::sim::Fx toZ,
                                   bool queued = false);

/// issueMove's sibling for a TARGETED attack: the handle turns the order into a pursuit —
/// the unit follows the target's real position, holds at its own longest weapon's reach,
/// and the order completes when the target dies. toX/toZ are where the target is right now.
[[nodiscard]] bool issueAttack(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                rm::PlayerIndex player, rm::TickIndex tick,
                                rm::sim::UnitId target, rm::sim::Fx toX, rm::sim::Fx toZ,
                                bool queued = false);

/// issueAttack with the commander's manual weapon: walk into ITS range, wait for the
/// energy, fire once, done. Refused for a unit with no manual weapon.
[[nodiscard]] bool issueOvercharge(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                    rm::PlayerIndex player, rm::TickIndex tick,
                                    rm::sim::UnitId target, rm::sim::Fx toX, rm::sim::Fx toZ,
                                    bool queued = false);

/// issueOvercharge's silo sibling: one counted missile leaves the tube — at `target` when
/// it names a unit, at (toX, toZ) as ground zero otherwise. Refused for a unit carrying no
/// counted manual weapon, and an empty silo HOLDS the order rather than refusing it.
[[nodiscard]] bool issueMissileLaunch(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                      rm::PlayerIndex player, rm::TickIndex tick,
                                      rm::sim::UnitId target, rm::sim::Fx toX, rm::sim::Fx toZ,
                                      bool queued = false);

/// Cycle the construction-priority tier (Normal → High → Low) on the producers in
/// `units`; combat units in the selection are refused by intake, like every other
/// producer-only command. Authoritative and immediate — never queued.
[[nodiscard]] bool cycleBuildPriority(UnitScene& scene,
                                      std::span<const rm::sim::UnitId> units,
                                      rm::PlayerIndex player, rm::TickIndex tick);

/// Cycle the retreat-at-HP threshold (Off → Low → Medium → High) on the mobile units in
/// `units`; buildings are refused by intake, as is any unit the player does not drive.
/// Authoritative and immediate — never queued.
[[nodiscard]] bool cycleRetreatThreshold(UnitScene& scene,
                                         std::span<const rm::sim::UnitId> units,
                                         rm::PlayerIndex player, rm::TickIndex tick);

/// Cycle the target focus (Default → Snipe → AirOnly → EconomyOnly) on the armed
/// units in `units`; anything without an acquiring weapon is refused by intake.
/// Authoritative and immediate — never queued.
[[nodiscard]] bool cycleTargetFocus(UnitScene& scene,
                                    std::span<const rm::sim::UnitId> units,
                                    rm::PlayerIndex player, rm::TickIndex tick);

/// The guard order: a field builder lends BuildRate to the target's work; an immobile factory
/// mirrors compatible factory production. Refused unless both units are distinct compatible
/// builders in the same army, exactly as the sim refuses it.
[[nodiscard]] bool issueAssist(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                 rm::PlayerIndex player, rm::TickIndex tick,
                                 rm::sim::UnitId target, bool queued = false);

/// Escorts an allied unit, retaining the Guard order during temporary combat or engineering.
[[nodiscard]] bool issueGuard(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                               rm::PlayerIndex player, rm::TickIndex tick,
                               rm::sim::UnitId target, bool queued = false);

/// Boards a carrier: each unit walks to `target` and slings aboard when it has
/// room. Refused for units the class table cannot take, exactly as the sim
/// refuses them; the carrier itself lands at the pickup.
[[nodiscard]] bool issueLoadTransport(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                       rm::PlayerIndex player, rm::TickIndex tick,
                                       rm::sim::UnitId target, bool queued = false);

/// Cancel a particular production entry; dispatch rechecks factory ownership and entry identity.
[[nodiscard]] bool issueCancelFactoryBuild(UnitScene& scene, rm::sim::UnitId factory,
    rm::PlayerIndex player, rm::TickIndex tick, rm::CommandId commandId);

/// Restores a damaged allied target. The target's current position seeds the approach; the sim
/// validates builder capability and alliance, then the shared economy pass funds the healing.
[[nodiscard]] bool issueRepair(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                rm::PlayerIndex player, rm::TickIndex tick,
                                rm::sim::UnitId target, bool queued = false);

/// issueAttack's sibling for a wreck: the FEATURE handle rides in `target`, the builder
/// walks into reach and the harvest drains it (`core/sim/Reclaim.hpp`). Refused for a
/// non-builder and for a wreck with nothing in it, exactly as the sim refuses them.
/// Order `units` to reclaim the living unit `target` (`CommandKind::ReclaimUnit`).
[[nodiscard]] bool issueReclaimUnit(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                     rm::PlayerIndex player, rm::TickIndex tick,
                                     rm::sim::UnitId target, bool queued);

[[nodiscard]] bool issueReclaim(UnitScene& scene, std::span<const rm::sim::UnitId> units,
                                 rm::PlayerIndex player, rm::TickIndex tick,
                                 rm::sim::FeatureId wreck, bool queued = false);

[[nodiscard]] rm::PlayerIndex playerDriving(const UnitScene& scene, int army);

[[nodiscard]] Standing standingFor(const UnitScene& scene, int army);

[[nodiscard]] std::optional<std::array<rm::sim::Fx, 3>> nearestEnemyCommander(
    const UnitScene& scene, int army, const std::array<rm::sim::Fx, 3>& from);

/// Which deposit a map marker is, or `None` for every other marker kind.
[[nodiscard]] rm::unitdef::BuildRestriction depositKind(const rm::scenario::Marker& marker) noexcept;

/// AUTO-EXPAND'S CHOICE OF SITE (ADR-109): the free Mass or Hydrocarbon deposit nearest to
/// `from` on the army's OWN side of the map — a deposit nearer to a hostile army's start than to
/// this army's is the enemy's and is taken only when nothing else is free. Free means: no
/// unfinished construction, no living structure, no queued or still-staged Build order for it,
/// and nothing in `alsoClaimed` (sites handed out earlier in the same pass, or refused
/// to this engineer) within half an extractor footprint of it. Ties go to the earlier marker, so
/// the answer is replay-stable. Armies past the end of `starts` have no side and take the nearest.
[[nodiscard]] const rm::scenario::Marker* pickExpansionDeposit(
    const UnitScene& scene, std::span<const rm::scenario::Marker> markers,
    std::span<const rm::mapinfo::StartPosition> starts, int army,
    const std::array<rm::sim::Fx, 3>& from,
    std::span<const std::array<rm::sim::Fx, 3>> alsoClaimed = {});

/// Flips auto-expand for a set of builders: when every one of them is already flagged the
/// order is lifted from all of them, otherwise it is put on all of them. Returns the new
/// state. Non-builders and the dead are ignored.
bool toggleAutoExpand(MatchRunner& runner, std::span<const rm::sim::UnitId> builders);

/// Whether one unit is on auto-expand.
[[nodiscard]] bool autoExpanding(const MatchRunner& runner, rm::sim::UnitId unit) noexcept;

/// One pass of the standing order, run by `advanceMatch` before the sim ticks: every flagged
/// engineer with an EMPTY queue is ordered to build its faction's extractor or hydrocarbon
/// plant on the deposit `pickExpansionDeposit` chooses, through `issueBuild` like any player
/// order. A manual order simply takes precedence — the engineer resumes when idle again. A
/// refused site is remembered and not asked for again; an engineer with nothing to do is
/// looked at once a second. Returns how many orders were issued.

/// Captures the caller-owned standing orders for the save envelope (v64):
/// factory rally points by builder slot and auto-expand flags with their
/// retry/refusal state. The sim never reads these; the app restores them.
[[nodiscard]] rm::sim::SaveState::StandingOrders captureStandingOrders(
    const MatchRunner& runner);

/// Restores standing orders decoded from a save. Entries naming dead slots
/// or out-of-range slots are dropped — the units they belonged to are gone.
void restoreStandingOrders(MatchRunner& runner,
                           const rm::sim::SaveState::StandingOrders& orders);

/// Captures the scripted-opponent wave flags for the save envelope (v65):
/// one byte per runner script holding `attackLaunched` — the `launchesAttack`
/// once-only gate. Foreign implementations answer the same query through the
/// port and need no downcast; only the restore re-seats scripted state.
[[nodiscard]] std::vector<std::uint8_t> captureOpponentWaves(const MatchRunner& runner);

/// Restores wave flags decoded from a save. Short vectors leave the tail
/// unlaunched, long ones are truncated; only scripted opponents are re-seated.
void restoreOpponentWaves(MatchRunner& runner, std::span<const std::uint8_t> waves);

/// Captures the submitted-but-unapplied command input for the save envelope
/// (v67): the scene buffer's pending issues waiting for their tick/phase.
/// Empty when nothing is in flight; re-queued verbatim on restore — the
/// allocator counters already rode the unit snapshot past the IDs.
[[nodiscard]] std::vector<rm::sim::CommandIssue> capturePendingInput(
    const MatchRunner& runner);

/// Restores pending input decoded from a save. The caller restores the unit
/// store first, so the queued unit handles already name live slots.
void restorePendingInput(MatchRunner& runner,
                         std::vector<rm::sim::CommandIssue> pending);

/// Captures the player seat for the save envelope (v69): the `human` army
/// the roster is derived from (`SceneBuild.cpp:925`).
[[nodiscard]] int capturePlayerSeat(const MatchRunner& runner);

/// Restores the seat decoded from a save. Rebuilds the roster through
/// `onePlayerPerArmy`, so a stale or out-of-range seat resumes as observer.
void restorePlayerSeat(MatchRunner& runner, int seat);

/// One `ScriptedOpponent` per army, each told which army it plays. Declared
/// here so save/resume tests can re-seat opponents the harness silenced.
[[nodiscard]] std::vector<std::unique_ptr<rm::ai::Opponent>> makeScriptedOpponents(
    std::size_t armies);

[[nodiscard]] const rm::scenario::Marker* nearestFreeDeposit(
    const UnitScene& scene, std::span<const rm::scenario::Marker> markers,
    const std::array<rm::sim::Fx, 3>& from);

/// Drives every opponent through the port (ADR-038): each one observes, thinks, and hands
/// back decisions that this applies. Which implementation plays which army is settled at match
/// setup, so this loop never asks what kind of opponent it is holding.
void runOpponents(UnitScene& scene, const rm::vfs::Vfs& content, const rm::HeightField& field,
                   std::span<const rm::mapinfo::StartPosition> starts,
                    std::span<const rm::scenario::Marker> markers,
                    std::vector<std::unique_ptr<rm::ai::Opponent>>& scripts, float elapsedSeconds,
                    rm::TickIndex tickIndex,
                    const std::optional<rm::sim::PlayableRect>& playableRect = std::nullopt);

/// Applies one opponent's drained decisions to the scene, in order — the write
/// half of the port. Declared here so tests can drive the same path
/// `runOpponents` uses instead of re-implementing it.
void applyDecisions(UnitScene& scene, const rm::vfs::Vfs& content, const rm::sim::Army& army,
                    std::span<const rm::ai::Decision> decisions, float elapsedSeconds,
                    rm::TickIndex tickIndex);

[[nodiscard]] MatchRunner makeMatchRunner(UnitScene& scene, const rm::HeightField& field,
                                          PassabilitySet& passability,
                                            const rm::vfs::Vfs& content,
                                            std::span<const rm::mapinfo::StartPosition> starts,
                                            std::span<const rm::scenario::Marker> markers,
                                            std::optional<rm::sim::PlayableRect> playableRect =
                                                std::nullopt,
                                            const rm::scenario::ScenarioOptions& scenarioOptions =
                                                {});

void printEvents(const rm::sim::EventQueue& events, float now);

rm::sim::TickReport advanceMatch(MatchRunner& runner, int tickIndex, float now);

void march(UnitScene& scene, const rm::HeightField& field, PassabilitySet& passability,
           const MarchOptions& options, std::span<const rm::AmbientEmitter> ambient,
           std::vector<rm::Particle>& dust, const rm::vfs::Vfs& content,
           std::span<const rm::mapinfo::StartPosition> starts,
           std::span<const rm::scenario::Marker> markers,
           const rm::scenario::ScenarioOptions& scenarioOptions);

} // namespace rm::app
