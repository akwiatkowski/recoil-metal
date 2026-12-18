// The per-unit sanity contract, compiled once — every generated
// `tests/sanity/<ID>.cpp` instantiates `runUnit` for one shipped blueprint.
//
// The harness mirrors `tests/test_unit_behaviors.cpp` (the Battle fixture, the
// synthetic prey, the flat heightfield, the same three sim passes per tick),
// because the same fixed-point sim answers both. What differs is the SCOPE and
// the budgets: one unit per test case, tick budgets DERIVED from the weapon's
// own damage/rate/range numbers instead of one flat 400 for the whole corpus,
// and death — not merely damage — as the assertion.
#include "sanity/UnitSanity.hpp"
#include "app/SceneBuild.hpp"

#include "core/map/HeightField.hpp"
#include "core/model/BuilderAim.hpp"
#include "core/model/Scm.hpp"
#include "core/sim/Combat.hpp"
#include "core/unit/BuildTree.hpp"
#include "core/unit/UnitBlueprint.hpp"
#include "core/unit/UnitDef.hpp"

#include "support/FxMatchers.hpp"
#include "support/TestRoster.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <numbers>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace rm::sanity {
namespace {

using rm::sim::Army;
using rm::sim::Event;
using rm::sim::EventKind;
using rm::sim::Fx;
using rm::sim::Mag;
using rm::sim::Projectile;
using rm::sim::UnitId;
using rm::unitdef::UnitDef;
using rm::unitdef::Weapon;

[[nodiscard]] std::filesystem::path unitRoot() {
    if (const char* env = std::getenv("RM_UNIT_CORPUS")) {
        return std::filesystem::path{env};
    }
    if (const char* home = std::getenv("HOME")) {
        return std::filesystem::path{home} / "projects/llm/input/faf/units";
    }
    return {};
}

struct BoneCounts {
    std::size_t turreted = 0, fixed = 0, unmounted = 0, dual = 0, sharedYaw = 0;
    std::size_t racks = 0, muzzles = 0, telescopes = 0;
    std::size_t numeric = 0, caseFolded = 0, missing = 0, unresolved = 0, hierarchy = 0;
    std::size_t incompleteRigs = 0;
    std::size_t linkedPitches = 0, independentArms = 0, rackAim = 0;
    std::size_t fixedExits = 0, stationaryMuzzles = 0;
    std::size_t rebound = 0;
};

struct WeaponBones {
    const Model& model;
    const UnitDef& def;
    std::size_t weapon;
    BoneCounts& counts;
    std::ostream& out;
    std::size_t rack = 0, muzzle = 0;

    std::ostream& location() const {
        out << def.name << " Weapon[" << weapon + 1 << "] " << def.weapons[weapon].label;
        if (!def.weapons[weapon].turreted) out << " (fixed)";
        if (rack) out << " RackBones[" << rack << ']';
        if (muzzle) out << " MuzzleBones[" << muzzle << ']';
        return out << ": ";
    }

    const ModelBone* resolve(std::string_view role, std::string_view name) const {
        if (name.empty()) {
            ++counts.missing;
            location() << "missing " << role << '\n';
            return nullptr;
        }
        // Same preference as resolveTurretAim: exact spelling wins over a case alias.
        const auto exact = std::ranges::find(model.bones, name, &ModelBone::name);
        if (exact != model.bones.end()) return &*exact;
        for (const ModelBone& bone : model.bones) {
            if (std::ranges::equal(bone.name, name, [](unsigned char a, unsigned char b) {
                    return std::tolower(a) == std::tolower(b);
                })) {
                ++counts.caseFolded;
                return &bone;
            }
        }
        ++counts.unresolved;
        location() << "unresolved " << role << " '" << name << "'\n";
        return nullptr;
    }

    const ModelBone* resolve(std::string_view role, const lua::Value* ref) const {
        if (ref && ref->asNumber()) {
            const double index = ref->number;
            if (index >= 0 && index < static_cast<double>(model.bones.size())
                && index == std::floor(index)) {
                ++counts.numeric;
                return &model.bones[static_cast<std::size_t>(index)];
            }
            ++counts.unresolved;
            location() << "unresolved " << role << " index " << index << '\n';
            return nullptr;
        }
        return resolve(role, ref ? ref->asString().value_or("") : "");
    }

    void checkParent(std::string_view role, const ModelBone* child, const ModelBone* parent,
                     const ModelBone* otherArm = nullptr) const {
        if (!child || !parent) return;
        // SCM validates parent-before-child. A single bone can carry both axes.
        for (auto* at = child;; at = &model.bones[static_cast<std::size_t>(at->parent)]) {
            if (at == parent || at == otherArm) return;
            if (at->parent < 0) break;
        }
        ++counts.hierarchy;
        location() << "hierarchy: " << role << " '" << child->name << "' not under '"
                   << parent->name << "'";
        if (otherArm) out << " or '" << otherArm->name << "'";
        out << '\n';
    }

    BuilderAimRig checkRig(const ModelBone* yaw, const ModelBone* pitch, const ModelBone* aim,
                           const ModelBone* pitch2) const {
        // A partial rig can still exist. Compare the renderer's flags against
        // the actual bones, not just its yes/no answer about the whole turret.
        const Weapon& gun = def.weapons[weapon];
        TurretAimSpec spec{
            .yawBone = {.name = gun.turretYawBone},
            .pitchBone = {.name = gun.turretPitchBone},
            .muzzleBone = {.name = gun.muzzleBone},
            .racks = gun.racks,
            .rackSlavedToTurret = gun.rackSlavedToTurret,
        };
        if (gun.turretDualManipulators) {
            spec.pitch2Bone.name = gun.turretDualPitchBone;
            spec.muzzle2Bone.name = gun.turretDualMuzzleBone;
        }
        CAPTURE(def.name, weapon, gun.label);
        auto rig = resolveTurretAim(model, spec);
        if (!spec.exists() || (!yaw && !pitch)) {
            CHECK_FALSE(rig.exists());
            return rig;
        }
        REQUIRE(rig.boneFlags.size() == model.bones.size());
        CHECK(rig.hasMuzzle == (pitch && aim));
        CHECK(rig.hasPitch2 == (pitch2 != nullptr));
        if (yaw) {
            const auto index = static_cast<std::size_t>(yaw - model.bones.data());
            CHECK((rig.boneFlags[index] & kTurretYawBone) != 0);
        }
        if (pitch) {
            const auto index = static_cast<std::size_t>(pitch - model.bones.data());
            CHECK((rig.boneFlags[index] & kTurretPitchBone) != 0);
        }
        if (rig.independentArm) {
            ++counts.independentArms;
            const auto& ring = model.bones.at(rig.independentArm->yaw);
            location() << "independent dual yaw '" << ring.name << "'\n";
            REQUIRE(yaw);
            CHECK(ring.parent == yaw->parent);
            checkParent("dual pitch", pitch2, &ring);
        } else {
            checkParent("dual pitch", pitch2, yaw);
        }
        checkParent("pitch", pitch, yaw);
        if (rig.rackMuzzles.size() == 1) {
            ++counts.rackAim;
            const auto& exit = model.bones.at(rig.rackMuzzles.front());
            location() << "rack exit '" << exit.name << "' for aim marker '" << aim->name << "'\n";
            checkParent("rack exit", &exit, pitch);
        } else {
            checkParent("aim muzzle", aim, pitch);
        }
        return rig;
    }

    void noteRebound(const lua::Value& row, std::string_view key, std::string_view resolved) const {
        const auto original = row.stringAt(key);
        if (!original || *original == resolved) return;
        ++counts.rebound;
        location() << "bound " << key << " '" << *original << "' to '" << resolved << "'\n";
    }

    void inspect(const lua::Value& entry, std::map<const ModelBone*, std::size_t>& yawOwners) {
        const Weapon& gun = def.weapons[weapon];
        const auto* racks = entry.find("RackBones");
        if (gun.turreted) {
            ++counts.turreted;
        } else if (racks || !gun.muzzleBone.empty()) {
            ++counts.fixed;
        } else {
            ++counts.unmounted;
            if (gun.firesIgnoringEnhancement() || gun.manuallyFiredIgnoringEnhancement()
                || gun.siloLaunchedIgnoringEnhancement()) {
                ++counts.missing;
                location() << "missing firing point\n";
            }
        }

        noteRebound(entry, "TurretBoneYaw", gun.turretYawBone);
        noteRebound(entry, "TurretBonePitch", gun.turretPitchBone);
        noteRebound(entry, "TurretBoneMuzzle", gun.muzzleBone);
        const auto* yaw = gun.turreted || entry.find("TurretBoneYaw")
                              ? resolve("TurretBoneYaw", gun.turretYawBone) : nullptr;
        const auto* pitch = gun.turreted || entry.find("TurretBonePitch")
                                ? resolve("TurretBonePitch", gun.turretPitchBone) : nullptr;
        const auto* aim = gun.turreted || entry.find("TurretBoneMuzzle")
                              ? resolve("TurretBoneMuzzle", gun.muzzleBone) : nullptr;
        const ModelBone* pitch2 = nullptr;
        const ModelBone* aim2 = nullptr;
        if (gun.turretDualManipulators) {
            ++counts.dual;
            pitch2 = resolve("TurretBoneDualPitch", gun.turretDualPitchBone);
            aim2 = resolve("TurretBoneDualMuzzle", gun.turretDualMuzzleBone);
            if (!gun.turreted) checkParent("dual pitch", pitch2, yaw);
            checkParent("dual muzzle", aim2, pitch2);
        }
        BuilderAimRig rig;
        if (gun.turreted) {
            if (yaw) {
                const auto [owner, inserted] = yawOwners.emplace(yaw, weapon);
                if (!inserted) {
                    ++counts.sharedYaw;
                    location() << "shared yaw '" << yaw->name << "' with Weapon["
                               << owner->second + 1 << "]\n";
                }
            }

            if (!yaw || !pitch || !aim || (gun.turretDualManipulators && (!pitch2 || !aim2))) {
                ++counts.incompleteRigs;
            }
            rig = checkRig(yaw, pitch, aim, pitch2);
        }
        if (!racks) return;
        if (racks->items.empty()) {
            ++counts.missing;
            location() << "empty RackBones\n";
        }
        for (const auto& row : racks->items) {
            ++rack;
            ++counts.racks;
            muzzle = 0;
            REQUIRE(rack <= gun.racks.size());
            const auto& bound = gun.racks[rack - 1];
            noteRebound(row, "RackBone", bound.bone.name);
            const auto* base = row.numberAt("RackBone") ? resolve("RackBone", row.find("RackBone"))
                                                        : resolve("RackBone", bound.bone.name);
            const ModelBone* tip = nullptr;
            if (const auto* telescope = row.find("TelescopeBone")) {
                ++counts.telescopes;
                tip = resolve("TelescopeBone", telescope);
                checkParent("telescope", tip, base);
            }
            const auto* exits = row.find("MuzzleBones");
            if (!exits || exits->items.empty()) {
                ++counts.missing;
                location() << "missing MuzzleBones\n";
                continue;
            }
            for (const auto& exit : exits->items) {
                ++muzzle;
                ++counts.muzzles;
                const auto* bone = resolve("muzzle", &exit);
                // A fixed launcher can group sibling exits into one salvo.
                // Only a sliding rack needs to carry them along with it.
                if (gun.recoilDistanceMesh != 0 && base && bone) {
                    if (pitch && bone == aim && base != bone && !gun.rackSlavedToTurret
                        && base->parent == pitch - model.bones.data() && bone->parent == base->parent) {
                        // Only the slide recoils. Its sibling exit stays on the trunnion.
                        ++counts.stationaryMuzzles;
                        location() << "stationary muzzle '" << bone->name << "' beside slide '"
                                   << base->name << "'\n";
                        const auto flags = resolveRecoilFlags(model, base->name);
                        CHECK(flags.at(static_cast<std::size_t>(base - model.bones.data())) != 0);
                        CHECK(flags.at(static_cast<std::size_t>(bone - model.bones.data())) == 0);
                    } else {
                        checkParent("rack recoil", bone, base);
                    }
                }
                if (tip && row.numberAt("TelescopeRecoilDistance")
                               .value_or(gun.recoilDistanceMesh) != 0) {
                    checkParent("telescope recoil", bone, tip);
                }
                if (gun.turreted && bone && bone != aim && bone != aim2) {
                    const auto index = static_cast<std::size_t>(bone - model.bones.data());
                    if (base && std::ranges::contains(rig.linkedPitches,
                            static_cast<std::size_t>(base - model.bones.data()))) {
                        ++counts.linkedPitches;
                        location() << "linked barrel '" << base->name << "'\n";
                        CHECK(std::ranges::contains(rig.rackMuzzles, index));
                        checkParent("linked yaw", base, yaw);
                        checkParent("rack pitch", bone, base);
                    } else if (aim && aim == yaw && aim == pitch
                               && std::ranges::contains(rig.rackMuzzles, index)) {
                        ++counts.fixedExits;
                        location() << "fixed exit '" << bone->name << "'\n";
                        CHECK(bone->parent == aim->parent);
                        CHECK(rig.boneFlags.at(index) == 0);
                    } else {
                        checkParent("rack pitch", bone, pitch, pitch2);
                    }
                }
            }
        }
    }
};

void auditBones(const UnitDef& def, const lua::Value& blueprint, const Model& model,
                BoneCounts& counts, std::ostream& out) {
    const auto* weapons = blueprint.find("Weapon");
    REQUIRE(weapons);
    REQUIRE(weapons->items.size() == def.weapons.size());
    std::map<const ModelBone*, std::size_t> yawOwners;
    for (std::size_t i = 0; i < def.weapons.size(); ++i) {
        WeaponBones{model, def, i, counts, out}.inspect(weapons->items[i], yawOwners);
    }
}

TEST_CASE("bone audit locates detached and unresolved exits beyond the first mount",
          "[sanity][bone-audit]") {
    constexpr auto source = R"(UnitBlueprint { Physics = { MotionType = 'RULEUMT_None' }, Weapon = {
        { Label = 'Fixed', RackBones = {{ RackBone = 0, MuzzleBones = {0} }} },
        { Label = 'Main', Turreted = true, TurretBoneYaw = 'Ring',
          TurretBonePitch = 'Pitch', TurretBoneMuzzle = 'Tip' },
        { Label = 'Linked', Turreted = true, TurretBoneYaw = 'ring',
          TurretBonePitch = 'Pitch', TurretBoneMuzzle = 'Tip',
          TurretDualManipulators = true, TurretBoneDualPitch = 'Other',
          TurretBoneDualMuzzle = 'OtherTip', RackBones = {
              { RackBone = 'Pitch', MuzzleBones = {'Tip'} },
              { RackBone = 'Other', MuzzleBones = {'OtherTip', 'Loose', 'Absent'} }
          } }
    } })";
    const auto def = unitbp::load(source, "Example_unit.bp");
    const auto blueprint = lua::parseTable(source);
    REQUIRE(def);
    REQUIRE(blueprint);
    Model model;
    model.bones = {{.name = "Hull"}, {.name = "Ring", .parent = 0},
                   {.name = "Pitch", .parent = 1}, {.name = "Tip", .parent = 2},
                   {.name = "Other", .parent = 1}, {.name = "OtherTip", .parent = 4},
                   {.name = "Loose", .parent = 0}};
    BoneCounts counts;
    std::ostringstream report;
    auditBones(*def, *blueprint, model, counts, report);
    CHECK(counts.fixed == 1);
    CHECK(counts.sharedYaw == 1);
    CHECK(counts.missing == 0);
    CHECK(counts.unresolved == 1);
    CHECK(counts.hierarchy == 1);
    CHECK(report.view().contains("Linked RackBones[2] MuzzleBones[2]: hierarchy: rack pitch 'Loose'"));
    CHECK(report.view().contains("Linked RackBones[2] MuzzleBones[3]: unresolved muzzle 'Absent'"));
}

TEST_CASE("rack binding uses actual exit parents and never guesses a recoil joint",
          "[sanity][bone-audit]") {
    const auto source = R"(UnitBlueprint { Physics = { MotionType = 'RULEUMT_None' }, Weapon = {
        { Label = 'Linked', Turreted = true, RackSlavedToTurret = true,
          RackBones = {{ RackBone = 'Lost', MuzzleBones = {'Tip', 'tip2'} },
                       { RackBone = 'Lost', MuzzleBones = {'Tip', 'Port'} }} },
        { Label = 'Fixed', TurretBonePitch = 'Missing', TurretBoneYaw = 'Missing',
          TurretBoneMuzzle = 'Old', RackBones = {{ RackBone = 'OldHatch', MuzzleBones = {'Port'} }} },
        { Label = 'Numeric', RackBones = {{ RackBone = 0, MuzzleBones = {2} }} },
        { Label = 'Sliding', RackRecoilDistance = -1,
          RackBones = {{ RackBone = 'Lost', MuzzleBones = {'Tip'} }} }
    } })";
    auto def = unitbp::load(source, "Example_unit.bp");
    REQUIRE(def);
    Model model;
    model.bones = {{.name = "Hull"}, {.name = "Barrel", .parent = 0},
                   {.name = "Tip", .parent = 1}, {.name = "Tip2", .parent = 1},
                   {.name = "Port", .parent = 0, .globalOffset = {1, 2, 3}}};
    app::resolveWeaponBones(*def, model);
    app::resolveMuzzleBones(*def, model);
    REQUIRE(def->weapons.size() == 4);
    const auto& linked = def->weapons[0];
    CHECK(linked.rackSlavedToTurret);
    REQUIRE(linked.racks.size() == 2);
    CHECK(linked.racks[0].bone.name == "Barrel");
    CHECK(linked.racks[1].bone.name == "Lost");
    const auto& fixed = def->weapons[1];
    CHECK(fixed.turretPitchBone == "Port");
    CHECK(fixed.turretYawBone == "Port");
    REQUIRE(fixed.visualMuzzleOffset);
    CHECK((*fixed.visualMuzzleOffset)[2] == 3 * def->meshToElmos);
    CHECK(def->weapons[2].recoilBone == "Hull");
    CHECK(def->weapons[2].muzzleBone == "Tip");
    CHECK(def->weapons[3].recoilBone == "Lost");
}

std::vector<std::filesystem::path> blueprintPaths(const std::filesystem::path& root) {
    std::vector<std::filesystem::path> paths;
    for (const auto& file : std::filesystem::recursive_directory_iterator{root}) {
        if (file.is_regular_file() && file.path().filename().string().ends_with("_unit.bp")) {
            paths.push_back(file.path());
        }
    }
    std::ranges::sort(paths);
    return paths;
}

TEST_CASE("weapon bone resolution across the mounted unit corpus", "[sanity][corpus][bone-audit]") {
    const auto root = unitRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no unit blueprints at " + root.string());
    const auto paths = blueprintPaths(root);
    REQUIRE_FALSE(paths.empty());
    BoneCounts counts;
    std::size_t armed = 0, missingMeshes = 0;
    for (const auto& path : paths) {
        CAPTURE(path);
        auto def = unitbp::loadFile(path);
        if (!def) {
            FAIL_CHECK(def.error().message);
            continue;
        }
        if (def->weapons.empty()) continue;
        ++armed;
        const auto mesh = unitbp::resolveMesh(*def, path, root.parent_path());
        if (mesh.empty()) {
            ++missingMeshes;
            std::cout << path << ": missing mesh for " << def->weapons.size() << " weapons\n";
            continue;
        }
        const auto model = scm::loadFile(mesh);
        if (!model) {
            FAIL_CHECK(mesh << ": " << model.error().message);
            continue;
        }
        // Keep the original table for diagnostics, but check the actual runtime bindings.
        app::resolveWeaponBones(*def, *model);
        const auto blueprint = lua::parseTableFile(path.string());
        REQUIRE(blueprint);
        auditBones(*def, *blueprint, *model, counts, std::cout);
    }
    std::cout << "weapon bones: blueprints=" << paths.size() << " armed=" << armed
              << " weapons=" << (counts.turreted + counts.fixed + counts.unmounted)
              << " missing-mesh=" << missingMeshes << " turreted=" << counts.turreted
              << " fixed=" << counts.fixed << " unmounted=" << counts.unmounted
              << " shared-yaw=" << counts.sharedYaw << " dual=" << counts.dual
              << " incomplete-rigs=" << counts.incompleteRigs
              << " linked-pitch=" << counts.linkedPitches
              << " independent-arms=" << counts.independentArms
              << " rack-aim=" << counts.rackAim << " fixed-exits=" << counts.fixedExits
              << " stationary-muzzles=" << counts.stationaryMuzzles
              << " racks=" << counts.racks << " rack-muzzles=" << counts.muzzles
              << " telescopes=" << counts.telescopes << " numeric=" << counts.numeric
              << " case-folded=" << counts.caseFolded << " missing=" << counts.missing
              << " rebound=" << counts.rebound << " unresolved=" << counts.unresolved
              << " hierarchy=" << counts.hierarchy << '\n';
    // A real turret must have a complete aim rig. Unused names on fixed guns,
    // ancillary rack references and off-chain exits are reported separately.
    CHECK(missingMeshes == 0);
    CHECK(counts.turreted + counts.fixed > 0);
    CHECK(counts.incompleteRigs == 0);
    CHECK(counts.hierarchy == 0);
    CHECK(counts.missing == 0);
    CHECK(counts.unresolved == 0);
}

/// Big enough that a long-range weapon placed at its centre still sees a target
/// at mid-range. 384 squares at 8 elmos is 3072 elmos across.
[[nodiscard]] rm::HeightField flatField(float height = 0.0f, int squares = 384) {
    rm::HeightField field;
    field.squaresX = squares;
    field.squaresZ = squares;
    field.baseHeight = height;
    field.heightScale = 1.0f;
    field.raw.assign(field.sampleCount(), std::uint16_t{0});
    return field;
}

constexpr float kCentre = 1536.0f;
/// Where the sim parks its aircraft (Movement.hpp). An air target sits at the
/// same clearance so an anti-air weapon is tested at the altitude it was
/// authored for.
constexpr float kAirHeight = 80.0f;
/// A seabed for submerged targets: deep enough that a descending torpedo never
/// meets the ground on the way down.
constexpr float kSeabed = -60.0f;
constexpr float kSubDepth = -12.0f;

enum class TargetLayer { Surface, Air, Submerged };

constexpr std::array kLayers{TargetLayer::Surface, TargetLayer::Air,
                             TargetLayer::Submerged};

[[nodiscard]] bool layerNeedsDeepField(TargetLayer layer) {
    return layer == TargetLayer::Submerged;
}

/// Whether the weapon can be aimed — by automatic acquisition — at a target on
/// `layer`. An empty priority list acquires NOTHING (`C-156`), whatever its
/// reach.
[[nodiscard]] bool canEngage(const Weapon& weapon, TargetLayer layer) {
    if (!weapon.fires() || weapon.targetPriorities.empty()) {
        return false;
    }
    switch (layer) {
    case TargetLayer::Surface:
        return weapon.canTarget(false, false);
    case TargetLayer::Air:
        return weapon.canTarget(true, false);
    case TargetLayer::Submerged:
        return weapon.canTarget(false, true);
    }
    return false;
}

/// The Combat.cpp rule, restated at the test boundary: `OnlyAllow` must match,
/// `OnlyDisallow` must not. Each optional holds ONE category term (its strings
/// ANDed).
[[nodiscard]] bool passesRestrictions(const Weapon& weapon, const UnitDef& candidate) {
    if (weapon.targetRestrictOnlyAllow
        && !rm::unitdef::matchesExpression(
            rm::unitdef::CategoryExpression{*weapon.targetRestrictOnlyAllow}, candidate)) {
        return false;
    }
    return !weapon.targetRestrictOnlyDisallow
           || !rm::unitdef::matchesExpression(
               rm::unitdef::CategoryExpression{*weapon.targetRestrictOnlyDisallow},
               candidate);
}

/// A hostile the weapon will acquire: categories satisfying at least one
/// priority row plus every `OnlyAllow` tag, without tripping `OnlyDisallow`.
/// The union of all rows is tried first — it matches every row by construction
/// — then each row alone, for blueprints whose rows are individually
/// admissible but mutually disallowed.
[[nodiscard]] std::optional<UnitDef> targetDefFor(const Weapon& weapon) {
    std::vector<std::string> allow;
    if (weapon.targetRestrictOnlyAllow) {
        allow = *weapon.targetRestrictOnlyAllow;
    }
    const auto probe = [&](const std::vector<std::string>& tags)
        -> std::optional<UnitDef> {
        UnitDef def;
        def.name = "matrix_target";
        def.categories = tags;
        def.categories.insert(def.categories.end(), allow.begin(), allow.end());
        std::ranges::sort(def.categories);
        const auto last = std::ranges::unique(def.categories).begin();
        def.categories.erase(last, def.categories.end());
        return passesRestrictions(weapon, def) ? std::optional{def} : std::nullopt;
    };
    std::vector<std::string> all;
    for (const std::vector<std::string>& row : weapon.targetPriorities) {
        all.insert(all.end(), row.begin(), row.end());
    }
    if (auto def = probe(all)) {
        return def;
    }
    for (const std::vector<std::string>& row : weapon.targetPriorities) {
        if (auto def = probe(row)) {
            return def;
        }
    }
    return std::nullopt;
}

/// One engagement, owned end to end: a roster, two free-for-all armies, the
/// shots in flight, the firing events and the ground they fly over. Same
/// fixture shape as `test_unit_behaviors.cpp`'s Battle.
struct Battle {
    rm::test::Roster roster;
    std::vector<Army> armies = rm::sim::freeForAll(2);
    std::vector<Projectile> shots;
    rm::sim::EventQueue events;
    rm::HeightField field;
    rm::sim::Terrain terrain;

    explicit Battle(rm::HeightField ground) : field(std::move(ground)), terrain(field) {}

    UnitId add(const UnitDef& def, float x, float z, int army, float hp) {
        return roster.add(roster.addType(def), x, z, army, hp);
    }

    // Terrain samples `field` by reference, so this type is deliberately neither
    // moved nor copied.
    Battle(const Battle&) = delete;
    Battle& operator=(const Battle&) = delete;
    Battle(Battle&&) = delete;
    Battle& operator=(Battle&&) = delete;

    /// One tick of the combat passes: aim, fire, fly. `tickSkirmish` does NOT
    /// call `aimAtTargets` — an ordered unit aims through movement — so the
    /// harness invokes the sim's own idle-unit aim pass explicitly: a bare unit
    /// has no orders to bring its hull round, and without it an unturreted gun
    /// could never be tested.
    void tick(rm::TickIndex t) {
        rm::sim::aimAtTargets(roster.store, roster.catalog, armies, nullptr, &shots,
                              nullptr, t, roster.rate);
        rm::sim::fireWeapons(roster.store, roster.catalog, armies, shots, roster.rate,
                             &events, nullptr, nullptr, t);
        rm::sim::advanceProjectiles(shots, roster.store, armies, terrain, roster.rate,
                                    nullptr, &roster.catalog);
    }

    /// Whether ANY firing event was emitted — used for the silence half of the
    /// unreachable-layer contract.
    [[nodiscard]] bool anyFired() const {
        for (const Event& event : events.all()) {
            if (event.kind == EventKind::WeaponFired
                || event.kind == EventKind::BeamFired) {
                return true;
            }
        }
        return false;
    }

    /// Whether a firing event was emitted for the weapon whose blueprint
    /// `Label` is `label` — events carry `def->name + ":" + weapon.label`, so a
    /// suffix check names one weapon on a unit that may carry several.
    [[nodiscard]] bool firedFor(std::string_view label) const {
        const std::string suffix = ":" + std::string{label};
        for (const Event& event : events.all()) {
            if (event.kind != EventKind::WeaponFired
                && event.kind != EventKind::BeamFired) {
                continue;
            }
            if (label.empty() || event.visualId.ends_with(suffix)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool damaged(UnitId id) {
        const rm::sim::Health& health = roster.health(id);
        return health.current < health.maximum;
    }

    [[nodiscard]] bool dead(UnitId id) {
        return roster.health(id).current == Mag{};
    }
};

/// Spawn `prey` at `range` elmos due north of the shooter — bearing zero, the
/// direction a default hull already faces — on `layer`, with `hp` hit points.
[[nodiscard]] UnitId addPrey(Battle& battle, const UnitDef& prey, float range,
                             TargetLayer layer, float hp) {
    const UnitId id = battle.add(prey, kCentre, kCentre + range, 1, hp);
    if (layer == TargetLayer::Air) {
        battle.roster.motion(id).airborne = true;
        battle.roster.transform(id).y = rm::test::fx(kAirHeight);
    } else if (layer == TargetLayer::Submerged) {
        battle.roster.transform(id).y = rm::test::fx(kSubDepth);
        battle.roster.motion(id).submersible = true;
        battle.roster.motion(id).submerged = true;
    }
    battle.roster.reindex();
    return id;
}

/// The first weapon — highest damage first, so a slow gun does not set the
/// pace — able to acquire a synthetic target on `layer`, with the target it
/// would aim at.
struct Engager {
    std::size_t weapon;
    UnitDef target;
};
[[nodiscard]] std::optional<Engager> engagerFor(const UnitDef& def, TargetLayer layer) {
    std::optional<Engager> best;
    for (std::size_t w = 0; w < def.weapons.size(); ++w) {
        const Weapon& weapon = def.weapons[w];
        if (!canEngage(weapon, layer)) {
            continue;
        }
        auto target = targetDefFor(weapon);
        if (!target) {
            continue;
        }
        if (!best || weapon.damage > def.weapons[best->weapon].damage) {
            best = Engager{.weapon = w, .target = std::move(*target)};
        }
    }
    return best;
}

[[nodiscard]] float midRange(const Weapon& weapon) {
    return (rm::test::asFloat(weapon.minRange) + rm::test::asFloat(weapon.maxRange))
           * 0.5f;
}

// Isolate the trigger, not the rig. Removing sibling weapons would turn every
// gun into the primary mount and hide exactly the errors this range measures.
std::expected<float, const char*> sampleAlignment(app::UnitScene& scene, UnitTypeIndex type,
                                                 std::size_t wi, TickIndex& tick) {
    const auto& def = *scene.catalog.def(type);
    const auto& gun = def.weapons[wi];
    if (gun.role == unitdef::WeaponRole::Death) return std::unexpected("death");
    if (!gun.firesIgnoringEnhancement() && !gun.manuallyFiredIgnoringEnhancement()
        && !gun.siloLaunchedIgnoringEnhancement()) return std::unexpected("non-firing");
    if (!gun.turreted) return std::unexpected("fixed");
    if (gun.enabledByEnhancement) return std::unexpected("upgrade-locked");
    if (gun.siloLaunched()) return std::unexpected("silo");

    auto prey = targetDefFor(gun);
    if (!prey) return std::unexpected("no-target");
    const auto rate = app::gAppTickRate;
    const auto range = midRange(gun);
    const float bearing = (gun.turretYawDegrees + std::min(5.0f, gun.turretYawRangeDegrees * 0.5f))
                          * std::numbers::pi_v<float> / 180.0f;
    const bool air = !gun.canTarget(false) && gun.canTarget(true);
    const bool submerged = !gun.canTarget(false) && !air && gun.canTarget(false, true);
    if (!gun.targetsProjectiles && !air && !submerged && !gun.canTarget(false))
        return std::unexpected("no-target-layer");
    const float height = air ? std::min(kAirHeight, range * 0.3f) : submerged ? kSubDepth : 0.0f;
    const sim::Transform targetAt{.x = test::fx(kCentre + range * std::sin(bearing)),
                                  .y = test::fx(height),
                                  .z = test::fx(kCentre + range * std::cos(bearing))};
    const auto shooter = scene.store.spawn({
        .type = type, .transform = {.x = test::fx(kCentre), .z = test::fx(kCentre)},
        .motion = app::motionFor(def, 0), .health = sim::initialHealth(test::mag(100000))});
    auto& reloads = scene.store.health()[shooter.index].reloadRemaining;
    // Allow a half-turn on the slower axis. A zero slew rate means instant.
    const auto slewTicks = [rate](float radiansPerSecond) {
        return radiansPerSecond > 0
            ? rate.ticks(sim::seconds(std::numbers::pi_v<float> / radiansPerSecond)) : 0U;
    };
    const auto budget = 2 + std::max(slewTicks(gun.turretYawSpeedRadPerSecond),
                                     slewTicks(gun.turretPitchSpeedRadPerSecond));
    reloads.assign(def.weapons.size(), static_cast<int>(budget) + 1);
    reloads[wi] = 0;

    scene.projectiles.clear();
    UnitId target{};
    if (gun.targetsProjectiles) {
        auto& incoming = scene.projectiles.emplace_back();
        incoming.position = {targetAt.x, targetAt.y, targetAt.z};
        incoming.firedByArmy = 1;
        incoming.categories = std::move(prey->categories);
        incoming.ticksRemaining = static_cast<int>(budget);
    } else {
        const auto preyType = scene.catalog.add(&scene.definitions.emplace_back(std::move(*prey)), rate);
        auto motion = sim::defaultMotion(rate);
        motion.armyIndex = 1;
        motion.airborne = air;
        motion.submersible = motion.submerged = submerged;
        target = scene.store.spawn({.type = preyType, .transform = targetAt, .motion = motion,
                                    .health = sim::initialHealth(test::mag(100000))});
        auto& orders = scene.store.orders()[shooter.index];
        const auto kind = gun.manualFire ? sim::CommandKind::Overcharge : sim::CommandKind::Attack;
        (void)orders.give(sim::Command{.kind = kind, .unit = shooter, .target = target}, false);
        orders.markCurrentActive();
    }
    scene.store.reindex(Fx::fromInt(64));
    scene.economies.front().stored.energy = gun.energyRequired;
    std::expected<float, const char*> result = std::unexpected("held-fire");
    for (TickIndex step = 0; step < budget; ++step) {
        scene.events.beginFrame(++tick);
        if (gun.manualFire) {
            sim::fireOvercharge(scene.store, scene.catalog, scene.armies, scene.projectiles,
                                scene.economies, rate, &scene.events, {}, tick);
        } else {
            sim::fireWeapons(scene.store, scene.catalog, scene.armies, scene.projectiles,
                             rate, &scene.events, nullptr, nullptr, tick);
        }
        scene.publish(tick + 1);
        scene.advanceSecondaryTurrets(tick);
        const auto events = scene.events.all();
        const auto fired = std::ranges::find_if(events, [&](const Event& event) {
            return (event.kind == EventKind::WeaponFired || event.kind == EventKind::BeamFired)
                && event.unit == shooter && event.visualWeaponIndex == static_cast<int>(wi);
        });
        if (fired != events.end()) {
            result = scene.trialAlignment(*fired);
            if (result) {
                scene.gatherForDrawing(1.0f);
                const auto drawn = scene.drawnAlignment(*fired);
                REQUIRE(drawn);
                CHECK(*result <= 4.0f); // fire-tick controller as well as submitted geometry
                result = *drawn;
            }
            break;
        }
    }
    scene.store.kill(shooter);
    if (scene.store.alive(target)) scene.store.kill(target);
    return result;
}

TEST_CASE("weapon alignment at fire across the mounted unit corpus", "[sanity][corpus][alignment]") {
    const auto root = unitRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no unit blueprints at " + root.string());
    const auto paths = blueprintPaths(root);
    std::size_t armed = 0, weapons = 0, primary = 0, secondary = 0, beams = 0, overFour = 0;
    std::map<std::string_view, std::size_t> unmeasured;
    for (const auto& path : paths) {
        CAPTURE(path);
        auto loaded = unitbp::loadFile(path);
        REQUIRE(loaded);
        if (loaded->weapons.empty()) continue;
        ++armed;
        const auto model = scm::loadFile(unitbp::resolveMesh(*loaded, path, root.parent_path()));
        REQUIRE(model);
        app::UnitScene scene;
        scene.armies = sim::freeForAll(2);
        scene.economies.resize(2);
        auto& def = scene.definitions.emplace_back(std::move(*loaded));
        app::resolveWeaponBones(def, *model);
        app::resolveMuzzleBones(def, *model);
        const auto type = scene.catalog.add(&def, app::gAppTickRate);
        scene.setTypeTraits(type, data::moveDefFor(def), def.meshToElmos);
        auto rig = app::resolveTurretRig(*model, &def);
        scene.batches.push_back({.model = &*model, .turretAim = std::move(rig.rig),
                                 .turretWeapon = rig.weapon,
                                 .secondaryTurrets = std::move(rig.secondaryTurrets)});
        scene.setBatchForType(type, 0);
        app::publishTurretMount(scene, type, def.meshToElmos);
        TickIndex tick = 0;
        for (std::size_t wi = 0; wi < def.weapons.size(); ++wi) {
            const auto& gun = def.weapons[wi];
            CAPTURE(def.name, wi, gun.label);
            ++weapons;
            const auto degrees = sampleAlignment(scene, type, wi, tick);
            std::cout << "weapon alignment: " << def.name << " Weapon[" << wi + 1 << "] " << gun.label;
            if (!degrees) {
                const std::string_view reason = degrees.error();
                ++unmeasured[reason];
                std::cout << " reason=" << reason << '\n';
                // A missing model, muzzle, pose or direction is a defect,
                // unlike a fixed tube, point launcher or a withheld shot.
                CHECK_FALSE(reason.starts_with("missing-"));
                CHECK(reason != "zero-direction");
                CHECK(reason != "invalid-bore");
                CHECK(reason != "retired-shooter");
                continue;
            }
            const bool mounted = wi == rig.weapon;
            if (mounted) ++primary;
            else ++secondary;
            if (gun.beam) ++beams;
            if (*degrees > 4.0f) ++overFour;
            std::cout << (mounted ? " primary" : " secondary")
                      << (gun.beam ? " beam" : " projectile")
                      << " error_deg=" << *degrees << " draw_tick=" << tick << '\n';
            REQUIRE(std::isfinite(*degrees));
            // Use the same physical limit for every measurable shot, including
            // articulated secondary guns, ballistic tangents and beam endpoints.
            CHECK(*degrees <= 4.0f);
        }
    }
    std::cout << "weapon alignment totals: blueprints=" << paths.size() << " armed=" << armed
              << " weapons=" << weapons << " measured=" << primary + secondary
              << " primary=" << primary << " secondary=" << secondary << " beams=" << beams
              << " over-4-deg=" << overFour;
    for (const auto& [reason, count] : unmeasured) std::cout << ' ' << reason << '=' << count;
    std::cout << '\n';
    // Floor from the mounted 568-blueprint census before alignment fixes.
    // Reject a "fix" that simply stops a previously measured gun firing.
    CHECK(primary >= 118);
    CHECK(secondary >= 98);
    CHECK(beams >= 12);
    CHECK(overFour == 0);
}

/// The blast a point hit delivers at the impact point ON TOP of `damage`: the
/// prey stands exactly there, so the inner ring is the one that lands when it
/// exists, else the outer. Zero for the 222-of-494 weapons that state no radius
/// at all.
[[nodiscard]] float ringBonus(const Weapon& weapon) {
    if (rm::test::asFloat(weapon.innerRingRadius) > 0.0f) {
        return rm::test::asFloat(weapon.innerRingDamage);
    }
    if (rm::test::asFloat(weapon.outerRingRadius) > 0.0f) {
        return rm::test::asFloat(weapon.outerRingDamage);
    }
    return 0.0f;
}

/// SHOOT — the kill half. Every layer a gun reaches must KILL its synthetic
/// prey within a budget derived from that gun's own numbers; every layer no gun
/// reaches must stay silent and undamaged.
void contractShoot(const UnitDef& def) {
    for (const TargetLayer layer : kLayers) {
        const auto engage = engagerFor(def, layer);
        const bool anyLayerWeapon =
            std::ranges::any_of(def.weapons,
                                [&](const Weapon& w) { return canEngage(w, layer); });
        if (!engage && !anyLayerWeapon) {
            // No gun reaches this layer at all: the hostile stands untouched
            // and the unit stays silent.
            Battle battle(flatField(layerNeedsDeepField(layer) ? kSeabed : 0.0f));
            UnitDef prey;
            prey.name = "matrix_target";
            prey.categories = {"MOBILE", "ALLUNITS", "STRUCTURE"};
            const UnitId preyId = addPrey(battle, prey, 200.0f, layer, 100000.0f);
            for (rm::TickIndex t = 0; t < 200; ++t) {
                battle.tick(t);
            }
            INFO(def.name << " vs unreachable layer " << static_cast<int>(layer));
            CHECK_FALSE(battle.damaged(preyId));
            CHECK_FALSE(battle.anyFired());
            continue;
        }
        if (!engage) {
            // A weapon reaches this layer but no synthetic target satisfies its
            // acquisition contract — the layer is untestable here, skipped
            // rather than scored either way (same convention as the corpus
            // behaviours file).
            continue;
        }
        const Weapon& reach = def.weapons[engage->weapon];

        Battle battle(flatField(layerNeedsDeepField(layer) ? kSeabed : 0.0f));
        const UnitId shooter = battle.add(def, kCentre, kCentre, 0, 100000.0f);
        // Two reloads' worth of this weapon's own kill potential as the prey's
        // health: one successful trigger-pull must NOT be enough — the check is
        // that the gun keeps firing and reloading, not that it fires once.
        const float kill = rm::test::asFloat(reach.damage) + ringBonus(reach);
        const UnitId preyId =
            addPrey(battle, engage->target, midRange(reach), layer, 2.0f * kill);

        // Four reloads of headroom plus the shot's flight time plus a margin:
        // every term derived from the blueprint under test, no hand-maintained
        // table. `reloadTicks` already spans a whole burst — the salvo fires
        // inside one reload cycle — so the multiplier covers misses (arc edges,
        // lead) and reload quantisation, not the burst itself.
        const int reload = reach.reloadTicks(battle.roster.rate);
        float flight = 0.0f;
        if (reach.muzzleVelocityElmosPerSecond > 0.0f) {
            flight = midRange(reach) / reach.muzzleVelocityElmosPerSecond
                     * static_cast<float>(rm::sim::TickRate{}.ticksPerSecond());
        }
        const rm::TickIndex budget =
            static_cast<rm::TickIndex>(4.0f * static_cast<float>(reload) + flight)
            + 180;

        for (rm::TickIndex t = 0; t < budget; ++t) {
            if (reach.needToComputeBombDrop) {
                // A bomb only leaves inside `BombDropThreshold` of the release
                // point (`C-224`), and this harness has no orders to fly the
                // approach — so it puts the bomber where the run would: half
                // the threshold short of the led point, close enough to
                // release and far enough for the round to fly.
                const rm::TickCount lead = battle.roster.rate.ticks(
                    rm::sim::seconds(def.airPredictAheadForBombDropSec));
                const rm::sim::Transform& preyAt = battle.roster.transform(preyId);
                const rm::sim::MoveState& preyMotion = battle.roster.motion(preyId);
                rm::sim::Transform& at = battle.roster.transform(shooter);
                const Fx leadFx = Fx::fromInt(static_cast<std::int32_t>(lead));
                at.x = preyAt.x + preyMotion.stepX * leadFx
                       - reach.bombDropThreshold * Fx::fromRatio(1, 2);
                at.z = preyAt.z + preyMotion.stepZ * leadFx;
                battle.roster.reindex();
            }
            battle.tick(t);
            if (battle.dead(preyId)) {
                break;  // the contract is the kill; the rest of the budget is headroom
            }
        }
        INFO(def.name << " kills on layer " << static_cast<int>(layer) << " via "
                      << reach.label << " (budget " << budget << " ticks)");
        CHECK(battle.dead(preyId));
    }
}

/// A synthetic mount for the unit's first slewable turreted weapon: ring at the
/// hull origin, trunnion four ahead, muzzle four past it — the geometry is
/// arbitrary but consistent, because the checks are about the authored
/// traverse, not the mesh.
constexpr float kTurretRingHeight = 4.0f;
constexpr float kTurretArm = 4.0f;

/// TURRET — the slew half. The ring must genuinely travel before the shot may
/// leave (in-arc), and must park at its traverse stop, silent, at a bearing the
/// traverse cannot reach (out-of-arc). The hull is pinned via `moving` so the
/// ring's motion cannot be excused by the unit turning to face the target.
void contractTurret(const UnitDef& def) {
    std::optional<std::size_t> index;
    for (std::size_t w = 0; w < def.weapons.size(); ++w) {
        const Weapon& weapon = def.weapons[w];
        if (weapon.turreted && weapon.turretYawSpeedRadPerSecond > 0.0f
            && canEngage(weapon, TargetLayer::Surface) && targetDefFor(weapon)) {
            index = w;
            break;
        }
    }
    if (!index) {
        return;  // no slewable turret to move — a fixed gun or an unstated speed
    }
    const Weapon& weapon = def.weapons[*index];
    const UnitDef prey = *targetDefFor(weapon);

    const float deg = std::numbers::pi_v<float> / 180.0f;
    const float turretCentre = weapon.turretYawDegrees * deg;
    const float turretRange = weapon.turretYawRangeDegrees > 0.0f
                                ? weapon.turretYawRangeDegrees * deg
                                : std::numbers::pi_v<float>;
    const float weaponCentre = weapon.arcCentreDegrees * deg;
    const float weaponRange = weapon.arcRangeDegrees * deg;

    const auto mountFor = [&](Battle& battle, rm::UnitTypeIndex type) {
        rm::sim::UnitCatalog::TurretMountSpec spec;
        spec.weapon = *index;
        spec.muzzle = {0.0f, kTurretRingHeight, 2.0f * kTurretArm};
        spec.yawPivot = {0.0f, kTurretRingHeight, 0.0f};
        spec.pitchPivot = {0.0f, kTurretRingHeight, kTurretArm};
        spec.restDir = {0.0f, 0.0f, 1.0f};
        spec.yawMinRadians = turretCentre - turretRange;
        spec.yawMaxRadians = turretCentre + turretRange;
        spec.pitchMinRadians = -std::numbers::pi_v<float> / 2.0f;
        spec.pitchMaxRadians = std::numbers::pi_v<float> / 2.0f;
        battle.roster.catalog.setTurretMount(type, spec);
    };

    const float range = midRange(weapon);
    const float ticksPerSecond =
        static_cast<float>(rm::sim::TickRate{}.ticksPerSecond());
    const float slewTicksPerRadian = ticksPerSecond / weapon.turretYawSpeedRadPerSecond;

    // IN ARC: the sector both the hull arc and the ring arc admit. The aim
    // point is near the far edge of it, so the ring genuinely travels before
    // the shot may leave.
    const float inLo = std::max(weaponCentre - weaponRange, turretCentre - turretRange);
    const float inHi = std::min(weaponCentre + weaponRange, turretCentre + turretRange);
    const float farEdge = std::abs(inHi) >= std::abs(inLo) ? inHi : inLo;
    const float theta = farEdge - std::copysign((inHi - inLo) * 0.15f, farEdge);
    if (inHi - inLo > 0.05f && std::abs(theta) > 0.15f) {
        Battle battle(flatField());
        const auto type = battle.roster.addType(def);
        mountFor(battle, type);
        const UnitId shooter = battle.roster.add(type, kCentre, kCentre, 0, 100000.0f);
        battle.roster.motion(shooter).moving = true;
        (void)battle.add(prey, kCentre + range * std::sin(theta),
                         kCentre + range * std::cos(theta), 1, 100000.0f);
        const rm::TickIndex deadline = static_cast<rm::TickIndex>(
            std::abs(theta) * slewTicksPerRadian
            + static_cast<float>(weapon.reloadTicks()) + 60.0f);
        for (rm::TickIndex t = 0; t < deadline && !battle.firedFor(weapon.label); ++t) {
            battle.tick(t);
        }
        INFO(def.name << " turret in arc, theta " << theta);
        CHECK(battle.firedFor(weapon.label));
        const float yaw = rm::test::signedRadians(battle.roster.motion(shooter).turretYaw);
        // Wrap-aware: a target dead astern asks ±π of the ring, and -π and +π
        // are the same stop — comparing signs there would fail a correct slew.
        CHECK(std::abs(std::remainder(theta - yaw, 2.0f * std::numbers::pi_v<float>))
              < 0.35f);
        CHECK(std::abs(yaw) > 0.01f);
    }

    // OUT OF ARC: a bearing the hull arc admits but the ring's traverse does
    // not. The barrel slews to its stop and the weapon stays silent — the
    // firing gate, not the acquisition, is what is being proven here.
    const float step = 0.35f;
    float outTheta = 0.0f;
    if (turretCentre + turretRange + step < weaponCentre + weaponRange) {
        outTheta = turretCentre + turretRange + step;
    } else if (turretCentre - turretRange - step > weaponCentre - weaponRange) {
        outTheta = turretCentre - turretRange - step;
    }
    if (outTheta != 0.0f) {
        Battle battle(flatField());
        const auto type = battle.roster.addType(def);
        mountFor(battle, type);
        const UnitId shooter = battle.roster.add(type, kCentre, kCentre, 0, 100000.0f);
        battle.roster.motion(shooter).moving = true;
        (void)battle.add(prey, kCentre + range * std::sin(outTheta),
                         kCentre + range * std::cos(outTheta), 1, 100000.0f);
        const rm::TickIndex deadline = static_cast<rm::TickIndex>(
            std::abs(outTheta) * slewTicksPerRadian
            + static_cast<float>(weapon.reloadTicks()) + 60.0f);
        for (rm::TickIndex t = 0; t < deadline; ++t) {
            battle.tick(t);
        }
        INFO(def.name << " turret out of arc, theta " << outTheta);
        CHECK_FALSE(battle.firedFor(weapon.label));
        const float yaw = rm::test::signedRadians(battle.roster.motion(shooter).turretYaw);
        // The barrel parked at its traverse stop — the bearing it could reach,
        // not the one it wanted. A sign test alone would pass a turret that
        // never moved.
        const float stop = outTheta > 0.0f ? turretCentre + turretRange
                                           : turretCentre - turretRange;
        CHECK(std::abs(std::remainder(yaw - stop, 2.0f * std::numbers::pi_v<float>))
              < 0.1f);
    }
}

} // namespace

void runUnit(const char* unitId) {
    const std::string_view id{unitId};
    const auto root = unitRoot();
    if (!std::filesystem::is_directory(root)) {
        SKIP("no Supreme Commander unit blueprints at " + root.string());
    }
    // No blueprint states its own id (UnitBlueprint.hpp: the id IS the file
    // name), so the path is the only place it comes from.
    const auto path = root / std::string{id} / (std::string{id} + "_unit.bp");
    auto loaded = rm::unitbp::loadFile(path);
    if (!loaded) {
        // The generator picked this file out of the corpus itself; a parse
        // error here is a real failure, not a missing drive.
        FAIL("cannot parse " + path.string() + ": " + loaded.error().message);
    }
    const UnitDef& def = *loaded;
    contractShoot(def);
    contractTurret(def);
}

} // namespace rm::sanity