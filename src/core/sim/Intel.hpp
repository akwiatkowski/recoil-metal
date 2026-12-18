#pragma once

#include "core/Types.hpp"
#include "core/sim/Fx.hpp"
#include "core/sim/UnitCatalog.hpp"
#include "core/sim/IdPool.hpp"
#include "core/sim/TickRate.hpp"
#include "core/sim/Events.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace rm::sim {

class Terrain;
class UnitStore;
class UnitCatalog;
struct Army;
struct Economy;

/// Retail's `INTEL_` enum, defined in `UnitStore.hpp` where the per-unit
/// (enabled, active) pairs live — forward-declared here so the queries below
/// can name it without dragging the store's includes into every intel reader.
enum class IntelType : std::uint8_t;

// What an alliance can see, and by what means (ADR-037).
//
// WHY THIS EXISTS. Nothing in this engine knew: `nearestTarget` picked from the whole unit
// store filtered by hostility and range, so every unit shot at things it could not possibly
// see, and the minimap said "no fog of war" in a comment because there was none to draw.
//
// THE TWO ENGINES DISAGREE ABOUT WHAT THE FEATURE IS, which is the fact that shaped this
// file. Recoil raycasts terrain for sight and radar (`LosMap.cpp:525`, an angle/horizon scan)
// and takes circles for everything else. Supreme Commander does not consider terrain at all:
// `effects/vision.fx:35` is `radius * vertex.xz + position.xy`, a flat disc with no height
// input and no heightmap sample anywhere in the file. So the SHAPE is a parameter here and
// the grid underneath it is common — see `VisionStyle`.
//
// THE STRUCTURE IS RECOIL'S AND THE IMPORTANT PART IS SMALLER THAN THE RAYCAST: a square
// holds a **reference count, not a flag** (`ILosType`, LosHandler.h:84-88). Withdrawal is
// most of what an intel system does — units move every tick — and with a flag one unit's
// sight cannot be taken back without re-deriving every other unit's. With a count, add and
// remove are +1 and -1 over the same squares and each unit's contribution is independent.
//
// PER ALLIANCE, not per army, because `Army.hpp` already named `AllianceIndex` as "who wins
// together, and later who shares vision". This is later.

/// The senses this engine models, and the order they are stored in.
///
/// FIVE. `UnitDef` carries a water vision radius, which Forged Alliance treats
/// as its own sense (`C-279`): the underwater LOS grid a submerged or seabed
/// unit's sight moves onto (`Unit.lua`'s `OnLayerChange` toggles `Vision` to
/// `WaterVision`), and the grid a submerged or seabed TARGET is identified
/// through. Seventy retail units declare `WaterVisionRadius`.
///
/// Recoil's other four types — air LOS, seismic, and the two jammers — are absent for
/// related reasons: air LOS needs a distinction between flying and grounded units that the
/// coverage query does not yet make, and a jammer needs the contact rules of ADR-037's
/// deferred half. FA's stealth FIELDS are absent for a third reason worth keeping separate:
/// they act on OTHER units, so they are a second kind of grid — "who is hidden here" rather
/// than "who can see here" — and every grid in this file answers the second question.
enum class IntelKind : std::uint8_t {
    Vision,

    /// The underwater counterpart of Vision (`C-279`): retail's water-vision
    /// grid (`+0x48`), which `Unit.lua`'s `OnLayerChange` swaps in for Vision
    /// when a unit goes under (`Unit.lua:1812`, `2108-2111`). A submerged or
    /// seabed emitter stamps THIS grid at its `WaterVisionRadius` instead of
    /// the vision grid, and a submerged or seabed TARGET is identified through
    /// it — sonar still detects without identifying.
    WaterVision,

    Radar,
    Sonar,

    /// Sees everything in its radius, cloaked and stealthed alike. 17 units declare a radius.
    ///
    /// A GRID OF ITS OWN rather than a flag on the vision grid, because it answers a
    /// different question at contact time: vision asks "is this square lit", omni asks "is
    /// this square lit by something nothing can hide from". Merging them would mean either
    /// stealth defeats omni or stealth defeats nothing.
    Omni,
};

inline constexpr std::size_t kIntelKindCount = 5;


/// The second kind of grid ADR-037's second pass named: "who is HIDDEN here", not "who can
/// see here". A stealth field acts on OTHER units — everything of its own alliance standing
/// inside it is absent from the named sense — so the grid is keyed by the FIELD OWNER'S
/// alliance and consulted about a unit's position, where every `IntelKind` grid is keyed by
/// the viewer's. Seven retail units declare each radius (the B4203 stealth generators);
/// CloakField appears zero times in retail and so has no entry here.
enum class HiddenKind : std::uint8_t {
    RadarField,
    SonarField,
};

inline constexpr std::size_t kHiddenKindCount = 2;

/// Whether terrain blocks sight, which is a question about which game this is.
enum class VisionStyle : std::uint8_t {
    /// Flat discs for everything, as `vision.fx` stamps them. You see over mountains.
    ForgedAlliance,

    /// Sight and radar are raycast against the ground; sonar stays a disc, as it is in
    /// `LosHandler.cpp:92`. Hills block, and high ground is worth taking.
    Recoil,
};

/// Elmos across one square at mip 0 — Recoil's `SQUARE_SIZE`, and the resolution its
/// heightmap is stated in. A grid's own square is this shifted left by its mip level, the
/// same `mipDiv = SQUARE_SIZE * (1 << mipLevel)` (`LosHandler.cpp:87`).
inline constexpr std::int32_t kElmosPerSquare = 8;

// One alliance's coverage of one sense: a reference count per square.
//
// SIZED IN SQUARES, NOT ELMOS, and every operation below works in square coordinates. That
// is Recoil's choice too and the reason is arithmetic rather than memory: a circle
// rasterised in integer squares is the same circle on every machine, whereas one rasterised
// against fixed-point elmos would depend on where the rounding fell.
class IntelGrid {
public:
    /// What `squareAt` answers for a position that is not on the map.
    ///
    /// Not the nearest square. Clamping would give a unit standing past the border sight
    /// inside it, and "off the map" is a real state during a spawn.
    static constexpr std::int32_t kNoSquare = -1;

    IntelGrid() = default;

    /// `mipLevel` coarsens the grid: 0 is one square per 8 elmos, 2 is one per 32.
    ///
    /// Recoil keeps sight and radar at different levels (`modInfo.losMipLevel` against
    /// `radarMipLevel`) because radar radii are an order larger — the widest in the retail
    /// corpus is 4800 elmos against the widest sight of 800 — and rasterising that at sight's
    /// resolution costs 36x the squares for a sense whose edge nobody can see.
    IntelGrid(Fx widthElmos, Fx depthElmos, int mipLevel);

    [[nodiscard]] int squaresX() const noexcept { return squaresX_; }
    [[nodiscard]] int squaresZ() const noexcept { return squaresZ_; }
    /// World elmos per square — `kElmosPerSquare << mipLevel`.
    [[nodiscard]] Fx squareElmos() const noexcept { return Fx::fromInt(squareElmos_); }

    /// The square under a world position, or `kNoSquare` off the map.
    [[nodiscard]] std::int32_t squareAt(Fx x, Fx z) const noexcept;

    /// +1 and -1 over every square of a coverage shape.
    ///
    /// The shape is a caller-owned list of square indices — `circleSquares` or
    /// `raycastSquares` fills one — rather than something this class computes, because the
    /// same grid serves both algorithms and because a caller that has to hold the shape
    /// anyway is a caller that can withdraw exactly what it added.
    void add(std::span<const std::int32_t> squares) noexcept;
    void remove(std::span<const std::int32_t> squares) noexcept;

    [[nodiscard]] bool covered(std::int32_t square) const noexcept {
        return square != kNoSquare && counts_[static_cast<std::size_t>(square)] != 0;
    }

    [[nodiscard]] bool covered(Fx x, Fx z) const noexcept { return covered(squareAt(x, z)); }

    /// Square count — the bound a restore validates saved squares against.
    [[nodiscard]] std::int32_t squareCount() const noexcept {
        return static_cast<std::int32_t>(counts_.size());
    }

    /// How many emitters count this square. For tests and for the hash; a caller asking
    /// "can I see this" wants `covered`.
    [[nodiscard]] std::uint16_t count(std::int32_t square) const noexcept {
        return square == kNoSquare ? 0 : counts_[static_cast<std::size_t>(square)];
    }

    /// The whole grid, in row-major square order. What `StateHash` feeds and what a fog
    /// renderer uploads.
    [[nodiscard]] std::span<const std::uint16_t> counts() const noexcept { return counts_; }

    /// Zeroes every count — the restore path's reset before emitters re-stamp.
    void clear() noexcept { std::ranges::fill(counts_, std::uint16_t{0}); }

private:
    int squaresX_ = 0;
    int squaresZ_ = 0;
    std::int32_t squareElmos_ = kElmosPerSquare;

    /// A REFERENCE COUNT, sized to hold every unit in a match standing on one square.
    /// `uint16` is 65,535 of them; the largest match this engine targets is thousands.
    std::vector<std::uint16_t> counts_;
};

/// The squares a flat disc of `radius` about (x, z) covers, appended to `squares`.
///
/// Forged Alliance's whole vision model, and Recoil's for the senses it does not raycast.
/// The rasteriser is Recoil's midpoint circle (`LosMap.cpp:74-103`) — integer arithmetic
/// only, and it emits each row exactly once, which matters because a duplicated row would
/// double every count in it. Clipped at the map edge rather than wrapped.
///
/// A radius under one square still covers the square the emitter stands on: 8 blueprints
/// state a sight radius that small, and a unit that cannot see its own feet is a worse
/// reading of the file than one that sees a single square.
void circleSquares(const IntelGrid& grid, Fx x, Fx z, Fx radius,
                   std::vector<std::int32_t>& squares);

/// The squares an emitter at `eyeHeight` can see over the ground, appended to `squares`.
///
/// Recoil's LOS, and the shape of it is simpler than its reputation: **start from the disc
/// and subtract what the ground hides.** Rays are cast outward from the centre; along each
/// one a running maximum angle rises as the ray climbs, and a square whose own angle falls
/// below that maximum is behind a crest and gets struck off.
///
/// Transcribed from `LosMap.cpp` — `CastLos` at 525, the angle definition at 654, the ray
/// construction at 181-309 — with four differences worth stating rather than hiding:
///
///   - **Heights are sampled, not mipped.** Recoil reads a pre-reduced heightmap at the
///     grid's own mip level; we sample the real terrain at each square's centre. Identical
///     at mip 0 and an approximation above it, in the direction of detail rather than away.
///   - **No angle table and no instance cache.** Both are Recoil making the same
///     computation cheap across thousands of units; ours runs on `SlowUpdate`'s cadence and
///     only for emitters that moved.
///   - **The eye height is not bucketed.** Recoil rounds it into buckets so two units at
///     similar heights can share one cached instance. We share nothing, so rounding the
///     input would lose accuracy and buy nothing.
///   - **Fixed point throughout**, where Recoil uses floats and a reciprocal-square-root
///     table. `fxSqrt` is exact on every machine and a `libm` call is not (`Fx.hpp`).
///
/// The units of the angle are mixed on purpose, exactly as the original's are: a height
/// difference in ELMOS over a distance in SQUARES. Every comparison happens within one
/// grid, so the scale cancels — but it does mean the sight bonus below is worth more on a
/// coarse grid than a fine one, which is Recoil's behaviour too.
void raycastSquares(const IntelGrid& grid, const Terrain& terrain, Fx x, Fx z, Fx radius,
                    Fx eyeHeight, std::vector<std::int32_t>& squares);

/// What `kind` covers under `style`: the dispatch ADR-037's setting comes down to.
///
/// Recoil raycasts sight and radar and leaves sonar a disc (`LosHandler.cpp:92`); Forged
/// Alliance stamps discs for all three. A null `terrain` is a scene with no ground to
/// consult — a `--units` crowd on procedural terrain — and falls back to the disc, which is
/// the honest answer rather than a raycast against a heightmap that is not there.
void intelSquares(const IntelGrid& grid, const Terrain* terrain, VisionStyle style,
                  IntelKind kind, Fx x, Fx z, Fx radius, Fx eyeHeight,
                  std::vector<std::int32_t>& squares);

/// Sight's grid resolution, and radar's — Recoil's `losMipLevel` and `radarMipLevel`
/// defaults (`ModInfo.cpp:117-119`), which are 1 and 2.
///
/// Radar is coarser because radar radii are an order larger: the widest in the retail
/// corpus is 4800 elmos against the widest sight of 800, and rasterising that at sight's
/// resolution would cost sixteen times the squares to place an edge nobody can see.
inline constexpr int kVisionMipLevel = 1;
inline constexpr int kRadarMipLevel = 2;

/// How long a unit's consumed ratio must hold before its intel comes back after an
/// energy brownout — retail's `Intel.ReactivateTime` default (`Unit.lua`'s
/// `IntelWatchThread`, `C-284`). The blueprint field is per unit and unread: no
/// shipped unit overrides the default anyway.
inline constexpr float kIntelReactivateSeconds = 10.0f;

/// C-276: a viewer's last known position persists until confirmation or
/// reference loss. Elapsed time alone reveals nothing about a hidden death.
struct RetainedRadarContact {
    UnitId unit;
    Fx x{};
    Fx z{};
    bool maybeDead = false;
    /// The sense that last confirmed this return (`C-279` sonar memory):
    /// a retained sonar return projects as Sonar, never as radar.
    bool sonar = false;
};

// The pass: every unit's coverage, kept up to date as the match moves.
//
// WHAT IT OWNS: one grid per alliance per sense, and one record per unit slot of what that
// unit last contributed. The record is the whole trick — a unit's sight is withdrawn by
// subtracting the exact squares it added, so nothing has to be re-derived from its
// neighbours and nothing drifts over a long match.
//
// WHEN A UNIT RE-STAMPS: when the SQUARE it stands on changes, or when it dies or spawns.
// Not every tick — a unit crossing a 16-elmo square at 27 elmos a second re-stamps about
// twice a second, and stamping every tick would do the same work ten times over. Recoil
// makes the same call (`CLosHandler::Update` processes a queue of units that moved) and
// the resolution of the answer is the grid's own square either way.
//
// AND NOT ON `SlowUpdate`'s CADENCE, which is what this file's plan item asked for. A
// staggered pass would leave a unit's sight up to a second stale — long enough for a scout
// to cross two squares — and the check that decides whether to re-stamp is one integer
// comparison per slot. The cost being paid is the stamping, and the stagger would not have
// saved any of it.
class Intel {
public:
    Intel() = default;

    /// Sizes the grids for a map and an alliance count. Idempotent, and clears everything:
    /// a reconfigure is a new match, not an adjustment to one in progress.
    void configure(std::size_t alliances, Fx widthElmos, Fx depthElmos, VisionStyle style);

    /// Whether anything has been configured. False is a scene with no intel at all — a
    /// `--units` crowd — and every query then answers "seen", which is what an engine with
    /// no fog of war did before this existed.
    [[nodiscard]] bool active() const noexcept { return !grids_.empty(); }

    [[nodiscard]] VisionStyle style() const noexcept { return style_; }

    /// Call before diplomacy moves an army. The last original viewer leaving
    /// retires its intel immediately, even if the slot is reused this tick.
    void armyLeavingAlliance(std::span<const Army> armies, std::size_t leaving);

    /// Brings every unit's contribution up to date. Call after movement and before
    /// anything reads visibility.
    ///
    /// `terrain` may be null, which forces discs — see `intelSquares`.
    ///
    /// `economies` is one `Economy` per army, indexed like `armies`, and may be empty —
    /// an intel pass with no economy behind it is always powered. When it is given, a
    /// unit whose own upkeep request went unfunded (an energy brownout) contributes
    /// nothing: it withdraws every sense and every stealth field until the ratio has
    /// held for `kIntelReactivateSeconds` (`C-284`, retail's `IntelWatchThread`). The
    /// span is last and defaulted because this pass predates the plumbing — every
    /// caller that has no economies keeps the behaviour it had.
    void update(const UnitStore& store, const UnitCatalog& catalog,
                std::span<const Army> armies, const Terrain* terrain,
                TickRate rate = TickRate{},
                std::span<const Economy> economies = {},
                EventQueue* events = nullptr);

    /// Whether `alliance` covers this position with this sense.
    ///
    /// TRUE WHEN INACTIVE. A caller that has not configured intel is a caller with no fog
    /// of war, and answering "no" there would blind every unit in every test and every
    /// scene that predates this file.
    [[nodiscard]] bool sees(int alliance, IntelKind kind, Fx x, Fx z) const noexcept;

    /// The grid itself, for the hash and for the fog renderer.
    [[nodiscard]] const IntelGrid& grid(int alliance, IntelKind kind) const noexcept;

    /// Whether `ownerAlliance`'s stealth field of this kind covers a position — asked about
    /// a UNIT'S OWN location at contact time, which is the direction these grids point.
    /// False when inactive: no intel means no fog, and no fog means nothing to hide in.
    [[nodiscard]] bool hiddenBy(int ownerAlliance, HiddenKind kind, Fx x, Fx z) const noexcept;

    /// The hidden-field grid, for the hash — the sense grids' sibling.
    [[nodiscard]] const IntelGrid& hiddenGrid(int alliance, HiddenKind kind) const noexcept;

    [[nodiscard]] std::size_t alliances() const noexcept { return grids_.size() / kIntelKindCount; }

    /// Retained radar knowledge for the state hash and contact projection.
    [[nodiscard]] std::span<const RetainedRadarContact> retainedRadarContacts(
        int alliance) const noexcept;

    /// Whether `alliance` has EVER seen this position — retail's explored map
    /// (`C-007`'s `CIntelXGrid`/`IsExplored`): a cell once lit by vision (or
    /// water vision) stays explored for the rest of the match, which is what
    /// lets fog-of-war render "seen before" terrain under the dark. Tracked at
    /// the vision grid's resolution.
    [[nodiscard]] bool explored(int alliance, Fx x, Fx z) const noexcept;

    /// The explored bitmap itself, row-major at the vision grid's square size —
    /// for the fog renderer and the save.
    [[nodiscard]] std::span<const std::uint8_t> exploredCells(int alliance) const noexcept;

    /// Retail's per-recon-DB fog-of-war flag (`C-284`, `reconDB+0xA8`,
    /// `ReconSetFogOfWar`/`ReconGetFogOfWar`): when OFF, `LOSNow` is granted
    /// unconditionally — the 'FogOfWar = none' lobby option's whole effect.
    /// On by default; per alliance, like the recon DB it gates.
    [[nodiscard]] bool fogOfWar(int alliance) const noexcept;
    void setFogOfWar(int alliance, bool enabled) noexcept;

    /// Whether this alliance has visually identified this exact unit generation. Retail's
    /// `RECON_LOSEver` lets a radar return participate in acquisition but withholds authored
    /// category priorities until this latch is set.
    [[nodiscard]] bool hasSeenEver(int alliance, UnitId unit) const noexcept;

    /// Per-slot identity latches for the state hash. A stored generation makes a retired slot
    /// harmless when its index is reused by a different unit.
    [[nodiscard]] std::span<const UnitId> seenEver(int alliance) const noexcept;

    /// Ticks of uninterrupted recovery each unit slot has banked toward re-enabling its
    /// intel after a brownout (`C-284`). An entry at or past the reactivate count is
    /// powered; exposed for the state hash, which is the only reader that needs the
    /// number itself.
    [[nodiscard]] std::span<const TickCount> intelRecovery() const noexcept {
        return intelRecovery_;
    }

    /// The unit generation each recovery count belongs to. A recycled slot
    /// starts powered rather than inheriting its predecessor's blackout, so
    /// the owner is live state exactly like the count — and rides the save
    /// (v37) while the hash below ignores it.
    [[nodiscard]] std::span<const UnitId> intelRecoveryUnits() const noexcept {
        return intelRecoveryUnit_;
    }

    /// The ACTIVE byte of `C-283`'s (enabled, active) pair — whether this
    /// unit's intel of `type` actually contributes this tick. Enabled AND
    /// powered AND alive: a jammer only actively jams while its enabled flag
    /// is set and its brownout recovery has filled (`C-284`), and a dead unit
    /// is active in nothing. For the grid-backed senses and fields the answer
    /// is the literal one — whether this slot stamped that grid this pass; for
    /// the self counter-intel types (Jammer, Cloak, the stealths) it is the
    /// flag state, since their contribution is a flag read at contact time.
    /// Types the sim does not model (CloakField, Spoof) are never active.
    [[nodiscard]] bool intelActive(const UnitStore& store, UnitIndex slot,
                                   IntelType type) const noexcept;

    /// One slot's stamp key in serializable form (SaveState v59): the square,
    /// alliance, disable mask, cheat and layer bits `update` compares before
    /// re-stamping. Carried so a restore re-adds the grids directly instead of
    /// owing a priming `update` — which would bank brownout recovery and age
    /// retained contacts past what the live match holds.
    struct SavedPlacement {
        std::int32_t square = IntelGrid::kNoSquare;
        std::int32_t alliance = 0;
        std::uint16_t intelMask = 0;
        bool intelCheat = false;
        bool underwater = false;
    };

    /// The authoritative recon history in serializable form (SaveState v37;
    /// the explored bitmap and fog flags join at v52, the stamp records at
    /// v59): retained contacts, the seen-ever latches, the brownout recovery
    /// counts, the per-alliance explored bitmaps and fog-of-war flags, and one
    /// stamp record per slot. The saved squares are the exact lists the grids
    /// held — restore re-adds them instead of re-stamping from positions, so
    /// the grids match without a priming pass. Empty `placements` means a
    /// pre-v59 save: grids stay clear and the next `update` re-stamps.
    struct Snapshot {
        /// The coverage rule the grids were stamped under (`C-552`, v60).
        /// False for a pre-v60 save, which carries no style byte — the
        /// restore then keeps the configured style (the C-426 re-stamp
        /// contract covers the grids).
        bool hasStyle = false;
        VisionStyle style = VisionStyle::ForgedAlliance;
        std::vector<std::vector<RetainedRadarContact>> retained;
        std::vector<std::vector<UnitId>> seenEver;
        std::vector<TickCount> intelRecovery;
        std::vector<UnitId> intelRecoveryUnit;
        /// Per-alliance explored bitmaps (`C-007`) — accumulated knowledge, so
        /// it rides the save rather than re-deriving from positions.
        std::vector<std::vector<std::uint8_t>> explored;
        /// Per-alliance fog-of-war flags (`C-284`). Empty means all-on, which
        /// is what a pre-v52 save decodes to.
        std::vector<std::uint8_t> fogOfWar;
        /// One stamp record per unit slot, in slot order. `placements[i]` is
        /// the change key `update` compared for slot `i`; `sense[i]` and
        /// `hidden[i]` are the exact square lists its stamp added.
        std::vector<SavedPlacement> placements;
        std::vector<std::array<std::vector<std::int32_t>, kIntelKindCount>> sense;
        std::vector<std::array<std::vector<std::int32_t>, kHiddenKindCount>> hidden;
    };
    /// Captures the recon history a save must carry, including each slot's
    /// stamp record (v59) so the restore re-adds the grids directly.
    [[nodiscard]] Snapshot snapshot() const {
        Snapshot out{.hasStyle = true,
                     .style = style_,
                     .retained = retainedRadarContacts_,
                     .seenEver = seenEver_,
                     .intelRecovery = intelRecovery_,
                     .intelRecoveryUnit = intelRecoveryUnit_,
                     .explored = explored_,
                     .fogOfWar = fogOfWar_};
        // `C-426`: the grids persist by reference — the snapshot records the
        // stamp key and the exact squares each slot added, so `restore` can
        // re-add them without re-deriving coverage from positions.
        out.placements.reserve(placements_.size());
        out.sense.reserve(emitters_.size());
        out.hidden.reserve(hiddenEmitters_.size());
        for (std::size_t slot = 0; slot < placements_.size(); ++slot) {
            const Placement& key = placements_[slot];
            out.placements.push_back({.square = key.square,
                                      .alliance = key.alliance,
                                      .intelMask = key.intelMask,
                                      .intelCheat = key.intelCheat,
                                      .underwater = key.underwater});
            std::array<std::vector<std::int32_t>, kIntelKindCount> stamped{};
            std::array<std::vector<std::int32_t>, kHiddenKindCount> stampedHidden{};
            if (slot < emitters_.size()) {
                for (std::size_t kind = 0; kind < kIntelKindCount; ++kind) {
                    stamped[kind] = emitters_[slot][kind].squares;
                }
            }
            if (slot < hiddenEmitters_.size()) {
                for (std::size_t kind = 0; kind < kHiddenKindCount; ++kind) {
                    stampedHidden[kind] = hiddenEmitters_[slot][kind].squares;
                }
            }
            out.sense.push_back(std::move(stamped));
            out.hidden.push_back(std::move(stampedHidden));
        }
        return out;
    }

    /// Restores the recon history. A v59 save carries each slot's stamp
    /// record, so the grids are re-added directly and the first hash compares
    /// live coverage, not empty grids — no priming `update` is owed. A
    /// pre-v59 save carries no stamp records: grids and placements stay empty
    /// until the next `update` re-stamps them (the C-426 contract).
    void restore(const Snapshot& state) {
        // v60: the save names the coverage rule the grids were stamped
        // under, so the restore adopts it rather than reading stamped
        // squares under the wrong rule. Pre-v60 saves carry no style —
        // the configured style (and the C-426 re-stamp) stands.
        if (state.hasStyle) {
            style_ = state.style;
        }
        // A split may have grown the saved layout beyond the starting teams.
        // Size from full map bitmaps, never an arbitrary saved placement ID.
        const bool hasExplored = active() && !state.explored.empty()
            && std::ranges::all_of(state.explored, [this](const auto& cells) {
                return cells.size() == explored_.front().size();
            });
        if (hasExplored && state.explored.size() != alliances()) {
            resizeAlliances(state.explored.size());
        }
        retainedRadarContacts_ = state.retained;
        retainedRadarContacts_.resize(alliances());
        seenEver_ = state.seenEver;
        seenEver_.resize(alliances());
        intelRecovery_ = state.intelRecovery;
        intelRecoveryUnit_ = state.intelRecoveryUnit;
        // Whatever this object stamped before the restore belongs to a
        // different match: clear the grids and the placement records first, so
        // the re-add below cannot double-count stale squares.
        for (IntelGrid& grid : grids_) {
            grid.clear();
        }
        for (IntelGrid& grid : hiddenGrids_) {
            grid.clear();
        }
        // The explored bitmaps and fog flags are accumulated state, not
        // derived: restore them when the save carried them (v52+), else reset
        // to a fresh match's — nothing explored, fog on everywhere.
        if (hasExplored) {
            explored_ = state.explored;
        } else {
            for (std::vector<std::uint8_t>& cells : explored_) {
                std::ranges::fill(cells, std::uint8_t{0});
            }
        }
        if (state.fogOfWar.size() == alliances()) {
            fogOfWar_ = state.fogOfWar;
        } else {
            std::ranges::fill(fogOfWar_, std::uint8_t{1});
        }
        placements_.clear();
        emitters_.clear();
        hiddenEmitters_.clear();
        originalViewers_.clear();
        // `C-282`: the restored match's listeners already saw these transitions —
        // the first `update` rebuilds `recon_` without emitting.
        for (auto& records : recon_) {
            records.clear();
        }
        reconPrimed_ = false;
        if (state.placements.empty()) {
            return;
        }
        // The v59 path: the saved squares are the exact lists the grids held,
        // so re-add them instead of re-stamping from positions. Records are
        // accepted only when every per-slot vector lines up (placements, sense
        // and hidden one entry per slot) and every square lands inside its own
        // grid — a mismatched or out-of-range record means a foreign save, and
        // the grids stay clear rather than carry a half-restored picture.
        if (state.placements.size() != state.sense.size()
            || state.placements.size() != state.hidden.size()) {
            return;
        }
        placements_.resize(state.placements.size());
        emitters_.resize(state.placements.size());
        hiddenEmitters_.resize(state.placements.size());
        for (std::size_t slot = 0; slot < state.placements.size(); ++slot) {
            const SavedPlacement& saved = state.placements[slot];
            Placement& placement = placements_[slot];
            placement.square = saved.square;
            placement.alliance = saved.alliance;
            placement.intelMask = saved.intelMask;
            placement.intelCheat = saved.intelCheat;
            placement.underwater = saved.underwater;
            if (placement.square == IntelGrid::kNoSquare) {
                continue;
            }
            if (placement.alliance < 0
                || static_cast<std::size_t>(placement.alliance) >= alliances()) {
                placement.square = IntelGrid::kNoSquare;
                continue;
            }
            for (std::size_t kind = 0; kind < kIntelKindCount; ++kind) {
                const std::vector<std::int32_t>& squares = state.sense[slot][kind];
                const IntelGrid& grid =
                    grids_[static_cast<std::size_t>(placement.alliance) * kIntelKindCount + kind];
                bool inside = true;
                for (const std::int32_t square : squares) {
                    if (square < 0 || square >= grid.squareCount()) {
                        inside = false;
                        break;
                    }
                }
                if (!inside) {
                    continue;
                }
                emitters_[slot][kind].squares = squares;
                grids_[static_cast<std::size_t>(placement.alliance) * kIntelKindCount + kind].add(squares);
            }
            for (std::size_t kind = 0; kind < kHiddenKindCount; ++kind) {
                const std::vector<std::int32_t>& squares = state.hidden[slot][kind];
                const IntelGrid& grid =
                    hiddenGrids_[static_cast<std::size_t>(placement.alliance) * kHiddenKindCount + kind];
                bool inside = true;
                for (const std::int32_t square : squares) {
                    if (square < 0 || square >= grid.squareCount()) {
                        inside = false;
                        break;
                    }
                }
                if (!inside) {
                    continue;
                }
                hiddenEmitters_[slot][kind].squares = squares;
                hiddenGrids_[static_cast<std::size_t>(placement.alliance) * kHiddenKindCount + kind].add(squares);
            }
        }
    }

private:
    /// What one unit last contributed, one entry per sense.
    struct Emitter {
        /// The squares added, so exactly those can be taken back.
        std::vector<std::int32_t> squares;
    };

    /// Per slot: which alliance it stamped for, which square it stood on, and whether it
    /// stamped at all. `kNoSquare` means "contributing nothing", which is both a fresh slot
    /// and a dead one.
    struct Placement {
        std::int32_t square = IntelGrid::kNoSquare;
        int alliance = 0;
        /// The unit's effective intel-disable mask at stamp time (`C-283`): an
        /// `EnableIntel`/`DisableIntel` write or a `RULEUTC_*` toggle changes
        /// what this slot emits without moving it, so the mask is part of the
        /// "did anything change" key alongside square and alliance.
        std::uint16_t intelMask = 0;
        /// Whether the stamp carried C-360's `IntelCheat` bonus (the owning army's
        /// `cheatEnabled` plus the unit's COMMAND category). Part of the change key
        /// like `intelMask`: a flag flip re-stamps rather than keeping the old radius.
        bool intelCheat = false;
        /// Whether the stamp ran underwater (`C-279`): a unit that dives or
        /// surfaces without crossing a square boundary still changes which
        /// grid its sight lands on, so the layer is part of the change key.
        bool underwater = false;
    };

    void resizeAlliances(std::size_t count);
    Fx widthElmos_{};
    Fx depthElmos_{};

    void withdraw(UnitIndex slot);
    void clearViewerHistory(std::size_t alliance);

    /// Previous intel pass's alliance per army, captured only on the first
    /// diplomacy change. Newcomers cannot keep the old viewer's history alive.
    std::vector<int> originalViewers_;


    /// Marks `squares` — indices into `grids_[alliance * kIntelKindCount +
    /// kind]` — explored on that alliance's vision-resolution bitmap
    /// (`C-007`). A coarser square covers a block of vision squares.
    void markExplored(int alliance, IntelKind kind,
                      std::span<const std::int32_t> squares) noexcept;
    /// `[alliance * kIntelKindCount + kind]`, so one vector holds them all and the index
    /// arithmetic is in one place.
    std::vector<IntelGrid> grids_;

    /// `[alliance * kHiddenKindCount + kind]` — the "hidden here" family, kept apart from
    /// `grids_` because the two are indexed by different parties (owner against viewer).
    std::vector<IntelGrid> hiddenGrids_;

    /// The explored map (`C-007`): `[alliance][vision-grid square]`, a byte
    /// that goes 1 the first time vision or water vision covers the cell and
    /// never goes back while that alliance exists.
    std::vector<std::vector<std::uint8_t>> explored_;

    /// Per-alliance fog-of-war flags (`C-284`, retail's `reconDB+0xA8`). 1 =
    /// fog on, the default; 0 = `LOSNow` granted unconditionally.
    std::vector<std::uint8_t> fogOfWar_;

    /// Last radar positions, per viewing alliance. These are authoritative recon knowledge:
    /// `contactsFor` emits an entry after its source is known dead as an uncertain blip.
    std::vector<std::vector<RetainedRadarContact>> retainedRadarContacts_;

    /// `[alliance][slot]` is the unit generation that alliance has seen visually. This is not
    /// presentation history: C-158 uses it to decide whether a current radar contact may match
    /// the weapon's target-priority categories.
    std::vector<std::vector<UnitId>> seenEver_;

    /// `C-282`: the per-alliance, per-slot recon bitfield last reported — the
    /// four `CIntel::Update` writes (Radar, Sonar, Omni, LOSNow) packed as bits
    /// 0-3, plus the unit generation they belong to. Diffed each `update` so
    /// every bit's edge emits one `IntelChanged` event and a 0→nonzero edge
    /// emits `DetectedBy` — the blip-created callback. Recomputed state like
    /// the grids: not saved, and `reconPrimed_` keeps a restore from
    /// re-announcing a picture the listener already had.
    struct ReconRecord {
        UnitId unit{};
        std::uint8_t bits = 0;
    };
    std::vector<std::vector<ReconRecord>> recon_;

    /// Whether `recon_` has ever been filled. False after `restore` — the first
    /// `update` after a load rebuilds the records WITHOUT emitting, because the
    /// restored match's listeners already saw those transitions. True after
    /// `configure`, where the first pass's detections are real blip births.
    bool reconPrimed_ = true;

    /// `[slot]` ticks of uninterrupted recovery toward re-enabling this unit's intel
    /// after an energy brownout (`C-284`). An entry at or past the reactivate count
    /// means powered — also the value a fresh or reconfigured entry starts at, so a
    /// unit that was never starved never waits. `intelRecoveryUnit_` is the generation
    /// the count belongs to; a recycled slot starts powered. Recomputed state like the
    /// grids: not saved, and the hash reads it through `intelRecovery`.
    std::vector<TickCount> intelRecovery_;
    std::vector<UnitId> intelRecoveryUnit_;
    /// The reactivate threshold `intelRecovery_` counts toward, captured from
    /// the last `update` call's tick rate — what `intelActive` compares
    /// against without needing the rate handed back in.
    TickCount intelReactivate_ = 0;
    std::vector<Placement> placements_;
    std::vector<std::array<Emitter, kIntelKindCount>> emitters_;
    std::vector<std::array<Emitter, kHiddenKindCount>> hiddenEmitters_;
    // FLAT DISCS UNLESS TOLD OTHERWISE. This engine reads Forged Alliance's content, and that
    // game's own sight is `radius * vertex.xz + position.xy` — a circle, with no heightmap
    // sample anywhere in `effects/vision.fx`. `configure` is what a real scene calls; this
    // default is what a scene that never configures itself gets, and it should agree.
    VisionStyle style_ = VisionStyle::ForgedAlliance;

    /// Scratch, reused across emitters so a stamp is not an allocation.
    std::vector<std::int32_t> scratch_;
};

/// How an alliance knows about a unit — and how much it knows.
enum class ContactKind : std::uint8_t {
    /// Seen. Position exact, identity known.
    Seen,

    /// A radar return. A position, and NOT an identity — the whole point of the distinction.
    Radar,

    /// A sonar return. Same terms as radar, different sense.
    Sonar,
};

/// What one alliance knows about one unit this tick.
struct Contact {
    /// Who it really is. **A caller must not show this for a blip.** It is here because a
    /// renderer needs to key a marker to something stable across ticks, and because the sim
    /// is the wrong layer to enforce a UI rule — but a blip that renders as a named unit
    /// with a health bar is the bug this type exists to make avoidable, not to cause.
    UnitId unit;

    /// Where the alliance believes it is. Exact for `Seen`; offset for a blip.
    Fx x{};
    Fx z{};

    ContactKind kind = ContactKind::Seen;

    /// A retained radar return whose source was destroyed after this alliance last confirmed it.
    bool maybeDead = false;

    /// A jammer fake the alliance has already unmasked (`C-278`'s `KnownFake`,
    /// `blip+0x20`): set when vision covers the fake's position — LOS sees
    /// nothing there — or the blip sits off the map. The blip still projects;
    /// the flag is what a UI or a target picker reads to distrust it.
    bool knownFake = false;

    [[nodiscard]] bool isBlip() const noexcept { return kind != ContactKind::Seen; }
};

/// Classifies one real unit with the same cloak, stealth-field, omni and free-intel rules used
/// by the contact list. Automatic targeting accepts `Seen`, `Radar`, and `Sonar`: an unidentified
/// radar or sonar return competes at the worst priority rank, aimed at its deterministic blip.
///
/// OMNI RESOLVES TO `Radar`, NOT `Seen` (`C-280`): it bypasses every counter-intel flag but
/// does not identify — an omni-only contact is a blip that never latches `seenEver`, exactly
/// the detection-without-identification retail's recon bits encode.
[[nodiscard]] std::optional<ContactKind> contactKindForUnit(
    int alliance, UnitIndex target, const UnitStore& store, const UnitCatalog& catalog,
    std::span<const Army> armies, const Intel& intel) noexcept;

/// How far a radar contact can be from the truth — Recoil's `defBaseRadarErrorSize`
/// (`LosHandler.h:322`), 96 elmos.
inline constexpr std::int32_t kRadarErrorElmos = 96;

/// How long a blip's error direction holds before it drifts to the next one.
///
/// IN SECONDS, and the first draft of this wrote 15 ticks — which is Recoil's
/// `UNIT_SLOWUPDATE_RATE`, a count of ITS frames at ITS 30 Hz. At our 10 Hz the same number
/// would mean 1.5 seconds, three times the wander it describes, and the comment beside it
/// claimed to have avoided exactly that. `check_no_tick_literals.sh` caught it, which is
/// the whole reason PLAN2 §5.1 asks for a script rather than for care.
inline constexpr Seconds kBlipDriftPeriod = Seconds{0.5f};

/// The deterministic position an alliance assigns to a live radar contact. This is separate
/// from contact projection so automatic projectile fire can use the same uncertainty without
/// turning a retained contact or a sonar return into an acquirable target.
[[nodiscard]] std::array<Fx, 2> radarBlipPosition(UnitId unit, Fx x, Fx z, TickIndex tick,
                                                   TickRate rate = TickRate{}) noexcept;

/// Everything `alliance` knows about right now, appended to `contacts` in slot order.
///
/// Own and allied units are always `Seen` at their true position. A hostile unit is `Seen`
/// where sight covers it, a blip where only radar or sonar does, and absent otherwise —
/// which is the difference between an intel system and a filter on the draw call.
///
/// THE BLIP ERROR IS DERIVED, NOT STORED. Recoil keeps a `posErrorVector` per unit, drifting
/// toward a fresh random direction every slow update (`Unit.cpp:577-601`). That needs a
/// synced RNG and a per-unit vector in the state hash; ours hashes the unit's identity and
/// the tick bucket into an angle and interpolates between consecutive buckets, which drifts
/// the same way, costs no state at all, and cannot desync because there is nothing to keep
/// in sync. The visible difference is that ours revisits the same wander given the same
/// unit and tick, which for a thing whose whole purpose is to be untrustworthy is not a
/// property anyone can exploit.
void contactsFor(int alliance, const UnitStore& store, const UnitCatalog& catalog,
                 std::span<const Army> armies,
                 const Intel& intel, TickIndex tick, std::vector<Contact>& contacts,
                 TickRate rate = TickRate{});

} // namespace rm::sim
