#include "core/sim/Intel.hpp"
#include "core/sim/Enhancement.hpp"

#include "core/sim/Terrain.hpp"
#include "core/sim/Army.hpp"
#include "core/sim/Economy.hpp"
#include "core/sim/Movement.hpp"
#include "core/sim/Transform.hpp"
#include "core/sim/UnitCatalog.hpp"
#include "core/sim/UnitStore.hpp"

#include <algorithm>
#include <cassert>
#include <limits>
#include <utility>

namespace rm::sim {

/// `C-282`: the four `CIntel::Update` recon bits, packed — Radar, Sonar, Omni,
/// LOSNow. `contactKindForUnit` reads them as a precedence ladder; the intel
/// event diff reads them as four independent edges.
inline constexpr std::uint8_t kReconRadar = 1u << 0;
inline constexpr std::uint8_t kReconSonar = 1u << 1;
inline constexpr std::uint8_t kReconOmni = 1u << 2;
inline constexpr std::uint8_t kReconLos = 1u << 3;

/// The recon bitfield one unit presents to one alliance this tick — the same
/// gates `contactKindForUnit` applies, kept per-bit instead of collapsed into a
/// kind so the `C-282` diff can report each sense's edge separately.
[[nodiscard]] std::uint8_t reconBitsForUnit(int alliance, UnitIndex target,
                                            const UnitStore& store,
                                            const UnitCatalog& catalog,
                                            std::span<const Army> armies,
                                            const Intel& intel) noexcept;

/// `C-282`: one `IntelChanged` event per flipped bit, per army in the viewing
/// alliance — the sim-side record behind `OnIntelChange(blip, type, val)`.
void emitIntelDiff(EventQueue* events, UnitId unit, std::uint8_t before,
                   std::uint8_t after, int alliance, std::span<const Army> armies,
                   const UnitStore& store, UnitIndex slot);

namespace {

/// Added to every square's height before its angle is taken — Recoil's `LOS_BONUS_HEIGHT`
/// (`LosMap.cpp:16`), five elmos of slack that stops a unit being blinded by a ripple in
/// the ground it is standing on. Elmos, like the heights it is added to.
constexpr std::int32_t kSightBonusElmos = 5;

/// An angle so low nothing can fall below it. Recoil's -1e7 sentinel; here it is the
/// fixed-point type's floor, which cannot be reached by a real height over a real distance.
const Fx kNoAngle = Fx::fromRaw(std::numeric_limits<FxRaw>::min());

/// Calls `row(halfWidth, z)` once for each line of a filled disc of `radius` squares.
///
/// Recoil's `MidpointCircleAlgoPerLine` (`LosMap.cpp:74-103`), transcribed. Integer
/// arithmetic throughout — no square roots, no trigonometry, hence nothing that could
/// differ between two machines.
///
/// THE `x != y` GUARD IS LOad-BEARING, not a micro-optimisation: without it the diagonal
/// where the two octants meet emits its row twice, and every count in that row would be
/// double. `covered` would survive that (removal doubles too) and every reader of the
/// number would not.
template <typename Row>
void midpointCircleRows(std::int32_t radius, const Row& row) {
    std::int32_t x = radius;
    std::int32_t z = 0;
    std::int32_t decisionOver2 = 1 - x;

    while (x >= z) {
        row(x, z);
        if (z != 0) {
            row(x, -z);
        }

        if (decisionOver2 <= 0) {
            ++z;
            decisionOver2 += 2 * z + 1;
        } else {
            if (x != z) {
                row(z, x);
                if (x != 0) {
                    row(z, -x);
                }
            }
            ++z;
            --x;
            decisionOver2 += 2 * (z - x) + 1;
        }
    }
}

} // namespace

IntelGrid::IntelGrid(Fx widthElmos, Fx depthElmos, int mipLevel) {
    assert(mipLevel >= 0 && mipLevel < 16);
    squareElmos_ = kElmosPerSquare << mipLevel;

    // FLOOR, so a map that is not a whole number of squares across loses its last partial
    // one rather than gaining a square that is mostly off the map. At least one either way:
    // a grid with no squares would make every coverage query answer "off the map", which
    // reads as an intel system that is switched off rather than one that is misconfigured.
    squaresX_ = std::max(1, widthElmos.floorToInt() / squareElmos_);
    squaresZ_ = std::max(1, depthElmos.floorToInt() / squareElmos_);

    counts_.assign(static_cast<std::size_t>(squaresX_) * static_cast<std::size_t>(squaresZ_),
                   std::uint16_t{0});
}

std::int32_t IntelGrid::squareAt(Fx x, Fx z) const noexcept {
    // Negative coordinates are off the map, and the check has to come BEFORE the division:
    // `-1 / 8` is 0 in C++, so a unit one elmo past the western border would otherwise
    // land in column zero and see from inside the map.
    if (x < kFxZero || z < kFxZero) {
        return kNoSquare;
    }

    const std::int32_t sx = x.floorToInt() / squareElmos_;
    const std::int32_t sz = z.floorToInt() / squareElmos_;
    if (sx >= squaresX_ || sz >= squaresZ_) {
        return kNoSquare;
    }
    return sz * squaresX_ + sx;
}

void IntelGrid::add(std::span<const std::int32_t> squares) noexcept {
    for (const std::int32_t square : squares) {
        ++counts_[static_cast<std::size_t>(square)];
    }
}

void IntelGrid::remove(std::span<const std::int32_t> squares) noexcept {
    for (const std::int32_t square : squares) {
        // An assert rather than a clamp. A count that reaches zero with a withdrawal still
        // to come means some emitter removed a shape it never added — which is a bookkeeping
        // bug in the caller, and clamping it here would hide the cause and leave the grid
        // quietly wrong for the rest of the match.
        assert(counts_[static_cast<std::size_t>(square)] > 0);
        --counts_[static_cast<std::size_t>(square)];
    }
}

namespace {

/// One ray: the offsets it visits, nearest first, in the quarter turn x >= 0, z >= 0.
using Ray = std::vector<std::pair<std::int32_t, std::int32_t>>;

/// The offsets a zero-width line from the origin to (toX, toZ) passes through.
///
/// Recoil's `GetRay` (`LosMap.cpp:283`) with its float slope replaced by an integer
/// rounding division — `(a * step * 2 + span) / (2 * span)` is `round(a * step / span)` for
/// non-negative inputs, and unlike the float it cannot round differently on another
/// machine. The origin itself is not included; the caller always sees where it stands.
void buildRay(std::int32_t toX, std::int32_t toZ, Ray& ray) {
    ray.clear();
    const auto rounded = [](std::int32_t a, std::int32_t step, std::int32_t span) {
        return (a * step * 2 + span) / (2 * span);
    };

    if (toX > toZ) {
        for (std::int32_t x = 1; x <= toX; ++x) {
            ray.emplace_back(x, rounded(toZ, x, toX));
        }
    } else {
        for (std::int32_t z = 1; z <= toZ; ++z) {
            ray.emplace_back(rounded(toX, z, toZ), z);
        }
    }
}

/// Indexes an offset in [-radius, radius]^2 into a flat (2r+1)^2 scratch buffer.
[[nodiscard]] std::size_t offsetIndex(std::int32_t dx, std::int32_t dz,
                                      std::int32_t radius) noexcept {
    return static_cast<std::size_t>(dz + radius) * static_cast<std::size_t>(2 * radius + 1)
         + static_cast<std::size_t>(dx + radius);
}

/// One step of a ray: strikes the square off `visible` if the ground has risen in front
/// of it. Recoil's `CastLos` (`LosMap.cpp:525`), which is the whole occlusion rule.
void castStep(Fx& prevAngle, Fx& maxAngle, std::int32_t dx, std::int32_t dz,
              std::int32_t radius, std::span<const Fx> angles, std::span<char> visible) {
    const std::size_t index = offsetIndex(dx, dz, radius);
    const Fx angle = angles[index];

    // Below the horizon this ray has already climbed to: hidden.
    if (angle < maxAngle) {
        visible[index] = 0;
        return;
    }

    // The ray has just started to descend, so the square behind us was a crest. The
    // horizon rises to it, minus a slack that falls off with distance — near the emitter
    // the bonus is generous, far away it is nothing.
    if (angle < prevAngle) {
        const Fx distance = fxSqrt(Fx::fromInt(dx * dx + dz * dz));
        maxAngle = prevAngle - Fx::fromInt(kSightBonusElmos) / distance;
        if (angle < maxAngle) {
            visible[index] = 0;
            return;
        }
    }

    prevAngle = angle;
}

} // namespace

void raycastSquares(const IntelGrid& grid, const Terrain& terrain, Fx x, Fx z, Fx radius,
                    Fx eyeHeight, std::vector<std::int32_t>& squares) {
    squares.clear();

    const std::int32_t centre = grid.squareAt(x, z);
    if (centre == IntelGrid::kNoSquare) {
        return;
    }

    const std::int32_t squareElmos = grid.squareElmos().floorToInt();
    const std::int32_t radiusSquares = std::max(0, radius.floorToInt() / squareElmos);
    if (radiusSquares == 0) {
        squares.push_back(centre);
        return;
    }

    const std::int32_t squaresX = grid.squaresX();
    const std::int32_t squaresZ = grid.squaresZ();
    const std::int32_t centreX = centre % squaresX;
    const std::int32_t centreZ = centre / squaresX;
    const std::size_t span = static_cast<std::size_t>(2 * radiusSquares + 1);

    // START FROM THE DISC. Every square inside the radius is visible until a ray says
    // otherwise, which is exactly how `UnsafeLosAdd` sets `losRaySquares` before casting.
    std::vector<char> visible(span * span, char{0});
    std::vector<Fx> angles(span * span, kNoAngle);

    midpointCircleRows(radiusSquares, [&](std::int32_t halfWidth, std::int32_t rowZ) {
        for (std::int32_t dx = -halfWidth; dx <= halfWidth; ++dx) {
            const std::size_t index = offsetIndex(dx, rowZ, radiusSquares);
            visible[index] = 1;

            if (dx == 0 && rowZ == 0) {
                continue;
            }

            const std::int32_t column = centreX + dx;
            const std::int32_t row = centreZ + rowZ;
            if (column < 0 || column >= squaresX || row < 0 || row >= squaresZ) {
                visible[index] = 0;
                continue;
            }

            // The square's centre in world elmos, which is where its height is taken.
            const Fx worldX = Fx::fromInt(column * squareElmos + squareElmos / 2);
            const Fx worldZ = Fx::fromInt(row * squareElmos + squareElmos / 2);

            // GROUND BELOW SEA LEVEL COUNTS AS SEA LEVEL — `std::max(0.0f, ...)` at
            // `LosMap.cpp:653`. Otherwise a trench in front of a unit would raise the
            // horizon behind it, and sight would be blocked by a hole.
            const Fx ground = std::max(kFxZero, terrain.heightAt(worldX, worldZ));
            const Fx rise = ground - eyeHeight + Fx::fromInt(kSightBonusElmos);
            const Fx distance = fxSqrt(Fx::fromInt(dx * dx + rowZ * rowZ));
            angles[index] = rise / distance;
        }
    });

    // The rays. One to every square on the rim, plus one to any square inside the disc no
    // rim ray happened to pass through — zero-width lines miss squares, and Recoil's
    // `AddMissing` (`LosMap.cpp:232`) exists for exactly this. Ours is the same idea
    // arrived at by scanning rather than by their reverse walk from the 45-degree
    // bisector: simpler to read, and this runs per emitter rather than once per radius.
    std::vector<char> touched(span * span, char{0});
    std::vector<Ray> rays;
    Ray ray;

    const auto castRay = [&](std::int32_t toX, std::int32_t toZ) {
        buildRay(toX, toZ, ray);
        for (const auto& [dx, dz] : ray) {
            touched[offsetIndex(dx, dz, radiusSquares)] = 1;
        }
        rays.push_back(ray);
    };

    midpointCircleRows(radiusSquares, [&](std::int32_t halfWidth, std::int32_t rowZ) {
        if (rowZ < 0) {
            return;  // the quarter turn only; the other three are rotations of it
        }
        castRay(halfWidth, rowZ);
    });

    for (std::int32_t dz = 0; dz <= radiusSquares; ++dz) {
        for (std::int32_t dx = 0; dx <= radiusSquares; ++dx) {
            const std::size_t index = offsetIndex(dx, dz, radiusSquares);
            if (visible[index] != 0 && touched[index] == 0 && !(dx == 0 && dz == 0)) {
                castRay(dx, dz);
            }
        }
    }

    // Four rotations of the quarter, each with its own horizon — Recoil casts the same
    // four (`LosMap.cpp:674-677`).
    for (const Ray& line : rays) {
        Fx prevAngles[4] = {kNoAngle, kNoAngle, kNoAngle, kNoAngle};
        Fx maxAngles[4] = {kNoAngle, kNoAngle, kNoAngle, kNoAngle};

        for (const auto& [dx, dz] : line) {
            castStep(prevAngles[0], maxAngles[0], dx, dz, radiusSquares, angles, visible);
            castStep(prevAngles[1], maxAngles[1], -dx, -dz, radiusSquares, angles, visible);
            castStep(prevAngles[2], maxAngles[2], dz, -dx, radiusSquares, angles, visible);
            castStep(prevAngles[3], maxAngles[3], -dz, dx, radiusSquares, angles, visible);
        }
    }

    // Row-major, so the shape a caller holds is in one canonical order whatever the rays
    // did — which is what lets a test compare it against the disc directly.
    for (std::int32_t dz = -radiusSquares; dz <= radiusSquares; ++dz) {
        const std::int32_t row = centreZ + dz;
        if (row < 0 || row >= squaresZ) {
            continue;
        }
        for (std::int32_t dx = -radiusSquares; dx <= radiusSquares; ++dx) {
            const std::int32_t column = centreX + dx;
            if (column < 0 || column >= squaresX) {
                continue;
            }
            if (visible[offsetIndex(dx, dz, radiusSquares)] != 0) {
                squares.push_back(row * squaresX + column);
            }
        }
    }
}

void intelSquares(const IntelGrid& grid, const Terrain* terrain, VisionStyle style,
                  IntelKind kind, Fx x, Fx z, Fx radius, Fx eyeHeight,
                  std::vector<std::int32_t>& squares) {
    const bool raycast = style == VisionStyle::Recoil && terrain != nullptr
                      && (kind == IntelKind::Vision || kind == IntelKind::Radar);

    if (raycast) {
        raycastSquares(grid, *terrain, x, z, radius, eyeHeight, squares);
    } else {
        circleSquares(grid, x, z, radius, squares);
    }
}

void circleSquares(const IntelGrid& grid, Fx x, Fx z, Fx radius,
                   std::vector<std::int32_t>& squares) {
    squares.clear();

    const std::int32_t centre = grid.squareAt(x, z);
    if (centre == IntelGrid::kNoSquare) {
        return;
    }

    const std::int32_t squaresX = grid.squaresX();
    const std::int32_t squaresZ = grid.squaresZ();
    const std::int32_t centreX = centre % squaresX;
    const std::int32_t centreZ = centre / squaresX;

    // Elmos to squares, truncating — Recoil's `(unit->losRadius / SQUARE_SIZE) >> mipLevel`
    // (`LosHandler.cpp:139`). A radius that rounds to nothing still yields the one square
    // the emitter is standing on, which is what the loop below does at radius zero.
    const std::int32_t radiusSquares =
        std::max(0, radius.floorToInt() / grid.squareElmos().floorToInt());

    midpointCircleRows(radiusSquares, [&](std::int32_t halfWidth, std::int32_t rowZ) {
        const std::int32_t row = centreZ + rowZ;
        if (row < 0 || row >= squaresZ) {
            return;
        }
        // CLAMPED PER ROW, which is what stops a disc at the western border from
        // continuing into the eastern end of the row above it. The indices are one flat
        // array and nothing else would notice.
        const std::int32_t from = std::max(0, centreX - halfWidth);
        const std::int32_t to = std::min(squaresX - 1, centreX + halfWidth);
        for (std::int32_t column = from; column <= to; ++column) {
            squares.push_back(row * squaresX + column);
        }
    });
}



// --- The pass ---------------------------------------------------------------------

void Intel::configure(std::size_t alliances, Fx widthElmos, Fx depthElmos,
                      VisionStyle style) {
    style_ = style;
    grids_.clear();
    hiddenGrids_.clear();
    placements_.clear();
    emitters_.clear();
    hiddenEmitters_.clear();
    retainedRadarContacts_.clear();
    retainedRadarContacts_.resize(alliances);
    seenEver_.clear();
    seenEver_.resize(alliances);
    // Powered by default: a reconfigure is a new match, and a unit that has not yet
    // brown-out has a full recovery banked — see `update`.
    intelRecovery_.clear();
    intelRecoveryUnit_.clear();
    // `C-282`: a fresh match's first detections are real blip births — the first
    // `update` emits `DetectedBy`/`IntelChanged` for them.
    recon_.clear();
    recon_.resize(alliances);
    reconPrimed_ = true;

    // ONE GRID PER KIND PER ALLIANCE, IN `IntelKind` ORDER, because every index into this is
    // `alliance * kIntelKindCount + kind` and nothing bounds-checks it. Adding a kind without
    // adding a grid here reads and writes past the end of an alliance's block into the next
    // one's — which is exactly what happened when Omni arrived, and it showed up as an
    // alliance losing its VISION rather than as anything to do with omni.
    grids_.reserve(alliances * kIntelKindCount);
    for (std::size_t alliance = 0; alliance < alliances; ++alliance) {
        grids_.emplace_back(widthElmos, depthElmos, kVisionMipLevel);   // Vision
        // WATER VISION AT RADAR'S MIP (`C-279`): retail keeps it among the
        // scale-4 grids (`+0x48`), beside radar/sonar/omni — only fog and
        // vision run at scale 2 (`C-077`).
        grids_.emplace_back(widthElmos, depthElmos, kRadarMipLevel);    // WaterVision
        grids_.emplace_back(widthElmos, depthElmos, kRadarMipLevel);    // Radar
        grids_.emplace_back(widthElmos, depthElmos, kRadarMipLevel);    // Sonar
        // OMNI AT RADAR'S MIP. This used to be the vision mip, argued from precision: omni
        // radii are mostly small and an omni return carries an IDENTITY, so it looked like it
        // wanted sight's resolution rather than a blip's. Retail disagrees — omni is one of
        // its scale-4 grids, alongside radar, sonar, water vision and the counter-intel
        // family, with only fog at scale 2 (`C-077`).
        //
        // The argument was not wrong about what omni *is*; it was reasoning about a choice
        // the original had already made. Because radius-to-cells truncates, the finer grid put
        // our omni edge up to two world units outside retail's for any radius that is not a
        // multiple of four ogrids.
        grids_.emplace_back(widthElmos, depthElmos, kRadarMipLevel);    // Omni
    }
    assert(grids_.size() == alliances * kIntelKindCount);

    // The "hidden here" family, one per HiddenKind per alliance and in that order — the
    // same rule and the same reason as above. Radar's mip for both: a stealth field is a
    // radar-scaled thing, and its edge is as invisible as radar's own.
    hiddenGrids_.reserve(alliances * kHiddenKindCount);
    for (std::size_t alliance = 0; alliance < alliances; ++alliance) {
        hiddenGrids_.emplace_back(widthElmos, depthElmos, kRadarMipLevel);  // RadarField
        hiddenGrids_.emplace_back(widthElmos, depthElmos, kRadarMipLevel);  // SonarField
    }

    // The explored map (`C-007`): one byte per VISION-grid square per alliance.
    // Sized off the vision grid rather than recomputed, so the two can never
    // disagree about what a square index means.
    explored_.assign(alliances, {});
    fogOfWar_.assign(alliances, std::uint8_t{1});
    for (std::size_t alliance = 0; alliance < alliances; ++alliance) {
        const IntelGrid& vision = grids_[alliance * kIntelKindCount];
        explored_[alliance].assign(
            static_cast<std::size_t>(vision.squaresX())
                * static_cast<std::size_t>(vision.squaresZ()),
            std::uint8_t{0});
    }
    assert(hiddenGrids_.size() == alliances * kHiddenKindCount);
}

const IntelGrid& Intel::grid(int alliance, IntelKind kind) const noexcept {
    static const IntelGrid kEmpty{};
    const auto index = static_cast<std::size_t>(alliance) * kIntelKindCount
                     + static_cast<std::size_t>(kind);
    return index < grids_.size() ? grids_[index] : kEmpty;
}

const IntelGrid& Intel::hiddenGrid(int alliance, HiddenKind kind) const noexcept {
    static const IntelGrid kEmpty{};
    const auto index = static_cast<std::size_t>(alliance) * kHiddenKindCount
                     + static_cast<std::size_t>(kind);
    return index < hiddenGrids_.size() ? hiddenGrids_[index] : kEmpty;
}

bool Intel::hiddenBy(int ownerAlliance, HiddenKind kind, Fx x, Fx z) const noexcept {
    if (!active()) {
        return false;  // no intel means no fog, and no fog means nothing to hide in
    }
    if (ownerAlliance < 0 || static_cast<std::size_t>(ownerAlliance) >= alliances()) {
        return false;
    }
    return hiddenGrid(ownerAlliance, kind).covered(x, z);
}

bool Intel::sees(int alliance, IntelKind kind, Fx x, Fx z) const noexcept {
    if (!active()) {
        return true;
    }
    if (alliance < 0 || static_cast<std::size_t>(alliance) >= alliances()) {
        return false;
    }
    return grid(alliance, kind).covered(x, z);
}

bool Intel::explored(int alliance, Fx x, Fx z) const noexcept {
    if (!active() || alliance < 0
        || static_cast<std::size_t>(alliance) >= explored_.size()) {
        return false;
    }
    // The vision grid's square index IS the explored index — same resolution.
    const std::int32_t square = grid(alliance, IntelKind::Vision).squareAt(x, z);
    if (square == IntelGrid::kNoSquare) {
        return false;
    }
    return explored_[static_cast<std::size_t>(alliance)]
                    [static_cast<std::size_t>(square)]
           != 0;
}

std::span<const std::uint8_t> Intel::exploredCells(int alliance) const noexcept {
    if (alliance < 0 || static_cast<std::size_t>(alliance) >= explored_.size()) {
        return {};
    }
    return explored_[static_cast<std::size_t>(alliance)];
}

bool Intel::fogOfWar(int alliance) const noexcept {
    if (alliance < 0 || static_cast<std::size_t>(alliance) >= fogOfWar_.size()) {
        return true;  // an alliance that does not exist gets the default
    }
    return fogOfWar_[static_cast<std::size_t>(alliance)] != 0;
}

void Intel::setFogOfWar(int alliance, bool enabled) noexcept {
    if (alliance < 0 || static_cast<std::size_t>(alliance) >= fogOfWar_.size()) {
        return;
    }
    fogOfWar_[static_cast<std::size_t>(alliance)] = enabled ? 1 : 0;
}

std::span<const RetainedRadarContact> Intel::retainedRadarContacts(int alliance) const noexcept {
    static const std::vector<RetainedRadarContact> kEmpty;
    if (alliance < 0 || static_cast<std::size_t>(alliance) >= retainedRadarContacts_.size()) {
        return kEmpty;
    }
    return retainedRadarContacts_[static_cast<std::size_t>(alliance)];
}

bool Intel::hasSeenEver(int alliance, UnitId unit) const noexcept {
    const std::span<const UnitId> known = seenEver(alliance);
    return unit.index < known.size() && known[unit.index] == unit;
}

std::span<const UnitId> Intel::seenEver(int alliance) const noexcept {
    static const std::vector<UnitId> kEmpty;
    if (alliance < 0 || static_cast<std::size_t>(alliance) >= seenEver_.size()) {
        return kEmpty;
    }
    return seenEver_[static_cast<std::size_t>(alliance)];
}

bool Intel::intelActive(const UnitStore& store, UnitIndex slot,
                        IntelType type) const noexcept {
    // The ACTIVE byte of C-283's pair: enabled AND powered AND alive. A slot
    // that never stamped — dead, browned out, off the map, or simply not yet
    // updated — is active in nothing.
    if (!active() || slot >= placements_.size() || !store.slotAlive(slot)
        || store.intelDisabledAt(slot, type)) {
        return false;
    }
    switch (type) {
    case IntelType::Vision:
    case IntelType::WaterVision:
    case IntelType::Radar:
    case IntelType::Sonar:
    case IntelType::Omni:
        // A grid sense is active exactly when this slot stamped it this pass.
        return !emitters_[slot][static_cast<std::size_t>(
                                  type == IntelType::Vision      ? IntelKind::Vision
                              : type == IntelType::WaterVision ? IntelKind::WaterVision
                              : type == IntelType::Radar       ? IntelKind::Radar
                              : type == IntelType::Sonar       ? IntelKind::Sonar
                                                               : IntelKind::Omni)]
                    .squares.empty();
    case IntelType::RadarStealthField:
    case IntelType::SonarStealthField:
        return !hiddenEmitters_[slot][static_cast<std::size_t>(
                                        type == IntelType::RadarStealthField
                                            ? HiddenKind::RadarField
                                            : HiddenKind::SonarField)]
                    .squares.empty();
    case IntelType::Jammer:
    case IntelType::Cloak:
    case IntelType::RadarStealth:
    case IntelType::SonarStealth:
        // The self counter-intel types contribute as a flag read at contact
        // time, so their active byte is the flag state: enabled (checked
        // above) and powered — the brownout bank filled (`C-284`).
        return slot < intelRecovery_.size()
               && intelRecovery_[slot] >= intelReactivate_;
    case IntelType::None:
    case IntelType::CloakField:
    case IntelType::Spoof:
        break;  // unmodelled types are never active
    }
    return false;
}

void Intel::withdraw(UnitIndex slot) {
    Placement& placement = placements_[slot];
    if (placement.square == IntelGrid::kNoSquare) {
        return;
    }

    for (std::size_t kind = 0; kind < kIntelKindCount; ++kind) {
        std::vector<std::int32_t>& squares = emitters_[slot][kind].squares;
        if (squares.empty()) {
            continue;
        }
        const auto index = static_cast<std::size_t>(placement.alliance) * kIntelKindCount + kind;
        grids_[index].remove(squares);
        squares.clear();
    }
    for (std::size_t kind = 0; kind < kHiddenKindCount; ++kind) {
        std::vector<std::int32_t>& squares = hiddenEmitters_[slot][kind].squares;
        if (squares.empty()) {
            continue;
        }
        const auto index =
            static_cast<std::size_t>(placement.alliance) * kHiddenKindCount + kind;
        hiddenGrids_[index].remove(squares);
        squares.clear();
    }
    // `C-284`: a withdrawn unit must re-stamp on recovery — leaving `square`
    // set makes the change-key check above skip the re-stamp forever, so a
    // browned-out unit would never see again. `placement.alliance` is still
    // needed by the grid-index math inside this function, which is why only
    // the square resets.
    placement.square = IntelGrid::kNoSquare;
}

void Intel::markExplored(int alliance, IntelKind kind,
                         std::span<const std::int32_t> squares) noexcept {
    if (alliance < 0 || static_cast<std::size_t>(alliance) >= explored_.size()) {
        return;
    }
    const IntelGrid& source = grid(alliance, kind);
    const IntelGrid& vision = grid(alliance, IntelKind::Vision);
    std::vector<std::uint8_t>& cells = explored_[static_cast<std::size_t>(alliance)];
    const int srcElmos = source.squareElmos().floorToInt();
    const int visElmos = vision.squareElmos().floorToInt();
    for (const std::int32_t square : squares) {
        // The source square's world rect, mapped onto vision squares. For the
        // common case — water vision at radar mip onto vision mip — this is a
        // 2×2 block; written as a rect so a future kind at any mip still
        // lands right.
        const int sx = square % source.squaresX();
        const int sz = square / source.squaresX();
        const int x0 = (sx * srcElmos) / visElmos;
        const int x1 = std::min(vision.squaresX() - 1,
                                ((sx + 1) * srcElmos - 1) / visElmos);
        const int z0 = (sz * srcElmos) / visElmos;
        const int z1 = std::min(vision.squaresZ() - 1,
                                ((sz + 1) * srcElmos - 1) / visElmos);
        for (int z = z0; z <= z1; ++z) {
            for (int x = x0; x <= x1; ++x) {
                cells[static_cast<std::size_t>(z * vision.squaresX() + x)] = 1;
            }
        }
    }
}

void Intel::update(const UnitStore& store, const UnitCatalog& catalog,
                   std::span<const Army> armies, const Terrain* terrain, TickRate rate,
                   std::span<const Economy> economies, EventQueue* events) {
    if (!active()) {
        return;
    }

    // C-284's brownout, PER UNIT like retail's `IntelWatchThread`: the Lua thread reads
    // the unit's own `GetResourceConsumed` — the ratio its upkeep request was granted
    // at — and `consumedRatio` recovers exactly that from the bucket sums. A unit with
    // no upkeep asks for nothing, so its ratio is always 1 and its intel never browns
    // out; an intel unit under an energy stall goes dark immediately and stays dark
    // until the ratio has held for `kIntelReactivateSeconds`. A relapse restarts the
    // count. Recovery is tracked per slot keyed on the unit generation, so a recycled
    // slot starts powered rather than inheriting its predecessor's blackout.
    const TickCount reactivate = rate.ticks(Seconds{kIntelReactivateSeconds});
    intelReactivate_ = reactivate;
    const std::size_t slots = store.slotCount();
    placements_.resize(slots);
    emitters_.resize(slots);
    hiddenEmitters_.resize(slots);
    intelRecovery_.resize(slots, reactivate);
    intelRecoveryUnit_.resize(slots);

    const std::span<const Transform> transforms = store.transforms();
    const std::span<const MoveState> motion = store.motion();

    for (UnitIndex slot = 0; slot < slots; ++slot) {
        // A dead unit stops seeing. Recoil holds an instance for 1.5 seconds after death so
        // sight does not blink off on an explosion (`DelayedFreeInstance`); we withdraw at
        // once, because that delay only exists to make its instance CACHE worth having and
        // we have no cache. The visible difference is a wreck's last square of ground going
        // dark a second earlier.
        if (!store.slotAlive(slot)) {
            intelRecovery_[slot] = reactivate;
            intelRecoveryUnit_[slot] = {};
            withdraw(slot);
            continue;
        }

        const int army = motion[slot].armyIndex;
        if (army == kNoArmy || static_cast<std::size_t>(army) >= armies.size()) {
            intelRecovery_[slot] = reactivate;
            intelRecoveryUnit_[slot] = {};
            withdraw(slot);
            continue;
        }

        // The unit's own brownout state: a generation change in this slot resets the
        // count to powered, then this tick's granted ratio either banks a recovery tick
        // or zeroes it.
        const UnitId unit = store.idAt(slot);
        if (intelRecoveryUnit_[slot] != unit) {
            intelRecoveryUnit_[slot] = unit;
            intelRecovery_[slot] = reactivate;
        }
        const Mag upkeep = catalog.rates(store.typeAt(slot)).upkeepEnergyPerTick;
        const Fx ratio = static_cast<std::size_t>(army) < economies.size()
                             ? economies[static_cast<std::size_t>(army)]
                                   .consumedRatio(Resources{.energy = upkeep})
                             : kFxOne;
        TickCount& recovered = intelRecovery_[slot];
        recovered = ratio < kFxOne ? TickCount{0}
                                   : std::min<TickCount>(recovered + 1, reactivate);

        const int alliance = armies[static_cast<std::size_t>(army)].alliance;
        const Transform& at = transforms[slot];

        // A browned-out unit sees nothing and hides nothing (`C-284`): withdraw
        // whatever this slot stamped and leave it unstamped until the recovery count
        // fills — which is also what makes a unit that never moved lose its coverage.
        if (recovered < reactivate) {
            withdraw(slot);
            continue;
        }
        // The SQUARE decides, not the position. A unit crossing a 16-elmo square at 27
        // elmos a second re-stamps about twice a second; stamping on every position change
        // would do the same work ten times over for an answer the grid cannot express.
        //
        // Sight's grid is the finest of the three, so its square is the one that governs —
        // a move too small to change it cannot change radar's coarser one either.
        const std::int32_t square = grid(alliance, IntelKind::Vision).squareAt(at.x, at.z);
        Placement& placement = placements_[slot];
        const std::uint16_t intelMask = store.intelDisabledMaskAt(slot);

        // C-360's `IntelCheat` (`CheatBuffs.lua`: VisionRadius +10000, OmniRadius
        // +10000 — `aiutilities.lua:1771` applies it to COMMAND units only). The
        // bonus is part of the "did anything change" key alongside square and
        // script bits, so an army whose flag flips mid-match re-stamps rather
        // than keeping the radius it was stamped with.
        const unitdef::UnitDef* intelDef = catalog.def(store.typeAt(slot));
        const bool intelCheat =
            armies[static_cast<std::size_t>(army)].cheatEnabled
            && intelDef != nullptr && intelDef->hasCategory("COMMAND");
        // `C-279`'s layer toggle (`Unit.lua:1812`, `OnLayerChange` 2108-2111):
        // a submerged or seabed unit's sight moves off the vision grid onto
        // the water-vision one — retail disables `Vision` and enables
        // `WaterVision` on the layer change, which is the same thing said as
        // a routing decision. Part of the change key: a dive or surfacing
        // that crosses no square boundary still moves the stamp.
        const MoveState& emitterMotion = motion[slot];
        const bool underwater =
            (emitterMotion.submersible && emitterMotion.submerged)
            || emitterMotion.seabed;
        if (placement.square == square && placement.alliance == alliance
            && placement.intelMask == intelMask && placement.intelCheat == intelCheat
            && placement.underwater == underwater
            && square != IntelGrid::kNoSquare) {
            continue;
        }
        placement.intelCheat = intelCheat;
        placement.underwater = underwater;

        withdraw(slot);
        if (square == IntelGrid::kNoSquare) {
            continue;  // off the map: seeing nothing is right, and so is re-checking next tick
        }

        const UnitCatalog::IntelRadii radii = intelRadiiFor(store, catalog, slot);
        // Underwater the vision radius is silent and `WaterVisionRadius`
        // speaks; surfaced it is the other way around — the toggle above.
        Fx byKind[kIntelKindCount] = {underwater ? Fx{} : radii.vision,
                                      underwater ? radii.waterVision : Fx{},
                                      radii.radar, radii.sonar, radii.omni};
        if (intelCheat) {
            // `CheatBuffs.lua`'s IntelCheat, verbatim: Add 10000 to vision and
            // omni, Mult 1.0 — the AIx commander's map-wide sight.
            byKind[0] += Fx::fromInt(10000);
            byKind[4] += Fx::fromInt(10000);
        }

        // C-283's per-type enabled bytes (`0x00694B60`/`0x00694C56`): a type
        static constexpr IntelType kSenseType[kIntelKindCount] = {
            IntelType::Vision, IntelType::WaterVision, IntelType::Radar,
            IntelType::Sonar, IntelType::Omni};
        static constexpr IntelType kFieldType[kHiddenKindCount] = {
            IntelType::RadarStealthField, IntelType::SonarStealthField};

        for (std::size_t kind = 0; kind < kIntelKindCount; ++kind) {
            if (byKind[kind] <= kFxZero
                || (intelMask & intelTypeBit(kSenseType[kind])) != 0) {
                continue;
            }
            const auto index =
                static_cast<std::size_t>(alliance) * kIntelKindCount + kind;
            // THE EYE, not the feet. `at.y` is the ground the unit stands on; the sensor is on
            // top of it, and handing the raycast the transform meant a commander looked out
            // from ankle level and could not see over a rise its own head cleared.
            // `VisionStyle::ForgedAlliance` ignores the height entirely, as its own shader
            // does.
            intelSquares(grids_[index], terrain, style_, static_cast<IntelKind>(kind), at.x,
                         at.z, byKind[kind], at.y + radii.eyeHeight, scratch_);

            std::vector<std::int32_t>& squares = emitters_[slot][kind].squares;
            squares.assign(scratch_.begin(), scratch_.end());
            grids_[index].add(squares);

            // `C-007`'s explored map: a cell either vision kind lights stays
            // lit forever. The explored bitmap is at the VISION grid's
            // resolution, so a water-vision square (radar mip) maps back as a
            // block of vision squares — the same world cell, coarser
            // granularity.
            if (kind == static_cast<std::size_t>(IntelKind::Vision)
                || kind == static_cast<std::size_t>(IntelKind::WaterVision)) {
                markExplored(alliance, static_cast<IntelKind>(kind), squares);
            }
        }

        // The stealth FIELDS this unit projects, into the hidden family. Discs always: the
        // fields are a Forged Alliance mechanic and FA stamps discs for everything — a
        // raycast stealth shadow would be an invention, not a transcription.
        const Fx byHidden[kHiddenKindCount] = {radii.radarStealthField,
                                               radii.sonarStealthField};
        for (std::size_t kind = 0; kind < kHiddenKindCount; ++kind) {
            if (byHidden[kind] <= kFxZero
                || (intelMask & intelTypeBit(kFieldType[kind])) != 0) {
                continue;
            }
            const auto index =
                static_cast<std::size_t>(alliance) * kHiddenKindCount + kind;
            circleSquares(hiddenGrids_[index], at.x, at.z, byHidden[kind], scratch_);

            std::vector<std::int32_t>& squares = hiddenEmitters_[slot][kind].squares;
            squares.assign(scratch_.begin(), scratch_.end());
            hiddenGrids_[index].add(squares);
        }

        placement.square = square;
        placement.alliance = alliance;
        placement.intelMask = intelMask;
    }

    // C-158's `RECON_LOSEver` is per viewing alliance and full unit identity, not a property of
    // the current contact. Update it only after every emitter has stamped this tick, otherwise a
    // later vision source could lose to an earlier radar source by iteration order.
    for (int alliance = 0; alliance < static_cast<int>(alliances()); ++alliance) {
        std::vector<UnitId>& known = seenEver_[static_cast<std::size_t>(alliance)];
        known.resize(slots);
        std::vector<ReconRecord>& recon = recon_[static_cast<std::size_t>(alliance)];
        recon.resize(slots);
        // A merger can vacate an alliance number that a later split reuses.
        // No viewer remains to own its identification history or blips (C-276).
        if (std::ranges::none_of(armies, [alliance](const Army& army) {
                return army.alliance == alliance;
            })) {
            const auto index = static_cast<std::size_t>(alliance);
            retainedRadarContacts_[index].clear();
            std::ranges::fill(known, UnitId{});
            std::ranges::fill(recon, ReconRecord{});
            std::ranges::fill(explored_[index], std::uint8_t{0});
            continue;
        }
        for (UnitIndex slot = 0; slot < slots; ++slot) {
            ReconRecord& record = recon[slot];
            if (!store.slotAlive(slot)) {
                // `C-282`: a dead unit's blip is destroyed — the stored bits fall
                // to zero, which is the same per-bit diff as any other loss.
                emitIntelDiff(events, record.unit, record.bits, 0, alliance,
                              armies, store, slot);
                record = {};
                known[slot] = {};
                continue;
            }
            const UnitId unit = store.idAt(slot);
            if (known[slot] != unit) {
                known[slot] = {};
            }
            if (record.unit != unit) {
                // A recycled slot: the old unit's bits fall to zero before the
                // new unit's are read, so the diff reports both edges.
                emitIntelDiff(events, record.unit, record.bits, 0, alliance,
                              armies, store, slot);
                record = {};
            }
            const std::uint8_t bits =
                reconBitsForUnit(alliance, slot, store, catalog, armies, *this);
            if ((bits & kReconLos) != 0) {
                known[slot] = unit;
            }
            // `C-282`: per-bit edges emit `IntelChanged`; a 0→nonzero edge is a
            // blip birth, which is `OnDetectedBy(army)` once per army in the
            // viewing alliance. The first pass after a restore fills the records
            // silently — those transitions already happened before the save.
            if (reconPrimed_) {
                emitIntelDiff(events, unit, record.bits, bits, alliance, armies,
                              store, slot);
                if (record.bits == 0 && bits != 0) {
                    const Transform& at = store.transforms()[slot];
                    for (const Army& army : armies) {
                        if (army.alliance != alliance) {
                            continue;
                        }
                        emit(events, Event{.kind = EventKind::DetectedBy,
                                           .unit = unit,
                                           .army = army.index,
                                           .at = {at.x, at.y, at.z}});
                    }
                }
            }
            record.unit = unit;
            record.bits = bits;
        }
    }
    reconPrimed_ = true;

    // A blip return is knowledge owned by its VIEWER, not by the observed unit. Refresh the
    // last known position while radar or sonar sees a live source. Keep an unconfirmed
    // return without a timer (C-276). A later generation in the same slot is concrete contrary
    // evidence: retaining both would project one stale blip alongside the replacement forever.
    for (std::size_t alliance = 0; alliance < retainedRadarContacts_.size(); ++alliance) {
        std::vector<RetainedRadarContact>& contacts = retainedRadarContacts_[alliance];
        std::erase_if(contacts, [&store, slots](const RetainedRadarContact& contact) {
            return contact.unit.index < slots && store.slotAlive(contact.unit.index)
                   && store.idAt(contact.unit.index) != contact.unit;
        });
        for (RetainedRadarContact& contact : contacts) {
            const bool sourceAlive = contact.unit.index < slots
                                  && store.slotAlive(contact.unit.index)
                                  && store.idAt(contact.unit.index).generation
                                         == contact.unit.generation;
            contact.maybeDead = !sourceAlive;
        }
        // `C-276`'s ally confirmation (`IsAlly` `0x005C4100`): the blip's
        // owner army now shares this alliance's vision, so its intel confirms
        // the death — the grave needs no re-observation. The tombstone keeps
        // the victim's `armyIndex` (death releases the handle, not the
        // motion row), so the owner's alliance is still readable after death.
        const auto ownerAllied = [&store, &armies, alliance](const RetainedRadarContact& contact) {
            if (contact.unit.index >= store.slotCount()) {
                return false;
            }
            const int army = store.motion()[contact.unit.index].armyIndex;
            if (army == kNoArmy || static_cast<std::size_t>(army) >= armies.size()) {
                return false;
            }
            return armies[static_cast<std::size_t>(army)].alliance
                   == static_cast<int>(alliance);
        };
        std::erase_if(contacts, [&ownerAllied](const RetainedRadarContact& contact) {
            return contact.maybeDead && ownerAllied(contact);
        });
        // `C-276`'s confirmed-dead reaping (`0x005C83C0`/`ReconCanDetect`):
        // this alliance's vision covers the blip's last-known position and
        // sees nothing there — the grave is confirmed empty, so the blip
        // reaps at once. A sonar
        // grave reaps under water vision (`C-279`'s `+0x48` substitution):
        // the sense that would have identified a live submerged target is
        // the sense whose empty coverage confirms it is gone.
        std::erase_if(contacts, [this, alliance](const RetainedRadarContact& contact) {
            const IntelKind graveSense =
                contact.sonar ? IntelKind::WaterVision : IntelKind::Vision;
            return contact.maybeDead
                   && sees(static_cast<int>(alliance), graveSense, contact.x,
                           contact.z);
        });
    }
    for (int alliance = 0; alliance < static_cast<int>(alliances()); ++alliance) {
        std::vector<RetainedRadarContact>& contacts =
            retainedRadarContacts_[static_cast<std::size_t>(alliance)];
        for (UnitIndex slot = 0; slot < slots; ++slot) {
            if (!store.slotAlive(slot)) {
                continue;
            }
            const std::optional<ContactKind> kind =
                contactKindForUnit(alliance, slot, store, catalog, armies, *this);
            if (!kind || (*kind != ContactKind::Radar && *kind != ContactKind::Sonar)) {
                continue;
            }

            const UnitId unit = store.idAt(slot);
            const Transform& at = transforms[slot];
            const auto found = std::ranges::find_if(
                contacts, [unit](const RetainedRadarContact& contact) {
                    return contact.unit.index == unit.index
                        && contact.unit.generation == unit.generation;
                });
            if (found == contacts.end()) {
                contacts.push_back(
                    {.unit = unit, .x = at.x, .z = at.z, .sonar = *kind == ContactKind::Sonar});
            } else {
                found->x = at.x;
                found->z = at.z;
                found->maybeDead = false;
                found->sonar = *kind == ContactKind::Sonar;
            }
        }
    }
}


// --- Contacts ---------------------------------------------------------------------

namespace {

/// A stable 32-bit mix of three numbers. Not cryptographic and not meant to be — what is
/// needed is that the same inputs give the same answer everywhere, which integer
/// multiplication and shifting do and a `<random>` engine's implementation-defined
/// internals do not.
[[nodiscard]] std::uint32_t mix(std::uint32_t a, std::uint32_t b, std::uint32_t c) noexcept {
    std::uint32_t h = 2166136261u;
    for (const std::uint32_t value : {a, b, c}) {
        h ^= value;
        h *= 16777619u;
        h ^= h >> 15;
    }
    return h;
}

/// The direction a blip's error points in during `bucket`, as an angle.
[[nodiscard]] Brad blipAngle(UnitId unit, std::uint32_t bucket) noexcept {
    return static_cast<Brad>(mix(unit.index, unit.generation, bucket) & 0xFFFFu);
}

} // namespace

std::array<Fx, 2> radarBlipPosition(UnitId unit, Fx x, Fx z, TickIndex tick,
                                    TickRate rate) noexcept {
    // The period in ticks, derived from the rate rather than written down — §5.1. `ticks`
    // floors at one, so an absurd rate degrades to a fresh direction every tick rather than
    // to a division by zero.
    const auto period = static_cast<TickIndex>(rate.ticks(kBlipDriftPeriod));
    const auto bucket = static_cast<std::uint32_t>(tick / period);
    const auto within = static_cast<std::int32_t>(tick % period);

    // Between this bucket's direction and the next, so the blip WANDERS rather than
    // teleporting every fifteenth tick — which is what Recoil's 1/256-per-frame slide
    // achieves and what makes a radar contact read as an uncertain position rather than a
    // flickering one.
    const Brad from = blipAngle(unit, bucket);
    const Brad to = blipAngle(unit, bucket + 1);
    const Fx blend = Fx::fromInt(within) / Fx::fromInt(static_cast<std::int32_t>(period));

    const Fx radius = Fx::fromInt(kRadarErrorElmos);
    const Fx fromX = fxCos(from) * radius;
    const Fx fromZ = fxSin(from) * radius;
    const Fx toX = fxCos(to) * radius;
    const Fx toZ = fxSin(to) * radius;

    return {x + fromX + (toX - fromX) * blend, z + fromZ + (toZ - fromZ) * blend};
}

[[nodiscard]] std::uint8_t reconBitsForUnit(int alliance, UnitIndex target,
                                            const UnitStore& store,
                                            const UnitCatalog& catalog,
                                            std::span<const Army> armies,
                                            const Intel& intel) noexcept {
    if (!store.slotAlive(target)) {
        return 0;
    }
    // `C-225`: an aircraft stored inside a CARRIER is hidden — it projects no
    // radar, sonar, or vision contact of its own until launched.
    if (store.motion()[target].attached) {
        const std::optional<UnitId> parent = store.parentOf(store.idAt(target));
        if (parent.has_value()) {
            const unitdef::UnitDef* parentDef =
                catalog.def(store.typeAt(parent->index));
            if (parentDef != nullptr && parentDef->isCarrier()) {
                return 0;
            }
        }
    }

    const int armyIndex = store.motion()[target].armyIndex;
    const auto army = std::ranges::find_if(
        armies, [armyIndex](const Army& candidate) { return candidate.index == armyIndex; });
    if (army == armies.end()) {
        return 0;
    }

    const Transform& at = store.transforms()[target];
    if (army->alliance == alliance || !intel.active()) {
        return kReconLos;  // own units are always visually known
    }

    const UnitCatalog::IntelRadii hiding = intelRadiiFor(store, catalog, target);
    const std::uint16_t counterIntel = store.intelDisabledMaskAt(target);
    const bool cloakOff = (counterIntel & intelTypeBit(IntelType::Cloak)) != 0;
    const bool radarStealthOff =
        (counterIntel & intelTypeBit(IntelType::RadarStealth)) != 0;
    const bool sonarStealthOff =
        (counterIntel & intelTypeBit(IntelType::SonarStealth)) != 0;
    // Depth gates the senses, never the geometry — see `contactKindForUnit` for
    // the retail flag computation this mirrors (`0x005D1E30`).
    const MoveState& targetMotion = store.motion()[target];
    const bool submerged = targetMotion.submersible && targetMotion.submerged;
    const bool underwater = submerged || targetMotion.seabed;
    const bool sonarLayer = targetMotion.surfaceWater || targetMotion.submersible
                            || targetMotion.seabed;

    std::uint8_t bits = 0;
    // `C-284`'s fog-of-war flag (`reconDB+0xA8`): with fog OFF, `LOSNow` is
    // granted outright — the 'FogOfWar = none' lobby option's whole effect.
    // Retail still applies the cloak filter afterward (`0x005D1F30` reads the
    // flag only to skip the grid lookup), so a cloaked unit stays hidden even
    // with fog off.
    const bool fogOff = !intel.fogOfWar(alliance);
    if (hiding.freeIntel
        || (!(hiding.cloak && !cloakOff)
            && (fogOff
                || (underwater
                        ? intel.sees(alliance, IntelKind::WaterVision, at.x, at.z)
                        : intel.sees(alliance, IntelKind::Vision, at.x, at.z))))) {
        bits |= kReconLos;
    }
    // Omni bypasses every counter-intel flag but does NOT identify (`C-280`) —
    // its own bit, not LOSNow's.
    if (intel.sees(alliance, IntelKind::Omni, at.x, at.z)) {
        bits |= kReconOmni;
    }
    if (!underwater && !(hiding.radarStealth && !radarStealthOff)
        && !intel.hiddenBy(army->alliance, HiddenKind::RadarField, at.x, at.z)
        && intel.sees(alliance, IntelKind::Radar, at.x, at.z)) {
        bits |= kReconRadar;
    }
    if (sonarLayer && !(hiding.sonarStealth && !sonarStealthOff)
        && !intel.hiddenBy(army->alliance, HiddenKind::SonarField, at.x, at.z)
        && intel.sees(alliance, IntelKind::Sonar, at.x, at.z)) {
        bits |= kReconSonar;
    }
    return bits;
}

/// `C-282`: one `IntelChanged` event per flipped bit, per army in the viewing
/// alliance — the sim-side record behind `OnIntelChange(blip, type, val)`. The
/// LOSNow bit reports as `IntelType::Vision`, the closest retail name the enum
/// has for the sight sense.
void emitIntelDiff(EventQueue* events, UnitId unit, std::uint8_t before,
                   std::uint8_t after, int alliance, std::span<const Army> armies,
                   const UnitStore& store, UnitIndex slot) {
    if (events == nullptr || before == after) {
        return;
    }
    static constexpr struct {
        std::uint8_t bit;
        IntelType type;
    } kBits[] = {{kReconRadar, IntelType::Radar},
                 {kReconSonar, IntelType::Sonar},
                 {kReconOmni, IntelType::Omni},
                 {kReconLos, IntelType::Vision}};
    const Transform& at = store.transforms()[slot];
    for (const auto& [bit, type] : kBits) {
        const bool was = (before & bit) != 0;
        const bool now = (after & bit) != 0;
        if (was == now) {
            continue;
        }
        for (const Army& army : armies) {
            if (army.alliance != alliance) {
                continue;
            }
            emit(events, Event{.kind = EventKind::IntelChanged,
                               .unit = unit,
                               .army = army.index,
                               .at = {at.x, at.y, at.z},
                               .intelType = static_cast<std::uint8_t>(type),
                               .intelValue = now});
        }
    }
}

std::optional<ContactKind> contactKindForUnit(int alliance, UnitIndex target,
                                              const UnitStore& store,
                                              const UnitCatalog& catalog,
                                              std::span<const Army> armies,
                                              const Intel& intel) noexcept {
    if (!store.slotAlive(target)) {
        return std::nullopt;
    }
    // `C-225`: an aircraft stored inside a CARRIER is hidden — it projects no
    // radar, sonar, or vision contact of its own until launched. (Cargo on an
    // ordinary transport stays visible; only carrier storage conceals.)
    if (store.motion()[target].attached) {
        const std::optional<UnitId> parent = store.parentOf(store.idAt(target));
        if (parent.has_value()) {
            const unitdef::UnitDef* parentDef =
                catalog.def(store.typeAt(parent->index));
            if (parentDef != nullptr && parentDef->isCarrier()) {
                return std::nullopt;
            }
        }
    }

    const int armyIndex = store.motion()[target].armyIndex;
    const auto army = std::ranges::find_if(
        armies, [armyIndex](const Army& candidate) { return candidate.index == armyIndex; });
    if (army == armies.end()) {
        return std::nullopt;
    }

    const Transform& at = store.transforms()[target];
    if (army->alliance == alliance || !intel.active()) {
        return ContactKind::Seen;
    }

    const UnitCatalog::IntelRadii hiding = intelRadiiFor(store, catalog, target);
    // The owner's toggles can withdraw its counter-intel (`C-283`'s enabled
    // bytes, written by `DisableIntel` or by the `RULEUTC_*` bits through
    // `scriptBitIntelMask`): a disabled cloak stops hiding it from vision,
    // disabled stealths stop hiding it from radar and sonar.
    const std::uint16_t counterIntel = store.intelDisabledMaskAt(target);
    const bool cloakOff = (counterIntel & intelTypeBit(IntelType::Cloak)) != 0;
    const bool radarStealthOff =
        (counterIntel & intelTypeBit(IntelType::RadarStealth)) != 0;
    const bool sonarStealthOff =
        (counterIntel & intelTypeBit(IntelType::SonarStealth)) != 0;
    // Depth gates the senses, never the geometry. Retail's flag computation
    // (`0x005D1E30`) splits on the target's layer byte: the caller's water flag
    // — `layer ∈ {Seabed(2), Sub(4)}` (`0x005C83C0`, explicit `==2`/`==4`
    // compares) — routes to sonar alone, while `layer & 0xC` (Sub|Water) is
    // the sonar fallback and radar runs for everything the flag did not claim.
    // Net: sonar hears Seabed|Sub|Water — every hull in the water column,
    // surfaced or not — and radar answers for everything EXCEPT Seabed|Sub, so
    // a surfaced ship is a radar contact and a seabed walker is not. Vision
    // never sees under water at all; retail substitutes its water-vision grid
    // (`+0x48`) for submerged targets (`C-279`), which this sim now models.
    // Omni still sees all.
    const MoveState& targetMotion = store.motion()[target];
    const bool submerged = targetMotion.submersible && targetMotion.submerged;
    const bool underwater = submerged || targetMotion.seabed;
    const bool sonarLayer = targetMotion.surfaceWater || targetMotion.submersible
                            || targetMotion.seabed;
    // `C-284`'s fog-of-war flag: with fog off, LOSNow is granted outright —
    // the cloak filter still applies, as it does in retail.
    const bool fogOff = !intel.fogOfWar(alliance);
    if (hiding.freeIntel
        || (!(hiding.cloak && !cloakOff)
            && (fogOff
                || (underwater
                        ? intel.sees(alliance, IntelKind::WaterVision, at.x, at.z)
                        : intel.sees(alliance, IntelKind::Vision, at.x, at.z))))) {
        return ContactKind::Seen;
    }
    // Omni bypasses every counter-intel flag — cloak, both stealths, both fields — but
    // does NOT identify (`C-280`): retail's recon bits set detection without `LOSEver`,
    // so an omni-only contact is a radar-class blip, not a sighting. It is checked
    // before radar and sonar because it outranks them, not because it is one.
    if (intel.sees(alliance, IntelKind::Omni, at.x, at.z)) {
        return ContactKind::Radar;
    }
    // Cloak is anti-VISION only (`C-277`): a cloaked unit under a T1 dish is an ordinary
    // blip, not absent — retail clears `LOSNow` on self-cloak and leaves the radar and
    // sonar bits alone. RadarStealth and SonarStealth each defeat their own sense, and
    // only when vision has not already identified the unit. A disabled stealth
    // (`C-283`'s enabled byte) stops defeating its sense.
    if (!underwater && !(hiding.radarStealth && !radarStealthOff)
        && !intel.hiddenBy(army->alliance, HiddenKind::RadarField, at.x, at.z)
        && intel.sees(alliance, IntelKind::Radar, at.x, at.z)) {
        return ContactKind::Radar;
    }
    if (sonarLayer && !(hiding.sonarStealth && !sonarStealthOff)
        && !intel.hiddenBy(army->alliance, HiddenKind::SonarField, at.x, at.z)
        && intel.sees(alliance, IntelKind::Sonar, at.x, at.z)) {
        return ContactKind::Sonar;
    }
    return std::nullopt;
}

void contactsFor(int alliance, const UnitStore& store, const UnitCatalog& catalog,
                 std::span<const Army> armies,
                 const Intel& intel, TickIndex tick, std::vector<Contact>& contacts,
                 TickRate rate) {
    contacts.clear();

    const std::span<const Transform> transforms = store.transforms();
    const std::span<const MoveState> motion = store.motion();

    for (UnitIndex slot = 0; slot < store.slotCount(); ++slot) {
        if (!store.slotAlive(slot)) {
            continue;
        }
        const int army = motion[slot].armyIndex;
        if (army == kNoArmy || static_cast<std::size_t>(army) >= armies.size()) {
            continue;  // unowned scenery is nobody's contact
        }

        const Transform& at = transforms[slot];
        const UnitCatalog::IntelRadii hiding = intelRadiiFor(store, catalog, slot);
        const std::optional<ContactKind> kind =
            contactKindForUnit(alliance, slot, store, catalog, armies, intel);
        if (kind == ContactKind::Seen) {
            contacts.push_back(Contact{.unit = store.idAt(slot),
                                       .x = at.x,
                                       .z = at.z,
                                       .kind = ContactKind::Seen});
        } else if (kind) {
            const auto [x, z] = radarBlipPosition(store.idAt(slot), at.x, at.z, tick, rate);
            contacts.push_back(Contact{.unit = store.idAt(slot),
                                       .x = x,
                                       .z = z,
                                       .kind = *kind});
        }

        // THE JAMMER: `jammerBlips` false radar contacts scattered inside `jamRadius` of a
        // hostile carrier, whenever the viewer's radar covers the carrier's ground — a
        // deception needs a sense to deceive. Emitted WHETHER OR NOT the carrier itself
        // resolved to a contact above: a radar-stealthed jammer that showed nothing but its
        // own blips would be the strongest version of the trick, and that is the shipped
        // XES0102's exact loadout. Each blip wanders on the same derived drift the real
        // ones use, seeded by the blip's ordinal, so the cluster reads as contacts rather
        // than as a ring of satellites.
        if (hiding.jammerBlips > 0 && hiding.jamRadius > kFxZero
            && intel.intelActive(store, slot, IntelType::Jammer)
            && intel.sees(alliance, IntelKind::Radar, at.x, at.z)) {
            const UnitId carrier = store.idAt(slot);
            // Retail draws each fake's offset once: a random direction and a uniform
            // magnitude inside `JamRadius[Min, Max]` (`C-278`). Ours is derived rather
            // than drawn — the same hash family that seeds the blip wander, so the
            // offsets are fixed per blip, need no stored state, and cannot desync. The
            // match RNG is deliberately NOT used: `contactsFor` also runs on the render
            // path, and consuming sim randomness there would desync replays.
            const Fx lo = std::min(hiding.jamRadiusMin, hiding.jamRadius);
            const Fx span = hiding.jamRadius - lo;
            for (int blip = 0; blip < hiding.jammerBlips; ++blip) {
                // A distinct identity per blip, derived from the carrier's: the generation
                // offset keeps the angle hash from handing every blip the same wander.
                const UnitId ghost{carrier.index,
                                   static_cast<Generation>(
                                       carrier.generation
                                       + static_cast<Generation>(blip + 1))};
                const Brad spread = blipAngle(ghost, 0x9E37u + static_cast<std::uint32_t>(blip));
                // The magnitude's fraction, [0, 1): the low 14 bits of a differently-salted
                // mix over one Fx fractional part. A salt shared with the angle would
                // correlate direction with distance, which reads as a spiral, not a scatter.
                const Fx fraction = Fx::fromRaw(static_cast<FxRaw>(
                    mix(ghost.index, ghost.generation,
                        0x51EDu + static_cast<std::uint32_t>(blip))
                    & 0x3FFFu));
                const Fx magnitude = lo + span * fraction;
                const Fx offsetX = fxCos(spread) * magnitude;
                const Fx offsetZ = fxSin(spread) * magnitude;
                const auto [x, z] =
                    radarBlipPosition(ghost, at.x + offsetX, at.z + offsetZ, tick, rate);
                // `C-278`'s `KnownFake` (`blip+0x20`): a fake is unmasked when
                // the viewer's VISION covers its position — LOS sees nothing
                // there — or when it sits off the map. The blip still
                // projects; the flag is what a UI reads to distrust it.
                const bool knownFake =
                    intel.sees(alliance, IntelKind::Vision, x, z)
                    || intel.grid(alliance, IntelKind::Vision).squareAt(x, z)
                           == IntelGrid::kNoSquare;
                contacts.push_back(Contact{.unit = carrier,
                                           .x = x,
                                           .z = z,
                                           .kind = ContactKind::Radar,
                                           .knownFake = knownFake});
            }
        }
    }

    // A dead source cannot contribute to the live-slot projection above, but the alliance's
    // retained blip knowledge still projects at its last confirmed position, in its own sense.
    for (const RetainedRadarContact& retained : intel.retainedRadarContacts(alliance)) {
        // A slot can be recycled after `Intel::update` and before this projection. The new
        // generation is decisive contrary evidence even before the next retained-contact pass.
        if (retained.unit.index < store.slotCount() && store.slotAlive(retained.unit.index)
            && store.idAt(retained.unit.index) != retained.unit) {
            continue;
        }
        // `Intel::update` precedes retirement in `tickSkirmish`. A source can therefore die
        // after its cache refresh but before this projection in the same tick; consult the
        // generational handle as well as the persisted marker so that tick does not lose it.
        if (!retained.maybeDead && store.alive(retained.unit)) {
            continue;
        }
        const auto [x, z] =
            radarBlipPosition(retained.unit, retained.x, retained.z, tick, rate);
        contacts.push_back(Contact{.unit = retained.unit,
                                    .x = x,
                                    .z = z,
                                    .kind = retained.sonar ? ContactKind::Sonar : ContactKind::Radar,
                                    .maybeDead = retained.maybeDead});
    }
}

} // namespace rm::sim
