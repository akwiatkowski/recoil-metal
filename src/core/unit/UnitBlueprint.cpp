#include "core/unit/UnitBlueprint.hpp"

#include "core/unit/FaDuration.hpp"
#include "core/blueprint/BlueprintMesh.hpp"
#include "core/unit/BuildTree.hpp"
#include "core/map/Scmap.hpp"
#include "core/sim/Pathfinding.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <numbers>
#include <fstream>
#include <string>
#include <system_error>

namespace rm::unitbp {
namespace {

/// How steep a Supreme Commander ground unit may climb, and how deep it may
/// wade, per motion class.
///
/// THESE ARE OURS, and they have to be: a `.bp` states no slope limit and no
/// wading depth for any of the 568 units. See ADR-027 for the reasoning, the
/// alternatives rejected, and what is still missing. The only slope figure the format
/// carries anywhere is `Footprint.MaxSlope`, a GRADIENT rather than an angle —
/// 0.25 in 57 blueprints and 0.5 in one, all of them aircraft, where it bounds
/// the ground an aeroplane may land on rather than the ground a tank may climb.
///
/// So the limit is the engine's own, and the number is already here:
/// `sim::kDefaultMaxSlopeDegrees` of 17 means 25.5 real degrees once the engine's
/// 1.5 factor is applied (Pathfinding.hpp:37-44), which is a gradient of 0.48.
/// That sits sensibly either side of the game's own figures — steeper than the
/// 0.25 an aircraft needs to land on, shallower than the 1.0 of a wall — and it
/// is what every BAR ground unit in the corpus authorises to within a degree or
/// two, so the two content families agree without either being bent to fit.
/// Nothing is invented that the engine did not already assume.
///
/// Depth is the part the class really decides, and there the classes differ in
/// kind rather than degree.
struct GroundLimits {
    float maxSlopeDegrees;     ///< in the authored 0..60 scale, NOT real degrees
    float maxWaterDepthElmos;  ///< 0 means "does not enter water at all"
};

/// Deep enough that no stock map's sea floor exceeds it, for the classes that
/// travel under or across water without caring how deep it is.
///
/// A number rather than an infinity because it is compared against a height
/// difference, and `inf` would make a NaN out of any map whose water level and
/// terrain happened to agree exactly. The stock maps' deepest water is under 400
/// elmos, so this is not a limit any of them reach.
constexpr float kAnyDepthElmos = 100000.0f;

[[nodiscard]] GroundLimits limitsFor(unitdef::MotionType motion) noexcept {
    switch (motion) {
        // Ground only. Water of ANY depth is out — Supreme Commander's land units
        // do not ford, which is the sharpest difference from BAR, where a wading
        // depth of 12 elmos is the norm and a shoreline is passable.
        case unitdef::MotionType::Land:
            return {sim::kDefaultMaxSlopeDegrees, 0.0f};

        // Over the ground, and over the water's surface, so depth is irrelevant
        // rather than generous.
        case unitdef::MotionType::Hover:
        case unitdef::MotionType::AmphibiousFloating:
        // Along the seabed, so it is the SLOPE of the sea floor that decides,
        // which is the same test with the depth limit lifted.
        case unitdef::MotionType::Amphibious:
            return {sim::kDefaultMaxSlopeDegrees, kAnyDepthElmos};

        // Not ground movers at all; `travelsOnGround` is what callers should ask.
        // Zeroes rather than a guess, so a caller that ignores that and builds a
        // grid anyway gets an empty one instead of a ship driving inland.
        case unitdef::MotionType::None:
        case unitdef::MotionType::Air:
        case unitdef::MotionType::Water:
        case unitdef::MotionType::SurfacingSub:
            return {0.0f, 0.0f};
    }
    return {0.0f, 0.0f};
}

/// A game-relative path made joinable onto a real root. Same reason the prop
/// reader has one: a leading slash makes the join resolve to the filesystem root
/// and throw the root away.
[[nodiscard]] std::string withoutLeadingSlash(std::string_view gameRelativePath) {
    std::string relative{gameRelativePath};
    if (!relative.empty() && (relative.front() == '/' || relative.front() == '\\')) {
        relative.erase(0, 1);
    }
    return relative;
}

[[nodiscard]] float numberOr(const lua::Value& table, std::string_view key,
                             float fallback) noexcept {
    const std::optional<double> value = table.numberAt(key);
    return value ? static_cast<float>(*value) : fallback;
}

[[nodiscard]] unitdef::BoneRef boneRef(const lua::Value& table, std::string_view key) {
    return unitdef::BoneRef::from(table.find(key));
}

/// A boolean field, defaulting to false.
///
/// `false` FOR A MISSING KEY AND FOR AN EXPLICIT `false` ALIKE, which is what these flags
/// mean: `FreeIntel = false` appears in the corpus beside `FreeIntel = true`, and a blueprint
/// saying so is saying the same thing as one that says nothing.
[[nodiscard]] bool flagAt(const lua::Value& table, std::string_view key) noexcept {
    const lua::Value* value = table.find(key);
    if (value == nullptr) {
        return false;
    }
    const std::optional<bool> flag = value->asBoolean();
    return flag.value_or(false);
}

/// The unit id a blueprint's file name carries: `UEL0201_unit.bp` -> `UEL0201`.
///
/// The file name is the authority because nothing inside is: not one of the 568
/// blueprints has a `BlueprintId`, and `General.UnitName` is display text
/// ("Mech Marine") present in only 306 of them. The id is what the game keys on
/// and what every reference to a unit elsewhere in the content spells.
[[nodiscard]] std::string idFromFileName(std::string_view path) {
    const std::string stem = std::filesystem::path{path}.stem().string();
    if (stem.size() > blueprint::kUnitSuffix.size()) {
        return stem.substr(0, stem.size() - blueprint::kUnitSuffix.size());
    }
    return stem;
}

/// The display text a `<LOC key>fallback` string carries: the fallback.
///
/// The corpus writes every player-facing string this way — `'<LOC ueb1103_desc>Mass
/// Extractor'` — and the text after the `>` is the built-in English, which is why no string
/// database has to be mounted to name a unit. A tag that opens and never closes yields
/// nothing rather than the tag itself: "<LOC ueb" on a button is worse than the id the
/// caller falls back to. A string with no tag is already the text.
[[nodiscard]] std::string_view stripLocTag(std::string_view text) noexcept {
    constexpr std::string_view kTag = "<LOC ";
    if (!text.starts_with(kTag)) {
        return text;
    }
    const std::size_t close = text.find('>');
    if (close == std::string_view::npos) {
        return {};
    }
    return text.substr(close + 1);
}

} // namespace

std::expected<unitdef::UnitDef, lua::ParseError> loadFile(const std::filesystem::path& path) {
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        return std::unexpected{lua::ParseError{"cannot open \"" + path.string() + "\"", 0}};
    }
    const std::string source{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    return load(source, path.string());
}

std::expected<unitdef::UnitDef, lua::ParseError> load(std::string_view source,
                                                      std::string_view vfsPath) {
    auto parsed = lua::parseTable(source);
    if (!parsed) {
        return std::unexpected{parsed.error()};
    }
    if (!parsed->isTable() || parsed->fields.empty()) {
        return std::unexpected{
            lua::ParseError{"expected `UnitBlueprint { ... }` with named entries", 0}};
    }

    unitdef::UnitDef def;
    def.name = idFromFileName(vfsPath);

    // The display name. `Description` is the generic type name a player reads — "Mass
    // Extractor" — and 567 of the 568 shipped blueprints state one. `General.UnitName`
    // ("Mass Pump 1") is flavour text on only 306 and is deliberately not read: a menu that
    // names one button by type and the next by callsign is a menu with two vocabularies.
    if (const lua::Value* description = parsed->find("Description")) {
        def.description = std::string{stripLocTag(description->text)};
    }

    // The strategic icon: what the map shows where the model is too small to read. A plain
    // name at the file's root, no `<LOC>` — it names artwork, not prose.
    if (const lua::Value* icon = parsed->find("StrategicIconName")) {
        def.strategicIcon = icon->text;
    }

    // The menu order keys. Both are root scalars; the construction menu prefers the
    // build-icon one and falls back to the strategic one (`construction.lua` SortFunc).
    if (const std::optional<double> priority = parsed->numberAt("BuildIconSortPriority")) {
        def.buildIconSortPriority = static_cast<int>(*priority);
    }

    // `C-265`: script-only unit behaviors retail keys by script class, not by
    // blueprint key — the Ythotha's `DeathThread` spawns an Othuy, and the
    // Othuy's script makes it invulnerable. With no unit scripts running, the
    // catalog keys the same two rules on the blueprint id the script binds to.
    if (def.name == "XSL0401") {
        def.deathSpawn = "XSL0402";
    }
    if (def.name == "XSL0402") {
        def.invulnerable = true;
    }
    if (const std::optional<double> priority = parsed->numberAt("StrategicIconSortPriority")) {
        def.strategicIconSortPriority = static_cast<int>(*priority);
    }

    // The upgrade path. The blueprint spells the id lower-case ('ueb0201') while `name`
    // above is the file's own upper-case; folding here means the sim compares ids without
    // carrying case rules around.
    if (const lua::Value* general = parsed->path("General")) {
        if (const std::optional<std::string_view> upgrades = general->stringAt("UpgradesTo")) {
            def.upgradesTo = std::string{*upgrades};
            std::transform(def.upgradesTo.begin(), def.upgradesTo.end(),
                           def.upgradesTo.begin(),
                               [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        }
        if (const lua::Value* caps = general->find("CommandCaps");
            caps != nullptr && caps->isTable()) {
            def.commandCapsDeclared = true;
            for (const lua::Field& field : caps->fields) {
                if (field.value.asBoolean().value_or(false)) {
                    def.commandCaps.push_back(field.key);
                }
            }
            std::ranges::sort(def.commandCaps);
            const auto duplicate = std::ranges::unique(def.commandCaps);
            def.commandCaps.erase(duplicate.begin(), duplicate.end());
        }
        if (const lua::Value* toggles = general->find("ToggleCaps");
            toggles != nullptr && toggles->isTable()) {
            def.toggleCapsDeclared = true;
            for (const lua::Field& field : toggles->fields) {
                if (field.value.asBoolean().value_or(false)) {
                    def.toggleCaps.push_back(field.key);
                }
            }
            std::ranges::sort(def.toggleCaps);
            const auto duplicate = std::ranges::unique(def.toggleCaps);
            def.toggleCaps.erase(duplicate.begin(), duplicate.end());
        }
        if (const lua::Value* overrides = general->find("OrderOverrides");
            overrides != nullptr && overrides->isTable()) {
            for (const lua::Field& field : overrides->fields) {
                if (!field.value.isTable()) {
                    continue;
                }
                unitdef::UnitDef::OrderOverride override;
                if (const std::optional<std::string_view> bitmap = field.value.stringAt("bitmapId")) {
                    override.bitmapId = std::string{*bitmap};
                }
                if (const std::optional<std::string_view> help = field.value.stringAt("helpText")) {
                    override.helpText = std::string{*help};
                }
                if (!override.bitmapId.empty() || !override.helpText.empty()) {
                    def.orderOverrides[field.key] = std::move(override);
                }
            }
        }
        // `General.CapCost`, retail's unit-cap weight (`RUnitBlueprintGeneral+0x7c`).
        // The engine's unauthored default is 1 — the corpus only ever overrides it
        // down (drones and walls at 0, T1 sonar at 0.1), so an absent key means an
        // ordinary one-unit charge, not a free one.
        def.capCost = sim::fxFromFloat(numberOr(*general, "CapCost", 1.0f));
    }

    // --- physics -----------------------------------------------------------
    //
    // The one table whose absence is a real failure. Every shipped blueprint has
    // it, and without a MotionType there is nothing to say about where the unit
    // goes — which is a different thing from a unit that cannot move.
    const lua::Value* physics = parsed->path("Physics");
    if (physics == nullptr) {
        return std::unexpected{lua::ParseError{
            "unit blueprint \"" + def.name + "\" states no Physics table", 0}};
    }

    const std::optional<std::string_view> motionName = physics->stringAt("MotionType");
    if (!motionName) {
        return std::unexpected{lua::ParseError{
            "unit blueprint \"" + def.name + "\" states no Physics.MotionType", 0}};
    }
    const std::optional<unitdef::MotionType> motion = unitdef::motionTypeFromName(*motionName);
    if (!motion) {
        return std::unexpected{lua::ParseError{
            "unit blueprint \"" + def.name + "\" has an unknown MotionType \""
                + std::string{*motionName} + "\"", 0}};
    }
    const auto restriction = physics->stringAt("BuildRestriction").value_or("");
    if (restriction == "RULEUBR_OnMassDeposit") {
        def.buildRestriction = unitdef::BuildRestriction::MassDeposit;
    } else if (restriction == "RULEUBR_OnHydrocarbonDeposit") {
        def.buildRestriction = unitdef::BuildRestriction::HydrocarbonDeposit;
    } else if (!restriction.empty()) {
        return std::unexpected{lua::ParseError{
            "unknown Physics.BuildRestriction: " + std::string{restriction}, 0}};
    }
    // `C-218`: `Physics.BuildOnLayerCaps` — the authored LAYER allow-set. Every
    // shipped unit states the table (census 568/568); Land/Water gate foundation
    // placement. Absent table keeps the constructor default (Land).
    if (const lua::Value* caps = physics->find("BuildOnLayerCaps")) {
        def.buildOnLand = flagAt(*caps, "LAYER_Land");
        def.buildOnWater = flagAt(*caps, "LAYER_Water");
    }
    // `C-218 (3)`: retail forces `Physics.MotionType` to `RULEUMT_None` when
    // `MaxSpeed == 0` (`fa-exe-analysis-plan.md`; `RUnitBlueprint::IsMobile` is
    // literally `bp[0x290] != 0`), so an explicit zero is indistinguishable from
    // an absent key. A class with no speed is a structure wearing a mover's
    // class, not a mover — force it to `None` before anything derives from it.
    // Census over the 568 shipped blueprints: every mover states nonzero speed
    // and only XSC9002/XRO4001 state `None` with a speed, so no shipped unit
    // changes class under this rule.
    const float rawMaxSpeedOgrids = numberOr(*physics, "MaxSpeed", 0.0f);
    def.motion = rawMaxSpeedOgrids == 0.0f ? unitdef::MotionType::None : *motion;
    def.canFly = (def.motion == unitdef::MotionType::Air);

    // Ogrids per second to elmos per second. Aircraft cruise with `Air.MaxAirspeed`;
    // `Physics.MaxSpeed` is their slow landing/taxi speed (0.5 on the T1 fighters and
    // bombers). Ground units have no Air table and keep the original source.
    // 196 blueprints that move — `RULEUMT_None` accounts for 374 of the rest —
    // so its absence is a building rather than a missing field, and zero is the
    // honest reading.
    const lua::Value* air = parsed->path("Air");
    const float authoredSpeed =
        def.motion == unitdef::MotionType::Air && air != nullptr
            ? numberOr(*air, "MaxAirspeed", rawMaxSpeedOgrids)
            : rawMaxSpeedOgrids;
    def.speedElmosPerSecond = authoredSpeed * scmap::kElmosPerOgrid;
    // `C-218`'s distinguishing counter-examples (`fa-exe-analysis-plan.md`): `MaxSpeedReverse`
    // and `BackUpDistance` get `-1.0` from the constructor and use `< 0` tests, so absence
    // is NOT zero. Ogrids/s and ogrids like their forward counterparts; an explicit zero
    // (UEL0201's `MaxSpeedReverse = 0`: "cannot reverse") stays zero.
    def.maxSpeedReverseOgridsPerSecond = numberOr(*physics, "MaxSpeedReverse", -1.0f);
    def.backUpDistanceOgrids = numberOr(*physics, "BackUpDistance", -1.0f);

    // Degrees per second to radians. No 65536 and no tick rate: this family
    // authors the quantity in the unit a person would use, which is worth noting
    // precisely because the BAR loader beside it needs three constants for the
    // same field.
    def.turnRateRadiansPerSecond = numberOr(*physics, "TurnRate", 0.0f)
                                 * std::numbers::pi_v<float> / 180.0f;

    const GroundLimits limits = limitsFor(def.motion);
    def.maxSlopeDegrees = limits.maxSlopeDegrees;
    def.maxWaterDepthElmos = limits.maxWaterDepthElmos;

    // The skirt — the concrete apron adjacency is decided across. In ogrids, at the
    // file's stated size; kept as authored because the adjacency test wants halves and
    // converting to elmos here would hide which quantity this is.
    // How tall the MESH is, which is not how tall the collision box is — see
    // `UnitDef::meshHeightElmos`. Read here because it lives under `Physics`; combined with
    // `SizeY` below, once that has been read.
    def.meshHeightElmos = numberOr(*physics, "MeshExtentsY", 0.0f) * scmap::kElmosPerOgrid;
    def.meshExtentsXElmos = numberOr(*physics, "MeshExtentsX", 0.0f) * scmap::kElmosPerOgrid;
    def.meshExtentsZElmos = numberOr(*physics, "MeshExtentsZ", 0.0f) * scmap::kElmosPerOgrid;
    // `C-218`: `Physics.InertiaTensorX/Y/Z` (entity schema `EntityBlueprint.lua:22-27`)
    // — the diagonal of the rigid-body inertia tensor, in mass × ogrid². The
    // native guard (`0x00518C8B`) is on the PRODUCT: one zeroed axis discards
    // the other two authored values and all three fall back to the box
    // derivation `(1/12)(a^2+b^2)` from the root `SizeX/Y/Z` (same derivation
    // the all-absent body rides, which is why 0 of 568 shipped units stating
    // any axis reads exactly like explicit zero).
    {
        const float authoredX = numberOr(*physics, "InertiaTensorX", 0.0f);
        const float authoredY = numberOr(*physics, "InertiaTensorY", 0.0f);
        const float authoredZ = numberOr(*physics, "InertiaTensorZ", 0.0f);
        if (authoredX == 0.0f || authoredY == 0.0f || authoredZ == 0.0f) {
            const float sizeX = numberOr(*parsed, "SizeX", 0.0f);
            const float sizeY = numberOr(*parsed, "SizeY", 0.0f);
            const float sizeZ = numberOr(*parsed, "SizeZ", 0.0f);
            def.inertiaTensorX = (sizeY * sizeY + sizeZ * sizeZ) / 12.0f;
            def.inertiaTensorY = (sizeX * sizeX + sizeZ * sizeZ) / 12.0f;
            def.inertiaTensorZ = (sizeX * sizeX + sizeY * sizeY) / 12.0f;
        } else {
            def.inertiaTensorX = authoredX;
            def.inertiaTensorY = authoredY;
            def.inertiaTensorZ = authoredZ;
        }
    }

    // Where a builder's construction effect leaves from. Read for every unit — 143 build, and
    // the rest simply have no block — because the effect asks by name and a missing list is
    // the honest answer, not a default bone.
    if (const lua::Value* buildBones = parsed->path("General", "BuildBones")) {
        if (const lua::Value* effectBones = buildBones->find("BuildEffectBones")) {
            def.buildEffectBones.reserve(effectBones->items.size());
            for (const lua::Value& entry : effectBones->items) {
                if (!entry.text.empty()) {
                    def.buildEffectBones.emplace_back(entry.text);
                }
            }
        }
        def.builderArm = unitdef::BuilderArmSpec{
            .yawBone = boneRef(*buildBones, "YawBone"),
            .pitchBone = boneRef(*buildBones, "PitchBone"),
            .aimBone = boneRef(*buildBones, "AimBone"),
            .yawMinDegrees = numberOr(*buildBones, "YawMin", -180.0f),
            .yawMaxDegrees = numberOr(*buildBones, "YawMax", 180.0f),
            .yawSlewDegreesPerSecond = numberOr(*buildBones, "YawSlew", 360.0f),
            .pitchMinDegrees = numberOr(*buildBones, "PitchMin", -90.0f),
            .pitchMaxDegrees = numberOr(*buildBones, "PitchMax", 90.0f),
            .pitchSlewDegreesPerSecond = numberOr(*buildBones, "PitchSlew", 360.0f),
        };
    }

    // Seraphim's parallel `General.BuildBones_2` (`C-249`'s second rig): a handful of
    // blueprints — the Seraphim ACU, the Kolhozy queen — name two `BuildBones` tables
    // and get two `CBuilderArmManipulator` records, each tracking its own yaw/pitch
    // subtree. Read it the same way as the primary; absent reads as a default-constructed
    // `BuilderArmSpec` whose `.exists()` is false, so the lifecycle that adds the
    // manipulator record treats the slot as empty.
    if (const lua::Value* secondBuildBones = parsed->path("General", "BuildBones_2")) {
        def.builderArm2 = unitdef::BuilderArmSpec{
            .yawBone = boneRef(*secondBuildBones, "YawBone"),
            .pitchBone = boneRef(*secondBuildBones, "PitchBone"),
            .aimBone = boneRef(*secondBuildBones, "AimBone"),
            .yawMinDegrees = numberOr(*secondBuildBones, "YawMin", -180.0f),
            .yawMaxDegrees = numberOr(*secondBuildBones, "YawMax", 180.0f),
            .yawSlewDegreesPerSecond = numberOr(*secondBuildBones, "YawSlew", 360.0f),
            .pitchMinDegrees = numberOr(*secondBuildBones, "PitchMin", -90.0f),
            .pitchMaxDegrees = numberOr(*secondBuildBones, "PitchMax", 90.0f),
            .pitchSlewDegreesPerSecond = numberOr(*secondBuildBones, "PitchSlew", 360.0f),
        };
    }

    // Retail's native bool slot at blueprint_layout.tsv:73 (RUnitBlueprintPhysics+0x278):
    // "If true, terrain under building's skirt will be flattened." Absent reads as
    // false — the same `flagAt` rule every other optional bool follows.
    def.flattenSkirt = flagAt(*physics, "FlattenSkirt");
    def.maxGroundVariationElmos =
        numberOr(*physics, "MaxGroundVariation", 1.0f) * scmap::kElmosPerOgrid;
    def.skirtSquaresX = numberOr(*physics, "SkirtSizeX", 0.0f);
    def.skirtSquaresZ = numberOr(*physics, "SkirtSizeZ", 0.0f);
    // Positive offsets are discarded by retail's `ComputeDerivedQuantities`; negative ones
    // extend the skirt toward the corresponding lower coordinate (C-109).
    const float skirtOffsetX = std::min(numberOr(*physics, "SkirtOffsetX", 0.0f), 0.0f);
    const float skirtOffsetZ = std::min(numberOr(*physics, "SkirtOffsetZ", 0.0f), 0.0f);

    // Which buff table this structure grants its neighbours (`Adjacency`, root level).
    def.adjacencyBuffs = std::string{parsed->stringAt("Adjacency").value_or("")};

    // --- intel -------------------------------------------------------------
    //
    // Ogrids to elmos, the same x8 as every other distance here. The block is absent on
    // the 177 blueprints that see nothing, and a missing table reads as four zeroes
    // rather than as a default sight radius — see UnitDef.hpp.
    if (const lua::Value* intel = parsed->path("Intel")) {
        def.visionRadiusElmos = numberOr(*intel, "VisionRadius", 0.0f) * scmap::kElmosPerOgrid;
        def.waterVisionRadiusElmos =
            numberOr(*intel, "WaterVisionRadius", 0.0f) * scmap::kElmosPerOgrid;
        def.radarRadiusElmos = numberOr(*intel, "RadarRadius", 0.0f) * scmap::kElmosPerOgrid;
        def.sonarRadiusElmos = numberOr(*intel, "SonarRadius", 0.0f) * scmap::kElmosPerOgrid;
        def.omniRadiusElmos = numberOr(*intel, "OmniRadius", 0.0f) * scmap::kElmosPerOgrid;

        // The flags, which are not radii and are not scaled. See UnitDef.hpp on why a
        // stealthed unit is absent from a sense rather than harder to find in it.
        def.radarStealth = flagAt(*intel, "RadarStealth");
        def.sonarStealth = flagAt(*intel, "SonarStealth");
        def.cloak = flagAt(*intel, "Cloak");
        def.freeIntel = flagAt(*intel, "FreeIntel");

        // The FIELDS and the jammer — the "acts on others" half of the intel table.
        def.radarStealthFieldRadiusElmos =
            numberOr(*intel, "RadarStealthFieldRadius", 0.0f) * scmap::kElmosPerOgrid;
        def.sonarStealthFieldRadiusElmos =
            numberOr(*intel, "SonarStealthFieldRadius", 0.0f) * scmap::kElmosPerOgrid;
        // `JamRadius` is a {Min, Max} TABLE, unlike every other radius here, and each
        // fake blip draws a uniform magnitude inside it (`C-278`). Both bounds are read;
        // every retail pair is equal, so the range only diverges under mods. `JammerBlips`
        // is a count, not a radius, and is not scaled.
        if (const lua::Value* jam = intel->find("JamRadius")) {
            def.jamRadiusMinElmos = numberOr(*jam, "Min", 0.0f) * scmap::kElmosPerOgrid;
            def.jamRadiusElmos = numberOr(*jam, "Max", 0.0f) * scmap::kElmosPerOgrid;
        }
        def.jammerBlips =
            static_cast<int>(numberOr(*intel, "JammerBlips", 0.0f));
    }

    // --- guard scan --------------------------------------------------------
    //
    // Ogrids to elmos, like every sibling range. `AI.GuardScanRadius` is how far a
    // guarding unit looks for something to attack (`C-183`'s ATTACK branch); the
    // neighbouring `AI.GuardReturnRadius` is deliberately unread — retail never reads
    // it either, and parsing it would be a divergence dressed as fidelity.
    if (const lua::Value* ai = parsed->path("AI")) {
        def.guardScanRadiusElmos =
            sim::fxFromFloat(numberOr(*ai, "GuardScanRadius", 0.0f) * scmap::kElmosPerOgrid);
        // The air-staging pair (`C-183` refuel rung, `C-223` rate): the pad's reach
        // and the multiple of the mover's drain rate a docked aircraft refuels at.
        def.stagingScanRadiusElmos =
            sim::fxFromFloat(numberOr(*ai, "StagingPlatformScanRadius", 0.0f)
                             * scmap::kElmosPerOgrid);
        def.refuelingMultiplier = numberOr(*ai, "RefuelingMultiplier", 0.0f);
        def.guardFormationName =
            std::string{ai->stringAt("GuardFormationName").value_or("")};
    }

    // --- winged flight -------------------------------------------------------
    //
    // The `Air` control block (`C-221`). Read for flyers only; ground units keep zeroes
    // and the mover never consults these for them. Seconds and per-second floats stay
    // authored here — the sim converts once at spawn.
    // Both winged flight and RULEUMT_Hover use the authored height above the surface.
    def.elevationElmos = numberOr(*physics, "Elevation", 0.0f) * scmap::kElmosPerOgrid;
    // The same field with RETAIL's default (`C-321`): `UnitWeapon::CanFire`
    // reads `Physics.Elevation` as authored-or-−10000 ogrids, so a unit stating
    // nothing is always "above" its datum. The mover's copy above keeps zero —
    // it means "no authored clearance", not "datum at the bottom of the world".
    def.waterGateElevationElmos =
        numberOr(*physics, "Elevation", -10000.0f) * scmap::kElmosPerOgrid;
    // `AutoSurfaceToAttack` (`C-203`): the Dive toggle's auto-surface mode. A
    // root-level key no shipped unit states; retail's reader was never found,
    // so the constructor default (off) stands either way.
    def.autoSurfaceToAttack = flagAt(*parsed, "AutoSurfaceToAttack");
    def.layerChangeOffsetElmos =
        numberOr(*physics, "LayerChangeOffsetHeight", 0.0f) * scmap::kElmosPerOgrid;
    def.diveSurfaceSpeedElmosPerSecond =
        numberOr(*physics, "DiveSurfaceSpeed", 1.0f) * scmap::kElmosPerOgrid;
    if (const lua::Value* airBlock = parsed->path("Air")) {
        def.airKMove = numberOr(*airBlock, "KMove", 0.0f);
        def.airKMoveDamping = numberOr(*airBlock, "KMoveDamping", 0.0f);
        def.airKLift = numberOr(*airBlock, "KLift", 0.0f);
        def.airKLiftDamping = numberOr(*airBlock, "KLiftDamping", 0.0f);
        // `FlyInWater` (`C-327`): whether an Air-layer unit may fire while
        // below its water-gate datum — retail's hard `CanFire` reject at
        // `0x6db822`. No shipped unit states it; false is the honest default.
        def.airFlyInWater = flagAt(*airBlock, "FlyInWater");
        def.airLiftFactor = numberOr(*airBlock, "LiftFactor", 0.0f);
        def.airWinged = flagAt(*airBlock, "Winged");
        // Defaults recovered from 0x00525a00; schema at 0x00527a40.
        def.airTurnSpeed = std::max(0.0f, numberOr(*airBlock, "TurnSpeed", 1.0f));
        def.airCombatTurnSpeed = std::max(0.0f, numberOr(*airBlock, "CombatTurnSpeed", 1.0f));
        def.airKTurn = std::max(0.0f, numberOr(*airBlock, "KTurn", 3.0f));
        def.airKTurnDamping = std::max(0.0f, numberOr(*airBlock, "KTurnDamping", 3.0f));
        def.airKRoll = std::max(0.0f, numberOr(*airBlock, "KRoll", 0.0f));
        def.airBankFactor = std::max(0.0f, numberOr(*airBlock, "BankFactor", 0.0f));
        // `KRollDamping` (`C-244`, `Air+0x5c`, schema `0x00527ca0`): the roll
        // axis damping. Authored on all 36 winged flyers (1 on 22 incl. the
        // UEA0102 fighter, 2 on ten, 4 on four); absent on all fifteen
        // non-winged flyers, which default to 0.
        def.airKRollDamping = std::max(0.0f, numberOr(*airBlock, "KRollDamping", 0.0f));
        def.airCirclingTurnMult = std::max(0.0f, numberOr(*airBlock, "CirclingTurnMult", 1.0f));
        def.airTightTurnMultiplier = std::max(0.0f, numberOr(*airBlock, "TightTurnMultiplier", 1.0f));
        def.airBreakOffTrigger = std::max(0.0f, numberOr(*airBlock, "BreakOffTrigger", 0.0f)) * scmap::kElmosPerOgrid;
        def.airBreakOffDistance = std::max(0.0f, numberOr(*airBlock, "BreakOffDistance", 0.0f)) * scmap::kElmosPerOgrid;
        def.airRandomBreakOffMultiplier = std::max(0.0f, numberOr(*airBlock, "RandomBreakOffDistanceMult", 1.5f));
        def.airSustainedThresholdSec = std::max(0.0f, numberOr(*airBlock, "SustainedTurnThreshold", 10.0f));
        def.airMinChangeSec = std::max(0.0f, numberOr(*airBlock, "RandomMinChangeCombatStateTime", 3.0f));
        def.airMaxChangeSec = std::max(0.0f, numberOr(*airBlock, "RandomMaxChangeCombatStateTime", 6.0f));
        def.airBreakOffNearTarget = flagAt(*airBlock, "BreakOffIfNearNewTarget");
        // `HoverOverAttack` (`C-412`, `Air+0x79`, schema `0x00527d5c`): the CZAR-style
        // hover-attack flag — only the UAA0310 CZAR states it, false otherwise.
        def.airHoverOverAttack = flagAt(*airBlock, "HoverOverAttack");
        // Retail derives a missing MinAirspeed from MaxAirspeed before publishing the
        // blueprint (`C-217`). Both Air speeds are ogrids/s.
        def.airMinSpeedElmosPerSecond =
            numberOr(*airBlock, "MinAirspeed",
                     numberOr(*airBlock, "MaxAirspeed", numberOr(*physics, "MaxSpeed", 0.0f)))
            * scmap::kElmosPerOgrid;
        // Ogrids to elmos, like every other length in this file (`C-221` reads it from
        // `Physics`, but only a flyer consults it, so it rides with the block). `C-218`:
        // `AttackElevation` falls back to `Elevation` when the file omits the first. A
        // unit that states only its cruise height is a unit whose attack altitude IS its
        // cruise altitude; the combat state machine would otherwise guess zero.
        def.airAttackElevationElmos =
            numberOr(*physics, "AttackElevation",
                     numberOr(*physics, "Elevation", 0.0f))
            * scmap::kElmosPerOgrid;
        // `C-218`: `Air.StartTurnDistance` (changelog 2026-02-14-3830 and the dozen units
        // around it at `Air.StartTurnDistance = 5`/10/15). An absent key derives as
        // `SizeZ x 3` (fa-exe-analysis-plan.md `C-218 (6)`), in ogrids: the distance
        // a flyer needs to line up scales with the hull length. Kept here in raw
        // ogrid form so the field's ogrid-ness is a property of the loader, not a
        // hidden conversion. DAA0206 (the Mercy, SizeZ = 1.4) derives 4.2.
        def.startTurnDistanceElmos = numberOr(*airBlock, "StartTurnDistance", 0.0f);
        if (airBlock->find("StartTurnDistance") == nullptr) {
            def.startTurnDistanceElmos =
                numberOr(*parsed, "SizeZ", 0.0f) * 3.0f;
        }
        def.startTurnDistanceElmos *= scmap::kElmosPerOgrid;
        def.airAutoLandTimeSec = numberOr(*airBlock, "AutoLandTime", 0.0f);
        def.airFuelUseTimeSec = numberOr(*airBlock, "FuelUseTime", 0.0f);
        def.airFuelRechargeRatePerSec = numberOr(*physics, "FuelRechargeRate", 0.0f);
        // `C-224`, `Air+0x8c`: seconds of lead a bomb-drop weapon applies to a
        // moving ground target. Seconds, not ogrids — the only Air key that is
        // a duration rather than a length or a rate.
        def.airPredictAheadForBombDropSec =
            std::max(0.0f, numberOr(*airBlock, "PredictAheadForBombDrop", 0.0f));
    }
    // `C-218`: `Physics.CatchUpAcc` (`UnitBlueprint.lua:1112-1113`) — elmos-per-tick² a
    // lagging mover applies to close a drifting target. Lives on `Physics`, NOT on `Air`,
    // so it is read once for the whole blueprint whether or not a flyer is present —
    // a naval chase uses the same field the way an aerial one does. An absent key
    // derives as `max(MaxAcceleration, MaxBrake)` (fa-exe-analysis-plan.md `C-218
    // (6)`), in ogrids/s^2: the closing effort scales with the hull's own accel
    // limits. UEL0201 (`MaxAcceleration = MaxBrake = 3.4`) derives 3.4.
    def.catchUpAcc = numberOr(*physics, "CatchUpAcc", 0.0f);
    if (physics->find("CatchUpAcc") == nullptr) {
        def.catchUpAcc = std::max(numberOr(*physics, "MaxAcceleration", 0.0f),
                                  numberOr(*physics, "MaxBrake", 0.0f));
    }

    // --- size --------------------------------------------------------------
    //
    // `SizeX`/`SizeY`/`SizeZ` sit at the file's ROOT, not under `Footprint`, and
    // all 568 state them. They are the collision box in ogrids and they are
    // fractional — a medium tank is 0.7 x 0.9 — so the radius keeps that
    // precision rather than being rounded into squares.
    const float sizeX = numberOr(*parsed, "SizeX", 0.0f);
    const float sizeZ = numberOr(*parsed, "SizeZ", 0.0f);
    // `C-244`: the air controller's cargo ratio divides by `SizeX × SizeY ×
    // SizeZ × AverageDensity` — the blueprint's mass figure. `AverageDensity`
    // is a root key defaulting to 0.49 t/m³ (schema `0x0051942a`); only 18
    // units author it, all transports. The product's absolute scale cancels
    // inside the `(own + cargo) / own` ratio, so ogrid³ × t/m³ is kept as-is.
    def.unitMass = sizeX * numberOr(*parsed, "SizeY", 0.0f) * sizeZ
        * numberOr(*parsed, "AverageDensity", 0.49f);
    def.collisionRadiusElmos = 0.5f * std::max(sizeX, sizeZ) * scmap::kElmosPerOgrid;
    // The vertical axis the radius above throws away. Kept for sight: an eye is on top of the
    // unit and the sight model was reading the ground under it. See `UnitDef::sizeYElmos`.
    def.sizeYElmos = numberOr(*parsed, "SizeY", 0.0f) * scmap::kElmosPerOgrid;
    // The plan axes `collisionRadiusElmos` discards and the `GetRandomOffset`
    // lift: retail `lua/Unit.lua` scales the target's `SizeX/SizeZ` box and
    // adds `CollisionOffsetY` (URL0107: 0.15 ogrids). Ogrids to elmos like
    // every other length.
    def.sizeXElmos = sizeX * scmap::kElmosPerOgrid;
    def.sizeZElmos = sizeZ * scmap::kElmosPerOgrid;
    def.collisionOffsetYElmos =
        numberOr(*parsed, "CollisionOffsetY", 0.0f) * scmap::kElmosPerOgrid;

    // `C-265`: a spawned unit's self-destruct timer — the Othuy's 30 s.
    def.lifetimeSeconds = numberOr(*parsed, "Lifetime", 0.0f);
    // The mesh's height falls back to the collision box when `Physics.MeshExtentsY` is absent,
    // and never below it: a unit whose stated extents are smaller than its own collision box is
    // content contradicting itself, and the larger figure is the safer one for a reveal that
    // would otherwise finish early and leave a roof floating.
    def.meshHeightElmos = std::max(def.meshHeightElmos, def.sizeYElmos);

    // The BUILD footprint is a separate, whole-square field, and only 363 of the
    // 568 have one — essentially the structures, which are what occupies a grid.
    // A zero has the same meaning as absence: retail's byte fields start at zero and
    // `REntityBlueprint::OnInitBlueprint` replaces either case with ceil(top-level Size).
    // This is native behavior recovered at 0x00518B60 (C-109), not a loader fallback guess.
    const lua::Value* footprint = parsed->path("Footprint");
    const auto squaresFrom = [](float ogrids) {
        return static_cast<int>(std::ceil(ogrids));
    };
    const auto footprintOrSize = [footprint, &squaresFrom](std::string_view key, float size) {
        const std::optional<double> stated =
            footprint != nullptr ? footprint->numberAt(key) : std::nullopt;
        return stated && *stated != 0.0 ? squaresFrom(static_cast<float>(*stated))
                                       : squaresFrom(size);
    };
    def.footprintSquaresX = footprintOrSize("SizeX", sizeX);
    def.footprintSquaresZ = footprintOrSize("SizeZ", sizeZ);
    // `Footprint.MinWaterDepth` — the naval structure's authored draft, in ogrids
    // like the rest of the block. Mobile hulls state theirs as `Physics.Elevation`
    // instead; `moveDefFor` takes the larger of the two.
    if (footprint != nullptr) {
        def.minWaterDepthElmos =
            numberOr(*footprint, "MinWaterDepth", 0.0f) * scmap::kElmosPerOgrid;
        // `C-219` (`ComputeDerivedQuantities` at `0x00525D60`, table at `0x00FB8B9C`):
        // `Footprint.OccupancyCaps = layerTable[MotionType]` — a unit's pathable
        // layer set is derived, not authored (0 of the 568 shipped units state the
        // key). An authored value still wins, including an explicit zero (crystal:
        // occupies no layer); only absence derives, from the MaxSpeed-gated class.
        // Bits per `C-202` LAYER semantics: Land 1, Seabed 2, Sub 4, Water 8, Air 0x10.
        if (const std::optional<double> caps = footprint->numberAt("OccupancyCaps")) {
            def.occupancyCaps = static_cast<int>(*caps);
        } else {
            def.occupancyCaps = unitdef::occupancyCapsFor(def.motion);
        }
    } else {
        // `C-219`: no `Footprint` block at all is the same absence — retail's pass
        // still writes `layerTable[MotionType]`.
        def.occupancyCaps = unitdef::occupancyCapsFor(def.motion);
    }
    // `C-218`: `AltFootprint` (entity schema `EntityBlueprint.lua:5`,
    // `Sim/Unit.lua:128-131`, `Unit:ForceAltFootprint(state)`). Same shape as the
    // regular `Footprint`, kept in its own struct so the runtime toggle has a
    // choice.
    // `C-218` site (2) (`0x00525D77`): the entire `AltFootprint` struct is
    // overwritten by `Footprint` whenever `Physics.AltMotionType` is absent.
    // The alt table only survives when the file also states the alternate
    // motion class; without it retail reads the regular footprint twice.
    const bool hasAltMotion = physics->stringAt("AltMotionType").has_value();
    if (const lua::Value* altFootprint = parsed->path("AltFootprint")) {
        if (hasAltMotion) {
            def.hasAltFootprint = true;
            def.altFootprint.squaresX = squaresFrom(numberOr(*altFootprint, "SizeX", 0.0f));
            def.altFootprint.squaresZ = squaresFrom(numberOr(*altFootprint, "SizeZ", 0.0f));
            def.altFootprint.maxSlopeDegrees = numberOr(*altFootprint, "MaxSlope", 0.0f);
            def.altFootprint.minWaterDepthElmos =
                numberOr(*altFootprint, "MinWaterDepth", 0.0f) * scmap::kElmosPerOgrid;
            if (const std::optional<double> caps = altFootprint->numberAt("OccupancyCaps")) {
                def.altFootprint.occupancyCaps = static_cast<int>(*caps);
            }
        } else {
            def.hasAltFootprint = false;
            def.altFootprint.squaresX = def.footprintSquaresX;
            def.altFootprint.squaresZ = def.footprintSquaresZ;
            def.altFootprint.maxSlopeDegrees = def.maxSlopeDegrees;
            def.altFootprint.minWaterDepthElmos = def.minWaterDepthElmos;
            def.altFootprint.occupancyCaps = def.occupancyCaps;
        }
    }

    // Retail then raises an omitted or undersized skirt to the footprint and turns its
    // lower-corner offset into a rectangle centre. Keeping the derived centre means the sim
    // need not know which blueprint family authored the geometry.
    def.skirtSquaresX = std::max(def.skirtSquaresX,
                                 static_cast<float>(def.footprintSquaresX));
    def.skirtSquaresZ = std::max(def.skirtSquaresZ,
                                 static_cast<float>(def.footprintSquaresZ));
    def.skirtCentreOffsetSquaresX =
        0.5f * (def.skirtSquaresX - static_cast<float>(def.footprintSquaresX)) + skirtOffsetX;
    def.skirtCentreOffsetSquaresZ =
        0.5f * (def.skirtSquaresZ - static_cast<float>(def.footprintSquaresZ)) + skirtOffsetZ;

    // --- economy -----------------------------------------------------------
    if (const lua::Value* economy = parsed->path("Economy")) {
        def.buildCostMass = sim::magFromFloat(numberOr(*economy, "BuildCostMass", 0.0f));
        def.buildCostEnergy = sim::magFromFloat(numberOr(*economy, "BuildCostEnergy", 0.0f));
        def.buildTime = sim::magFromFloat(numberOr(*economy, "BuildTime", 0.0f));
        def.buildTimeSpecified = economy->numberAt("BuildTime").has_value();
        def.buildRate = numberOr(*economy, "BuildRate", 0.0f);
        def.producesMassPerSecond = numberOr(*economy, "ProductionPerSecondMass", 0.0f);
        def.producesEnergyPerSecond = numberOr(*economy, "ProductionPerSecondEnergy", 0.0f);
        // `C-263`: the Paragon's deficit-covering caps. `MaxMass`/`MaxEnergy`
        // appear on no other shipped blueprint, so their presence is also the
        // marker that this type's production is dynamic rather than static.
        def.economyMaxMassPerSecond = numberOr(*economy, "MaxMass", 0.0f);
        def.economyMaxEnergyPerSecond = numberOr(*economy, "MaxEnergy", 0.0f);
        def.upkeepEnergyPerSecond =
            numberOr(*economy, "MaintenanceConsumptionPerSecondEnergy", 0.0f);
        def.storageMass = sim::magFromFloat(numberOr(*economy, "StorageMass", 0.0f));
        def.storageEnergy = sim::magFromFloat(numberOr(*economy, "StorageEnergy", 0.0f));

        // Build, repair and reclaim all share this reach. Ogrids to elmos; the default of 5
        // is the engine's own (`blueprints-units.lua:250` writes the fallback out), and only
        // 10 of 568 blueprints override it.
        def.buildDistanceElmos =
            numberOr(*economy, "MaxBuildDistance", 5.0f) * scmap::kElmosPerOgrid;

        // The build tree's raw material. A list of strings, each an AND of space-separated
        // tags; the list is an OR. Parsed into terms here and resolved against the whole unit
        // set later — see `core/unit/BuildTree.hpp`.
        if (const lua::Value* buildable = economy->find("BuildableCategory")) {
            for (const lua::Value& entry : buildable->items) {
                unitdef::CategoryTerm term = unitdef::parseCategoryTerm(entry.text);
                if (!term.empty()) {
                    def.buildableCategory.push_back(std::move(term));
                }
            }
        }

        // `C-192`: the sacrifice multiplier — what a sacrificing builder pays
        // the target, as a fraction of the BUILDER's own cost. Only the four
        // Aeon sacrifice units state it (0.6); zero means no sacrifice.
        def.sacrificeMassMult = numberOr(*economy, "SacrificeMassMult", 0.0f);
        def.sacrificeEnergyMult = numberOr(*economy, "SacrificeEnergyMult", 0.0f);

        // `C-148`: blueprint ids whose wrecks grant a rebuild head start.
        if (const lua::Value* rebuild = economy->find("RebuildBonusIds")) {
            for (const lua::Value& entry : rebuild->items) {
                if (const auto id = entry.asString(); id && !id->empty()) {
                    def.rebuildBonusIds.emplace_back(*id);
                }
            }
        }

        // `C-261`: the unit a construction egg produces on completion.
        if (const auto buildUnit = economy->stringAt("BuildUnit")) {
            def.economyBuildUnit = *buildUnit;
        }
    }

    // --- wreckage ----------------------------------------------------------
    //
    // AFTER the economy block, because the wreck's worth is `BuildCost* × *Mult`
    // (`Unit.lua:1769-1770`) and the costs have to be read first. No Wreckage table means
    // no wreck at all (`Unit.lua:1762-1765`) — the ACUs and the walls — so the multipliers
    // default to zero, not to the corpus's 0.9.
    if (const lua::Value* wreckage = parsed->path("Wreckage")) {
        const lua::Value* economy = parsed->path("Economy");
        const float costMass =
            economy != nullptr ? numberOr(*economy, "BuildCostMass", 0.0f) : 0.0f;
        const float costEnergy =
            economy != nullptr ? numberOr(*economy, "BuildCostEnergy", 0.0f) : 0.0f;
        def.wreckMass =
            sim::magFromFloat(costMass * numberOr(*wreckage, "MassMult", 0.0f));
        def.wreckEnergy =
            sim::magFromFloat(costEnergy * numberOr(*wreckage, "EnergyMult", 0.0f));
        const lua::Value* defense = parsed->path("Defense");
        const float maximumHealth =
            defense != nullptr ? numberOr(*defense, "MaxHealth", 0.0f) : 0.0f;
        def.wreckHealth =
            sim::magFromFloat(maximumHealth * numberOr(*wreckage, "HealthMult", 1.0f));

        // FA Prop.lua:153-162 divides the work budget by 10 before the native task multiplies
        // it back by 10, so these inverses leave 10 / ReclaimTimeMultiplier. The 10 belongs to
        // FA's formula, not to our clock.
        const float timeMult = numberOr(*wreckage, "ReclaimTimeMultiplier", 1.0f);
        if (timeMult > 0.0f) {
            def.reclaimPerBuildRate = sim::fxFromFloat(10.0f / timeMult);
        }
    }

    // Upgrade-conditional additions, recorded and not applied (07 §4.3). They live under
    // `Enhancements`, one per upgrade, each a bare string rather than a list — so this walks
    // the enhancement table rather than reading one field.
    if (const lua::Value* enhancements = parsed->path("Enhancements")) {
        for (const lua::Field& upgrade : enhancements->fields) {
            if (upgrade.value.find("BuildTime")) {
                const auto mass = upgrade.value.numberAt("BuildCostMass");
                const auto energy = upgrade.value.numberAt("BuildCostEnergy");
                const auto time = upgrade.value.numberAt("BuildTime");
                const auto slot = upgrade.value.stringAt("Slot");
                if (!mass || !energy || !time || !slot || slot->empty()
                    || !std::isfinite(*mass) || !std::isfinite(*energy) || !std::isfinite(*time)
                    || *mass < 0 || *energy < 0 || *time <= 0) {
                    return std::unexpected(lua::ParseError{
                        "invalid enhancement costs, work time or slot: " + upgrade.key, 0});
                }
                unitdef::EnhancementSpec spec{
                    .name = upgrade.key,
                    .slot = std::string(*slot),
                    .prerequisite = std::string(upgrade.value.stringAt("Prerequisite").value_or("")),
                    .buildCostMass = sim::magFromFloat(static_cast<float>(*mass)),
                    .buildCostEnergy = sim::magFromFloat(static_cast<float>(*energy)),
                    .buildTime = sim::fxFromFloat(static_cast<float>(*time)),
                    .parameters = upgrade.value,
                };
                if (const auto* removals = upgrade.value.find("RemoveEnhancements")) {
                    for (const auto& removal : removals->items) {
                        if (const auto name = removal.asString()) spec.removes.emplace_back(*name);
                    }
                }
                def.enhancements.push_back(std::move(spec));
            }
            if (const lua::Value* adds = upgrade.value.find("BuildableCategoryAdds")) {
                unitdef::CategoryTerm term = unitdef::parseCategoryTerm(adds->text);
                if (!term.empty()) {
                    def.buildableCategoryAdds.push_back(std::move(term));
                }
            }
        }
    }

    // --- categories --------------------------------------------------------
    //
    // A Lua ARRAY of strings at the top level. Everything this engine classifies above the
    // sim is derived from these (`core/unit/Role.hpp`), so they are read for every unit
    // rather than behind a check — 568 of 568 declare some.
    if (const lua::Value* categories = parsed->path("Categories")) {
        def.categories.reserve(categories->items.size());
        for (const lua::Value& entry : categories->items) {
            if (!entry.text.empty()) {
                def.categories.emplace_back(entry.text);
            }
        }
        // Sorted and deduplicated, which is what makes `hasCategory` a binary search. The
        // corpus does repeat a tag occasionally, and a duplicate would only waste a compare.
        std::sort(def.categories.begin(), def.categories.end());
        def.categories.erase(std::unique(def.categories.begin(), def.categories.end()),
                             def.categories.end());
    }

    // --- weapons -----------------------------------------------------------
    //
    // A Lua ARRAY, so the entries are positional. 247 of the 568 units carry one;
    // `Weapon::fires()` is what decides which entries are guns, because 99 of the 494
    // are a unit's own death explosion.
    if (const lua::Value* weapons = parsed->path("Weapon")) {
        def.weapons = unitdef::weaponsFrom(*weapons, def.motion == unitdef::MotionType::Air);
    }

    // A weapon whose Label names one of the unit's own enhancements is the script-gated
    // shape: the blueprint omits `EnabledByEnhancement` because the unit's Lua does it —
    // `SetWeaponEnabledByLabel('Missile', false)` in OnCreate, re-enabled by the
    // enhancement's install handler (XSL0001, XSL0301; UAL0001's ChronoDampener likewise).
    // The flag here stands in for that script line: no silo record, no auto-fire, until
    // an enhancement exists that turns it on.
    for (unitdef::Weapon& weapon : def.weapons) {
        if (weapon.enabledByEnhancement || weapon.label.empty()) {
            continue;
        }
        weapon.enabledByEnhancement = std::ranges::any_of(
            def.enhancements, [&weapon](const unitdef::EnhancementSpec& spec) {
                return spec.name == weapon.label;
            });
    }

    // --- transport ---------------------------------------------------------
    //
    // The `Transport` block. On a carrier (`TRANSPORTATION`) `TransportClass` is
    // the attach-slot capacity; on cargo it is the size class it occupies. The
    // cost table is `ClassNAttachSize` per cargo class, or `ClassGenericUpTo`
    // for the one-unit carriers (UEA0203) that take anything small enough.
    if (const lua::Value* transport = parsed->path("Transport")) {
        const auto integer = [transport](std::string_view key) {
            const std::optional<double> value = transport->numberAt(key);
            return value ? static_cast<int>(*value) : 0;
        };
        def.transport.transportClass = integer("TransportClass");
        def.transport.class2AttachSize = integer("Class2AttachSize");
        def.transport.class3AttachSize = integer("Class3AttachSize");
        def.transport.class4AttachSize = integer("Class4AttachSize");
        def.transport.classGenericUpTo = integer("ClassGenericUpTo");
        def.transport.dockingSlots = integer("DockingSlots");
        // `C-225`: the carrier's internal storage pool — `(stored + reserved)
        // < StorageSlots` is the whole capacity check; no class matching, no
        // bone machinery. Distinct from `DockingSlots`, which is dead code.
        def.transport.storageSlots = integer("StorageSlots");
        const auto flag = [transport](std::string_view key) {
            const lua::Value* value = transport->find(key);
            return value != nullptr && value->asBoolean().value_or(false);
        };
        def.transport.airClass = flag("AirClass");
        def.transport.canFireFromTransport = flag("CanFireFromTransport");
    }

    // --- veterancy ---------------------------------------------------------
    //
    // A TOP-LEVEL section, not part of `Defense`, and stated by 193 of the 568 shipped units.
    // Read one level at a time and only overriding the ones present, so a blueprint listing
    // three levels keeps the default for the other two rather than zeroing them —
    // `Unit.lua` sizes its ladder with `table.getsize`, which counts what is there.
    if (const lua::Value* veteran = parsed->path("Veteran")) {
        for (std::size_t level = 0; level < def.veterancyKills.size(); ++level) {
            const std::string key = "Level" + std::to_string(level + 1);
            const float kills = numberOr(*veteran, key, 0.0f);
            if (kills > 0.0f) {
                def.veterancyKills[level] = static_cast<int>(kills);
            }
        }
    }

    // `Buffs.Regen` REPLACES the default regeneration ladder rather than adding to it: both
    // the default `VeterancyRegen<L>` buff and the blueprint-derived one carry
    // `BuffType = 'VETERANCYREGEN'` with `Stacks = 'REPLACE'`, so the later one wins.
    // `Regen` is the only buff kind any shipped blueprint overrides.
    if (const lua::Value* buffs = parsed->path("Buffs")) {
        if (const lua::Value* regen = buffs->find("Regen"); regen != nullptr) {
            for (std::size_t level = 0; level < def.veterancyRegenPerSecond.size(); ++level) {
                const std::string key = "Level" + std::to_string(level + 1);
                const float perSecond = numberOr(*regen, key, -1.0f);
                if (perSecond >= 0.0f) {
                    def.veterancyRegenPerSecond[level] = static_cast<int>(perSecond);
                }
            }
        }
    }

    // --- the rest ----------------------------------------------------------
    if (const lua::Value* defense = parsed->path("Defense")) {
        def.health = sim::magFromFloat(numberOr(*defense, "MaxHealth", 0.0f));
        // AUTHORED PER SECOND, like every other rate a blueprint states, and converted to
        // per-tick once in `sim::UnitCatalog` (PLAN2.md §5.1). Most units state 0 and simply
        // do not heal; the regenerating ones are mainly the ACUs and the Cybran hulls.
        def.regenPerSecond = numberOr(*defense, "RegenRate", 0.0f);
        // Kept as the string the file says. `UnitDef::armorType` explains why it is not an
        // `ArmorClass` here; the short version is that resolving it needs a registry, and a
        // parser that needs a registry cannot be called with a Lua table and nothing else.
        def.armorType = std::string{defense->stringAt("ArmorType").value_or("")};
        // `Defense.AntiMissile = {Radius, RedirectRateOfFire}` on the one unit that carries
        // it (URL0303, `C-088`): a missile redirector, not a weapon. Radius is ogrids like
        // every sibling range; the rate is shots per second.
        if (const lua::Value* antiMissile = defense->find("AntiMissile")) {
            def.antiMissileRadiusElmos = sim::fxFromFloat(
                std::max(0.0f, numberOr(*antiMissile, "Radius", 0.0f))
                * scmap::kElmosPerOgrid);
            def.antiMissileRatePerSecond =
                std::max(0.0f, numberOr(*antiMissile, "RedirectRateOfFire", 0.0f));
        }

        if (const lua::Value* shield = defense->find("Shield");
            shield != nullptr && shield->isTable()) {
            const auto flag = [shield](std::string_view key) {
                const lua::Value* value = shield->find(key);
                return value != nullptr && value->asBoolean().value_or(false);
            };
            // PersonalBubble shelters only its owner and TransportShield rides
            // transports (see ShieldSpec); both parse as ordinary shields with
            // their flags recorded. Retail's original UnitShield, however, is an
            // ordinary shield entity whose coverage primitive is an attached box
            // (`shield.lua:420-477`).
            const bool personal = flag("PersonalShield");
            def.shield.personalBubble = flag("PersonalBubble");
            def.shield.transportShield = flag("TransportShield");
            def.shield.passOverkillDamage = flag("PassOverkillDamage");
            def.shield.maximum =
                sim::magFromFloat(numberOr(*shield, "ShieldMaxHealth", 0.0f));
            def.shield.verticalOffsetElmos = sim::fxFromFloat(
                numberOr(*shield, "ShieldVerticalOffset", 0.0f)
                * scmap::kElmosPerOgrid);
            if (personal) {
                def.shield.shape = unitdef::ShieldShape::Box;
                for (std::size_t axis = 0; axis < 3; ++axis) {
                    static constexpr std::string_view kSize[] = {
                        "CollisionSizeX", "CollisionSizeY", "CollisionSizeZ"};
                    static constexpr std::string_view kCentre[] = {
                        "CollisionCenterX", "CollisionCenterY", "CollisionCenterZ"};
                    def.shield.boxHalfExtentsElmos[axis] = sim::fxFromFloat(
                        numberOr(*shield, kSize[axis], 1.0f)
                        * scmap::kElmosPerOgrid * 0.5f);
                    def.shield.collisionCenterElmos[axis] = sim::fxFromFloat(
                        numberOr(*shield, kCentre[axis], 0.0f)
                        * scmap::kElmosPerOgrid);
                }
            } else {
                def.shield.radiusElmos = sim::fxFromFloat(
                    numberOr(*shield, "ShieldSize", 0.0f)
                    * scmap::kElmosPerOgrid * 0.5f);
            }
            def.shield.regenPerSecond = numberOr(*shield, "ShieldRegenRate", 0.0f);
            def.shield.regenDelay = unitdef::faWaitSeconds(
                sim::seconds(numberOr(*shield, "ShieldRegenStartTime", 0.0f)));
            def.shield.rechargeDelay = unitdef::faWaitSeconds(sim::seconds(std::max(
                numberOr(*shield, "ShieldRechargeTime", 0.0f),
                numberOr(*shield, "ShieldEnergyDrainRechargeTime", 0.0f))));
        }

        // The threat estimates, for the AI (UnitDef's threat note).
        def.surfaceThreat = numberOr(*defense, "SurfaceThreatLevel", 0.0f);
        def.airThreat = numberOr(*defense, "AirThreatLevel", 0.0f);
        def.subThreat = numberOr(*defense, "SubThreatLevel", 0.0f);
        def.economyThreat = numberOr(*defense, "EconomyThreatLevel", 0.0f);
    }

    // --- display -----------------------------------------------------------
    //
    // `modelPath` holds what the file SAYS, unresolved, exactly as it holds BAR's
    // `objectname` — so it is `MeshName` when there is one and empty when the
    // mesh is found by convention instead. `resolveMesh` turns either into a path.
    if (const lua::Value* display = parsed->path("Display")) {
        // Scale, in the same place a prop states it. 567 of 568 say so; the one
        // that does not keeps the default of 1, which is what "no scaling stated"
        // means. Two state ZERO, which is faithfully a mesh scaled to nothing —
        // they are unused Seraphim civilian entries, and inventing a 1 for them
        // would be inventing content.
        def.meshToElmos = numberOr(*display, "UniformScale", 1.0f) * scmap::kElmosPerOgrid;

        if (def.canFly) {
            // Some blueprints name the same nozzle in both exhaust lists.
            const auto addBones = [&](const lua::Value* bones, bool contrail) {
                if (!bones) return;
                for (const auto& bone : bones->items) {
                    if (bone.text.empty()) continue;
                    const auto duplicate = [&](const auto& marker) {
                        return marker.bone == bone.text && marker.contrail == contrail;
                    };
                    if (std::ranges::none_of(def.aircraftEmitters, duplicate))
                        def.aircraftEmitters.push_back({bone.text, contrail, std::nullopt});
                }
            };
            addBones(display->path("MovementEffects", "BeamExhaust", "Bones"), false);
            if (const auto* effects = display->path("MovementEffects", "Air", "Effects")) {
                for (const auto& effect : effects->items) {
                    if (effect.stringAt("Type").value_or("").contains("Exhaust"))
                        addBones(effect.find("Bones"), false);
                }
            }
            addBones(display->path("MovementEffects", "Air", "Contrails", "Bones"), true);
        }

        // The walk clip is DECLARED, not discovered: bots whose cycles are
        // numbered (`uel0001_a001.sca`) are invisible to a name scan, which is
        // why this field exists at all.
        def.animationWalk =
            std::string{display->stringAt("AnimationWalk").value_or("")};
        def.animationWalkRate = numberOr(*display, "AnimationWalkRate", 1.0f);

        if (const lua::Value* lods = display->path("Mesh", "LODs");
            lods != nullptr && !lods->items.empty()) {
            if (const std::optional<std::string_view> named = lods->items.front().stringAt("MeshName")) {
                def.modelPath = std::string{*named};
            }
            def.lodCutoff = numberOr(lods->items.front(), "LODCutoff", 0.0f);
            if (const auto* treads = display->path("MovementEffects", "Land", "Treads");
                treads && flagAt(*treads, "ScrollTreads")) {
                const float rate = numberOr(*treads, "ScrollMultiplier", 1.0f)
                                   / scmap::kElmosPerOgrid;
                const auto count = std::min(lods->items.size(), def.treadCyclesPerElmo.size());
                for (std::size_t i = 0; i < count; ++i) {
                    if (flagAt(lods->items[i], "Scrolling")) def.treadCyclesPerElmo[i] = rate;
                }
            }
            // Retail's faction-shader pick lives on EVERY LOD entry (XSL0101_unit.bp:
            // each names `ShaderName = 'Seraphim'` beside its `LookupName`), and all
            // entries of one blueprint agree — so the first carries the batch's answer.
            def.lodShaderName =
                std::string{lods->items.front().stringAt("ShaderName").value_or("")};
            def.lodLookupName =
                std::string{lods->items.front().stringAt("LookupName").value_or("")};
            if (lods->items.size() > 1) {
                def.hasLod1 = true;
                def.lod1Albedo =
                    std::string{lods->items[1].stringAt("AlbedoName").value_or("")};
                def.lod1Spec =
                    std::string{lods->items[1].stringAt("SpecularName").value_or("")};
            }
        }

        // `Display.PlaceholderMeshName`: a BARE unit id — "UEC1101" — naming the
        // stand-in mesh shown while the real one is unavailable, and the mesh the
        // civilian and wreck bps draw outright because they name no LODs. Kept
        // separate from modelPath: a placeholder is a second choice, not the mesh.
        def.placeholderMesh =
            std::string{display->stringAt("PlaceholderMeshName").value_or("")};
    }

    return def;
}

std::expected<unitdef::Weapon::ProjectileTraits, lua::ParseError>
loadProjectileTraits(std::string_view source) {
    auto parsed = lua::parseTable(source);
    if (!parsed) {
        return std::unexpected{parsed.error()};
    }
    const lua::Value* economy = parsed->path("Economy");
    const lua::Value* physics = parsed->path("Physics");
    sim::Mag maxHealth{};
    if (const lua::Value* defense = parsed->path("Defense")) {
        maxHealth = sim::magFromFloat(numberOr(*defense, "MaxHealth", 0.0f));
    }
    std::vector<std::string> categories;
    if (const lua::Value* listed = parsed->path("Categories")) {
        categories.reserve(listed->items.size());
        for (const lua::Value& entry : listed->items) {
            if (!entry.text.empty()) {
                categories.emplace_back(entry.text);
            }
        }
        // Sorted and deduplicated, like a unit's — the acquisition check binary-searches.
        std::sort(categories.begin(), categories.end());
        categories.erase(std::unique(categories.begin(), categories.end()), categories.end());
    }
    std::vector<std::string> doNotCollide;
    if (const lua::Value* listed = parsed->find("DoNotCollideList")) {
        // Top-level list beside `Defense`/`Physics` (`AANDepthCharge01_proj.bp`
        // `{'TORPEDO'}`): positional strings, kept sorted like `categories`
        // because the sweep matches per tag.
        doNotCollide.reserve(listed->items.size());
        for (const lua::Value& entry : listed->items) {
            if (const std::optional<std::string_view> tag = entry.asString()) {
                doNotCollide.emplace_back(*tag);
            }
        }
        std::sort(doNotCollide.begin(), doNotCollide.end());
        doNotCollide.erase(std::unique(doNotCollide.begin(), doNotCollide.end()),
                           doNotCollide.end());
    }
    return unitdef::Weapon::ProjectileTraits{
        .buildCostMass = economy ? sim::magFromFloat(numberOr(*economy, "BuildCostMass", 0.0f)) : sim::Mag{},
        .buildCostEnergy = economy ? sim::magFromFloat(numberOr(*economy, "BuildCostEnergy", 0.0f)) : sim::Mag{},
        .buildTime = economy ? sim::magFromFloat(numberOr(*economy, "BuildTime", 0.0f)) : sim::Mag{},
        .maxHealth = maxHealth,
        .categories = std::move(categories),
        .trackTarget = physics && flagAt(*physics, "TrackTarget"),
        .turnRateDegreesPerSecond = physics ? numberOr(*physics, "TurnRate", 0.0f) : 0.0f,
        .accelerationElmosPerSecond2 = physics ? numberOr(*physics, "Acceleration", 0.0f) * scmap::kElmosPerOgrid : 0.0f,
        .maxSpeedElmosPerSecond = physics ? numberOr(*physics, "MaxSpeed", 0.0f) * scmap::kElmosPerOgrid : 0.0f,
        .stayUnderwater = physics && flagAt(*physics, "StayUnderwater"),
        .destroyOnWater = physics && flagAt(*physics, "DestroyOnWater"),
        .maxZigZagElmos = physics ? numberOr(*physics, "MaxZigZag", 0.0f) * scmap::kElmosPerOgrid : 0.0f,
        .zigZagPeriodSeconds = physics ? numberOr(*physics, "ZigZagFrequency", 0.0f) : 0.0f,
        .hitAssignedTarget = physics && flagAt(*physics, "HitAssignedTarget"),
        .doNotCollide = std::move(doNotCollide),
        .desiredShooterCap = physics ? static_cast<int>(numberOr(*physics, "DesiredShooterCap", 0.0f)) : 0,
        .useGravity = physics && flagAt(*physics, "UseGravity"),
        // Content boundary: seconds → ticks here so the sim never sees a float.
        // The engine schema names the key `Lifetime`
        // (`blueprint_layout.tsv:424`, "Numbers of seconds I'm alive"); the
        // `LifeTime` capital-T spelling is the legacy sibling 11 shipped
        // blueprints still author. Both mean the same seconds.
        .lifeTimeTicks = physics ? static_cast<int>(sim::TickRate{}.ticks(sim::seconds(
                                       std::max(numberOr(*physics, "Lifetime", 0.0f),
                                                numberOr(*physics, "LifeTime", 0.0f)))))
                                 : 0,
    };
}

std::string resolveMeshInVfs(const unitdef::UnitDef& def, std::string_view blueprintVfsPath,
                             const vfs::Vfs& content, std::size_t level) {
    // A `MeshName` is a VFS path already, so it needs no root and no joining —
    // which is what it was all along. Only the filesystem form has to be told where
    // the game is, because an extracted tree is not the game's own namespace.
    const std::string candidate =
        def.modelPath.empty()
            ? blueprint::meshBeside(blueprintVfsPath, blueprint::kUnitSuffix, level)
                  .generic_string()
            : def.modelPath;

    if (!candidate.empty() && content.contains(candidate)) {
        return candidate;
    }

    // `Display.PlaceholderMeshName` is a bare unit id, not a path — the civilian
    // and wreck bps' only mesh (`XRC2101` shows `UEC1101`, `URB3103` `UXB0000`).
    // Read as "/units/<id>/<id>_lodN.scm": the unnamed-mesh convention applied to
    // the id the name says.
    if (!def.placeholderMesh.empty()) {
        const std::string candidate2 = "/units/" + def.placeholderMesh + "/"
                                       + def.placeholderMesh + "_lod"
                                       + std::to_string(level) + ".scm";
        if (content.contains(candidate2)) {
            return candidate2;
        }
    }
    return {};
}

std::filesystem::path resolveMesh(const unitdef::UnitDef& def,
                                  const std::filesystem::path& blueprintPath,
                                  const std::filesystem::path& root) {
    const std::filesystem::path candidate = [&]() -> std::filesystem::path {
        if (def.modelPath.empty()) {
            // The common case, 530 of 568: no MeshName, so the file name is the
            // whole of the lookup.
            return blueprint::meshBeside(blueprintPath, blueprint::kUnitSuffix, 0);
        }

        // A path inside the game's virtual filesystem, so it begins with a slash
        // that has to go before joining — or the result resolves to the real
        // filesystem root and silently discards `root`, which is one of the few
        // filesystem mistakes that yields a plausible path rather than an error.
        // Without a root there is nothing to join it to.
        if (root.empty()) {
            return {};
        }
        return root / withoutLeadingSlash(def.modelPath);
    }();

    std::error_code ec;
    if (!candidate.empty() && std::filesystem::is_regular_file(candidate, ec)) {
        return candidate;
    }
    // Same placeholder chain as resolveMeshInVfs: a bare unit id joined to the
    // root rather than the archive.
    if (!def.placeholderMesh.empty() && !root.empty()) {
        const std::filesystem::path candidate2 =
            root / "units" / def.placeholderMesh
            / (def.placeholderMesh + "_lod0.scm");
        if (std::filesystem::is_regular_file(candidate2, ec)) {
            return candidate2;
        }
    }
    return {};
}

} // namespace rm::unitbp
