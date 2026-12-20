// Behavioral contracts run real factory products through the same runner as the window.
#include "app/Match.hpp"
#include "app/Interface.hpp"
#include "app/SceneBuild.hpp"
#include "core/data/MoveDef.hpp"
#include "core/map/Scmap.hpp"
#include "core/map/ScenarioSave.hpp"
#include "core/sim/StateHash.hpp"
#include "core/sim/SaveState.hpp"
#include "core/unit/BuildTree.hpp"
#include "core/unit/Role.hpp"
#include "core/unit/UnitBlueprint.hpp"
#include "core/ui/CommandPanel.hpp"
#include "core/log/Log.hpp"
#include "support/FxMatchers.hpp"
#include "support/RetailInstall.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <unistd.h>

namespace {

std::filesystem::path corpusRoot() {
    const char* home = std::getenv("HOME");
    return home ? std::filesystem::path{home} / "projects/llm/input/faf/units"
                : std::filesystem::path{};
}

rm::HeightField flatField() {
    rm::HeightField field;
    field.squaresX = 128;
    field.squaresZ = 128;
    field.heightScale = 1.0f;
    field.raw.assign(field.sampleCount(), std::uint16_t{0});
    return field;
}

struct Scenario {
    rm::HeightField field;
    rm::app::UnitScene scene;
    rm::app::PassabilitySet passability;
    rm::vfs::Vfs content;

    explicit Scenario(rm::HeightField terrain = flatField(), bool water = false, float level = 0)
        : field(std::move(terrain)), passability(field, water, level) {
        scene.hasWater = water;
        scene.waterLevelElmos = level;
        scene.armies = rm::sim::freeForAll(2);
        scene.players = rm::sim::onePlayerPerArmy(2, 0);
        scene.playerArmy = 0;
        scene.economies.resize(2);
        scene.commandersEver.assign(2, 0);
    }

    rm::UnitTypeIndex registerType(const rm::unitdef::UnitDef& def) {
        scene.definitions.push_back(def);
        const auto type = scene.catalog.add(&scene.definitions.back(), rm::app::gAppTickRate);
        scene.setTypeTraits(type, rm::data::moveDefFor(def), def.meshToElmos);
        const std::string path = "/units/" + def.name + "/" + def.name + "_unit.bp";
        scene.setPathForType(type, path);
        scene.typeForBlueprint.emplace(path, type);
        return type;
    }

    rm::sim::UnitId spawn(const rm::unitdef::UnitDef& def, float x, float z, int army = 0) {
        const auto type = registerType(def);
        const auto id = scene.store.spawn({
            .type = type,
            .transform = {.x = rm::sim::fxFromFloat(x), .z = rm::sim::fxFromFloat(z)},
            .motion = rm::app::motionFor(def, army),
            .health = rm::sim::initialHealth(def.health),
        });
        if (scene.store.motion()[id.index].canFly) {
            scene.store.transforms()[id.index].y = rm::sim::kAirClearanceElmos;
            scene.store.motion()[id.index].altitudeRef = rm::sim::kAirClearanceElmos;
        }
        return id;
    }

    rm::app::MatchRunner runner() {
        auto result = rm::app::makeMatchRunner(scene, field, passability, content, {}, {});
        // The fixture's bank: tests seed `stored` directly, and capacity is
        // `baseStorage` plus standing units — without a floor the first tick
        // clamps the seed away. The app path leaves this zero (retail's
        // ceiling is units only); a test match is not a stock skirmish.
        result.match.baseStorage = rm::app::kStartingStorage;
        result.scripts.clear();
        return result;
    }
};

} // namespace

TEST_CASE("a west trial rotates both formations and keeps them facing one another",
          "[trial][turret]") {
    const std::array starts{rm::mapinfo::StartPosition{.x = 400.0f, .z = 400.0f}};
    std::vector<rm::sim::Transform> east;
    for (const float gap : {90.0f, -90.0f}) {
        Scenario job;
        job.scene.armies[1].faction = rm::sim::Faction::Uef;
        for (const char* name : {"test_gunner", "UEL0101", "UEL0105"}) {
            rm::unitdef::UnitDef def;
            def.name = name;
            def.motion = rm::unitdef::MotionType::Land;
            def.health = rm::sim::Mag::fromInt(100);
            job.registerType(def);
        }
        rm::app::stageTrial(job.scene, job.field, starts, job.content, "test_gunner", 2, 3, gap);
        const auto poses = job.scene.store.transforms();
        REQUIRE(poses.size() == 7); // two gunners, two scouts, three engineers
        const auto dx = poses[2].x - poses[0].x;
        CHECK(rm::sim::fxSin(poses[0].heading) * dx > rm::sim::Fx{});
        CHECK(rm::sim::fxSin(poses[2].heading) * dx < rm::sim::Fx{});
        if (gap > 0) {
            east.assign(poses.begin(), poses.end());
            continue;
        }
        for (std::size_t i = 0; i < poses.size(); ++i) {
            CHECK(poses[i].x + east[i].x == rm::sim::Fx::fromInt(800));
            CHECK(poses[i].z + east[i].z == rm::sim::Fx::fromInt(800));
            CHECK(static_cast<rm::Brad>(poses[i].heading - east[i].heading)
                  == rm::sim::kBradHalfTurn);
        }
    }
}

TEST_CASE("retail land factories upgrade through both tiers using build tray actions",
          "[corpus][upgrade-chain][headless-ui]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    for (const std::string prefix : {"UEB", "UAB", "URB", "XSB"}) {
        DYNAMIC_SECTION(prefix) {
            Scenario job;
            std::vector<rm::unitdef::UnitDef> defs;
            std::vector<std::string> ids;
            for (const char* suffix : {"0101", "0201", "0301"}) {
                ids.push_back(prefix + suffix);
                const auto def = rm::unitbp::loadFile(root / ids.back() / (ids.back() + "_unit.bp"));
                REQUIRE(def);
                defs.push_back(*def);
            }
            job.scene.roster = rm::data::Roster::build(defs, ids);
            job.scene.armies[0].faction = *rm::data::factionOf(defs.front());
            std::vector<rm::sim::UnitId> selection{job.spawn(defs[0], 300, 300)};
            const std::array types{job.scene.store.typeAt(selection.front().index),
                job.registerType(defs[1]), job.registerType(defs[2])};
            auto runner = job.runner();
            int tick = 0;
            for (std::size_t tier = 1; tier < types.size(); ++tier) {
                std::vector<rm::ui::BuildOption> options;
                rm::app::BuildSelection who;
                rm::app::gatherBuildOptions(job.scene, selection.front(), rm::ui::neutralTheme(), options, who);
                const auto found = std::ranges::find(options, ids[tier], &rm::ui::BuildOption::id);
                REQUIRE(found != options.end());
                REQUIRE(found->upgrade);
                CHECK(rm::ui::buildOptionAction(*found, who.role)
                      == rm::ui::BuildOptionAction::SubmitAtBuilder);
                const auto frame = rm::ui::frameLayout(rm::ui::UiViewport::full(1280, 720));
                const auto panel = rm::ui::buildPanelLayout(frame, options.size());
                const auto index = static_cast<std::size_t>(found - options.begin());
                REQUIRE(index < panel.shown);
                const auto origin = rm::ui::buildCellOrigin(panel, index);
                const auto hit = rm::ui::buildOptionAt(panel, options.size(),
                    origin[0] + panel.cellWidth / 2, origin[1] + panel.cellHeight / 2);
                REQUIRE(hit);
                const auto previous = selection.front();
                REQUIRE(rm::app::submitBuildOption(job.scene, job.content, who.builder, 0,
                    static_cast<rm::TickIndex>(tick), options[*hit]));
                const int deadline = tick + static_cast<int>(rm::app::gAppTickRate.ticks(rm::sim::Seconds{600}));
                while (job.scene.store.alive(previous) && tick < deadline) {
                    // Supply the fixture, leaving authored rates/costs and ordinary ticks intact.
                    job.scene.economies[0].stored = rm::app::kStartingStorage;
                    (void)rm::app::advanceMatch(runner, tick++, 0);
                    rm::app::followUpgradeSelection(job.scene, selection);
                }
                REQUIRE_FALSE(job.scene.store.alive(previous));
                REQUIRE(job.scene.store.alive(selection.front()));
                CHECK(job.scene.store.typeAt(selection.front().index) == types[tier]);
                CHECK(job.scene.store.liveCount() == 1);
            }
        }
    }
}

TEST_CASE("retail naval factories upgrade in place and complete T2 and T3 surface ships",
          "[corpus][upgrade-chain][naval-progression][headless-ui]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    for (const std::string prefix : {"UE", "UA", "UR", "XS"}) {
        DYNAMIC_SECTION(prefix) {
            Scenario job(flatField(), true, 32);
            std::vector<rm::unitdef::UnitDef> defs;
            std::vector<std::string> ids;
            // The stock SeaPlatoonTemplates select S0202 cruisers and S0302 battleships.
            for (const char* suffix : {"B0103", "B0203", "B0303", "S0202", "S0302"}) {
                ids.push_back(prefix + suffix);
                const auto def = rm::unitbp::loadFile(root / ids.back() / (ids.back() + "_unit.bp"));
                REQUIRE(def);
                defs.push_back(*def);
            }
            job.scene.roster = rm::data::Roster::build(defs, ids);
            job.scene.armies[0].faction = *rm::data::factionOf(defs.front());
            std::vector<rm::sim::UnitId> selection{job.spawn(defs.front(), 400, 400)};
            std::vector<rm::UnitTypeIndex> types{job.scene.store.typeAt(selection.front().index)};
            for (std::size_t i = 1; i < defs.size(); ++i) types.push_back(job.registerType(defs[i]));
            auto runner = job.runner();
            int tick = 0;
            const auto advance = [&] {
                // Fund ordinary construction without modifying authored costs or build rates.
                job.scene.economies[0].stored = rm::app::kStartingStorage;
                (void)rm::app::advanceMatch(runner, tick++, 0);
                rm::app::followUpgradeSelection(job.scene, selection);
            };
            for (std::size_t tier = 1; tier <= 2; ++tier) {
                for (const std::size_t target : {tier, tier + 2}) {
                    const bool upgrading = target == tier;
                    const auto previous = selection.front();
                    const auto foundation = job.scene.store.transforms()[previous.index];
                    std::vector<rm::ui::BuildOption> options;
                    rm::app::BuildSelection who;
                    rm::app::gatherBuildOptions(job.scene, previous, rm::ui::neutralTheme(), options, who);
                    const auto option = std::ranges::find(options, ids[target], &rm::ui::BuildOption::id);
                    REQUIRE(option != options.end());
                    REQUIRE(option->upgrade == upgrading);
                    REQUIRE(rm::app::submitBuildOption(job.scene, job.content, who.builder, 0,
                        static_cast<rm::TickIndex>(tick), *option));
                    advance();
                    const auto construction = std::ranges::find_if(job.scene.building,
                        [&](const auto& build) { return build.blueprintIndex == types[target]; });
                    REQUIRE(construction != job.scene.building.end());
                    CHECK(construction->builder == previous);
                    CHECK(construction->cost.mass == defs[target].buildCostMass);
                    CHECK(construction->cost.energy == defs[target].buildCostEnergy);
                    CHECK(construction->totalBuildTime == defs[target].buildTime);
                    REQUIRE(construction->cost.mass > rm::sim::Mag{});
                    REQUIRE(construction->cost.energy > rm::sim::Mag{});
                    CHECK(construction->upgradeOf == (upgrading ? previous : rm::sim::UnitId{}));
                    if (upgrading) {
                        CHECK(construction->position[0] == foundation.x);
                        CHECK(construction->position[2] == foundation.z);
                    }
                    const auto completed = [&] {
                        for (rm::UnitIndex slot = 0; slot < job.scene.store.slotCount(); ++slot)
                            if (job.scene.store.slotAlive(slot) && job.scene.store.typeAt(slot) == types[target])
                                return true;
                        return false;
                    };
                    const int deadline = tick + static_cast<int>(
                        rm::app::gAppTickRate.ticks(rm::sim::Seconds{1200}));
                    while (!completed() && tick < deadline) advance();
                    REQUIRE(completed());
                    REQUIRE(job.scene.store.alive(selection.front()));
                    CHECK(job.scene.store.typeAt(selection.front().index) == types[tier]);
                    if (upgrading) {
                        CHECK_FALSE(job.scene.store.alive(previous));
                        CHECK(selection.front() != previous);
                        if (selection.front().index == previous.index)
                            CHECK(selection.front().generation != previous.generation);
                        CHECK(job.scene.store.transforms()[selection.front().index].x == foundation.x);
                        CHECK(job.scene.store.transforms()[selection.front().index].z == foundation.z);
                    } else {
                        CHECK(selection.front() == previous);
                        CHECK(job.scene.store.liveCount() == tier + 1);
                    }
                }
            }
        }
    }
}

TEST_CASE("a retail engineer assists a retail structure's own upgrade",
          "[corpus][assist-upgrade][headless-ui]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    // The pair a player right-clicks an engineer onto mid-upgrade: a T1 mex becoming
    // T2, and a T1 land factory becoming T2. Same ladder, two different pads.
    for (const auto& pair : {std::pair{"UEB1103", "UEB1202"}, std::pair{"UEB0101", "UEB0201"}}) {
        const std::string baseId = pair.first;
        const std::string nextId = pair.second;
        DYNAMIC_SECTION(baseId) {
            Scenario job;
            const auto base = rm::unitbp::loadFile(root / baseId / (baseId + "_unit.bp"));
            const auto next = rm::unitbp::loadFile(root / nextId / (nextId + "_unit.bp"));
            const auto eng = rm::unitbp::loadFile(root / "UEL0105/UEL0105_unit.bp");
            REQUIRE(base);
            REQUIRE(next);
            REQUIRE(eng);
            job.scene.roster = rm::data::Roster::build(
                std::vector{*base, *next, *eng},
                std::vector<std::string>{baseId, nextId, "UEL0105"});
            job.scene.armies[0].faction = rm::sim::Faction::Uef;
            job.scene.economies[0].stored = {.mass = rm::sim::magFromFloat(100000.0f),
                                             .energy = rm::sim::magFromFloat(100000.0f)};
            const auto structure = job.spawn(*base, 300, 300);
            const auto engineer = job.spawn(*eng, 310, 300);
            const auto nextType = job.registerType(*next);
            auto runner = job.runner();

            // The upgrade through the build panel's own path — SubmitAtBuilder aims the
            // Build at the structure's pad — then the engineer's right-click assist.
            std::vector<rm::ui::BuildOption> options;
            rm::app::BuildSelection who;
            rm::app::gatherBuildOptions(job.scene, structure, rm::ui::neutralTheme(),
                                        options, who);
            const auto option = std::ranges::find(options, nextId,
                                                  &rm::ui::BuildOption::id);
            REQUIRE(option != options.end());
            REQUIRE(option->upgrade);
            REQUIRE(rm::app::submitBuildOption(job.scene, job.content, who.builder, 0, 0,
                                               *option));
            const std::array<rm::sim::UnitId, 1> helpers{engineer};
            REQUIRE(rm::app::issueAssist(job.scene, helpers, 0, 0, structure, false));
            (void)rm::app::advanceMatch(runner, 0, 0);

            const auto row = std::ranges::find_if(job.scene.building, [&](const auto& work) {
                return work.blueprintIndex == static_cast<std::size_t>(nextType)
                       && !work.finished();
            });
            REQUIRE(row != job.scene.building.end());
            CHECK(row->upgradeOf == structure);
            CHECK(row->builder == structure);
            CHECK(row->assistPerTick > rm::sim::Mag{});
        }
    }
}

TEST_CASE("script-gated enhancement weapons parse as enhancement-gated",
          "[corpus][enhancement-weapon][headless-ui]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    // The Seraphim ACU and SACU carry a counted tactical launcher their scripts disable
    // in OnCreate — `SetWeaponEnabledByLabel('Missile', false)` — until the `Missile`
    // enhancement turns it on. The blueprint never states `EnabledByEnhancement`, so the
    // parser infers the gate from Label naming an enhancement. UAL0001's ChronoDampener
    // and UEL0001's two silos state the field outright — controls for the inference.
    const std::map<std::string, std::vector<std::string>> expected{
        {"XSL0001", {"Missile"}},
        {"XSL0301", {"Missile"}},
        {"UAL0001", {"ChronoDampener"}},
        {"UEL0001", {"TacMissile", "TacNukeMissile"}},
    };
    for (const auto& [unit, gated] : expected) {
        DYNAMIC_SECTION(unit) {
            const auto parsed = rm::unitbp::loadFile(root / unit / (unit + "_unit.bp"));
            REQUIRE(parsed);
            for (const rm::unitdef::Weapon& weapon : parsed->weapons) {
                const bool want = std::ranges::find(gated, weapon.label) != gated.end();
                CHECK(weapon.enabledByEnhancement == want);
            }
            // The gated launcher also keeps its teeth out of both fire paths.
            const auto missile = std::ranges::find_if(
                parsed->weapons, [&](const rm::unitdef::Weapon& weapon) {
                    return std::ranges::find(gated, weapon.label) != gated.end();
                });
            REQUIRE(missile != parsed->weapons.end());
            CHECK(!missile->fires());  // gated: the enhancement gate keeps it out of the fire path
            CHECK(!missile->manuallyFired());
        }
    }
}

TEST_CASE("retail engineers place naval yards in water and complete them",
          "[corpus][naval-placement][headless-ui]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    for (const std::string prefix : {"UE", "UA", "UR", "XS"}) {
        DYNAMIC_SECTION(prefix) {
            const std::string engineerId = prefix + "L0105", yardId = prefix + "B0103";
            const auto engineer = rm::unitbp::loadFile(root / engineerId / (engineerId + "_unit.bp"));
            const auto yard = rm::unitbp::loadFile(root / yardId / (yardId + "_unit.bp"));
            REQUIRE(engineer);
            REQUIRE(yard);
            auto field = flatField();
            // Land west of x=320, deep water east of x=448, with a traversable shore.
            for (int z = 0; z < field.verticesZ(); ++z)
                for (int x = 0; x < field.verticesX(); ++x)
                    field.raw[static_cast<std::size_t>(z * field.verticesX() + x)] =
                        static_cast<std::uint16_t>(std::clamp(56 - x, 0, 16) * 2);
            Scenario job(std::move(field), true, 16);
            job.scene.armies[0].faction = *rm::data::factionOf(*engineer);
            job.scene.roster = rm::data::Roster::build(std::vector{*engineer, *yard},
                                                    std::vector{engineerId, yardId});
            const auto builder = job.spawn(*engineer, 280, 300);
            const auto product = job.registerType(*yard);
            std::vector<rm::ui::BuildOption> options;
            rm::app::BuildSelection who;
            rm::app::gatherBuildOptions(job.scene, builder, rm::ui::neutralTheme(), options, who);
            const auto found = std::ranges::find(options, yardId, &rm::ui::BuildOption::id);
            REQUIRE(found != options.end());
            CHECK(rm::ui::buildOptionAction(*found, who.role) == rm::ui::BuildOptionAction::ArmPlacement);
            const auto& grid = job.passability.gridForBuild(job.scene, product,
                job.scene.store.typeAt(builder.index));
            const auto fits = [&](int x) {
                return rm::sim::buildSitePlaceable(grid, rm::sim::Fx::fromInt(x),
                    rm::sim::Fx::fromInt(300), rm::sim::fxFromFloat(yard->collisionRadiusElmos),
                    job.scene.store, job.scene.catalog, job.scene.building);
            };
            CHECK_FALSE(fits(200));
            REQUIRE(fits(540));
            auto runner = job.runner();
            bool queued = false;
            SECTION("place immediately from land") {}
            SECTION("place after a queued move") {
                queued = true;
                REQUIRE(rm::app::issueMove(job.scene, builder, 0, 0,
                    rm::sim::Fx::fromInt(300), rm::sim::Fx::fromInt(300)));
            }
            REQUIRE(rm::app::issueBuild(job.scene, builder, 0, 0, product,
                rm::sim::Fx::fromInt(540), rm::sim::Fx::fromInt(300), queued));
            bool completed = false;
            const int deadline = static_cast<int>(rm::app::gAppTickRate.ticks(rm::sim::Seconds{600}));
            for (int tick = 0; tick < deadline && !completed; ++tick) {
                job.scene.economies[0].stored = rm::app::kStartingStorage;
                (void)rm::app::advanceMatch(runner, tick, 0);
                for (rm::UnitIndex slot = 0; slot < job.scene.store.slotCount(); ++slot)
                    if (job.scene.store.slotAlive(slot) && job.scene.store.typeAt(slot) == product)
                        completed = true;
            }
            CHECK(completed);
        }
    }
}

TEST_CASE("SCMP_009 engineers complete a shipyard and three AUTO MEX deposits headlessly",
          "[corpus][retail-workflows][headless-ui]") {
    const auto root = corpusRoot();
    const auto install = rm::test::retailInstall();
    const auto mapPath = install / "maps/SCMP_009/SCMP_009.scmap";
    if (!std::filesystem::exists(mapPath) || !std::filesystem::is_directory(root))
        SKIP("retail SCMP_009 and extracted unit corpus required");
    const auto map = rm::scmap::loadFile(mapPath);
    REQUIRE(map);
    REQUIRE(map->hasWater);
    const auto save = rm::scenario::findSaveBesideMap(mapPath);
    REQUIRE(save);
    const auto starts = rm::scenario::loadStartPositionsFile(*save);
    REQUIRE(starts);
    REQUIRE(starts->size() >= 2);
    std::ifstream file(*save);
    const std::string text{std::istreambuf_iterator<char>{file}, {}};
    const auto markers = rm::scenario::loadMarkers(text);
    REQUIRE(markers);
    for (const std::string prefix : {"UE", "UA", "UR", "XS"}) {
        DYNAMIC_SECTION(prefix) {
            Scenario job(map->field, map->hasWater, map->waterElevation);
            std::vector<rm::unitdef::UnitDef> defs;
            std::vector<std::string> ids;
            for (const char* suffix : {"L0105", "B0103", "B1103", "B1102"}) {
                ids.push_back(prefix + suffix);
                const auto def = rm::unitbp::loadFile(root / ids.back() / (ids.back() + "_unit.bp"));
                REQUIRE(def);
                defs.push_back(*def);
            }
            job.scene.armies[0].faction = *rm::data::factionOf(defs.front());
            job.scene.roster = rm::data::Roster::build(defs, ids);
            const auto engineer = job.spawn(defs[0], starts->front().x, starts->front().z);
            const auto shipyard = job.registerType(defs[1]);
            const auto mex = job.registerType(defs[2]);
            const auto hydro = job.registerType(defs[3]);
            for (const auto& marker : *markers) {
                const auto kind = rm::app::depositKind(marker);
                if (kind != rm::unitdef::BuildRestriction::None)
                    job.scene.resourceDeposits.push_back({kind,
                        rm::sim::fxFromFloat(marker.position[0]), rm::sim::fxFromFloat(marker.position[2])});
            }
            const auto& waterGrid = job.passability.gridForBuild(job.scene, shipyard,
                job.scene.store.typeAt(engineer.index));
            const auto& approachGrid = job.passability.gridFor(job.scene,
                job.scene.store.typeAt(engineer.index));
            std::optional<std::array<float, 2>> site;
            float distance = std::numeric_limits<float>::max();
            // Same deterministic nearest-water search as the native acceptance driver.
            for (float z = 64; z < job.field.depthElmos() - 64; z += 32)
                for (float x = 64; x < job.field.widthElmos() - 64; x += 32) {
                    const auto candidate = rm::app::snapBuildSite(job.scene, shipyard, {x, z});
                    const float dx = candidate[0] - starts->front().x;
                    const float dz = candidate[1] - starts->front().z;
                    const float squared = dx * dx + dz * dz;
                    if (squared >= distance || !rm::sim::buildSitePlaceable(waterGrid,
                        rm::sim::fxFromFloat(candidate[0]), rm::sim::fxFromFloat(candidate[1]),
                        rm::sim::fxFromFloat(defs[1].collisionRadiusElmos), job.scene.store,
                        job.scene.catalog, job.scene.building)) continue;
                    if (rm::sim::findPath(approachGrid,
                        rm::sim::fxFromFloat(starts->front().x), rm::sim::fxFromFloat(starts->front().z),
                        rm::sim::fxFromFloat(candidate[0]), rm::sim::fxFromFloat(candidate[1])).empty()) continue;
                    distance = squared;
                    site = candidate;
                }
            REQUIRE(site);
            auto runner = job.runner();
            runner.markers = *markers;
            runner.starts = *starts;
            const auto count = [&](rm::UnitTypeIndex type) {
                std::size_t total = 0;
                for (rm::UnitIndex slot = 0; slot < job.scene.store.slotCount(); ++slot)
                    if (job.scene.store.slotAlive(slot) && job.scene.armyOf(slot) == 0
                        && job.scene.store.typeAt(slot) == type) ++total;
                return total;
            };
            int tick = 0;
            const auto step = [&] {
                // Isolate geography and command flow; no blueprint costs or rates are changed.
                job.scene.economies[0].stored = rm::app::kStartingStorage;
                (void)rm::app::advanceMatch(runner, tick++, 0);
            };
            REQUIRE(rm::app::issueBuild(job.scene, engineer, 0, 0, shipyard,
                rm::sim::fxFromFloat((*site)[0]), rm::sim::fxFromFloat((*site)[1])));
            const int limit = static_cast<int>(rm::app::gAppTickRate.ticks(rm::sim::Seconds{1800}));
            while (tick < limit && count(shipyard) == 0) step();
            REQUIRE(count(shipyard) == 1);
            const int builtAt = tick;
            const auto frame = rm::ui::frameLayout(rm::ui::UiViewport::full(1280, 900));
            const auto rack = rm::ui::commandRackLayout(frame, true);
            const auto cell = rm::ui::commandCellOrigin(rack,
                rm::ui::rackSlotFor(rm::ui::RackAction::AutoExpand));
            const std::array selection{engineer};
            const auto toggle = [&] {
                return rm::app::submitAutoExpandControl(runner, selection, frame,
                    cell[0] + rack.cellWidth / 2, cell[1] + rack.cellHeight / 2);
            };
            REQUIRE(toggle() == std::optional{true});
            while (tick < builtAt + limit && count(mex) + count(hydro) < 3) step();
            REQUIRE(count(mex) + count(hydro) >= 3);
            REQUIRE(toggle() == std::optional{false});
            CHECK_FALSE(rm::app::autoExpanding(runner, engineer));
            std::printf("retail workflows: %s SCMP_009 shipyard at %.0f,%.0f completed tick %d; "
                        "three deposits completed tick %d PASS\n", prefix.c_str(),
                        static_cast<double>((*site)[0]), static_cast<double>((*site)[1]), builtAt, tick);
        }
    }
}

TEST_CASE("a retail Tigershark dives and surfaces through logged commands",
          "[corpus][submarine][headless-ui]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    const auto sub = rm::unitbp::loadFile(root / "UES0203/UES0203_unit.bp");
    REQUIRE(sub);
    Scenario job(flatField(), true, 80);
    const auto unit = job.spawn(*sub, 300, 300);
    using rm::sim::Fx;
    using rm::sim::CommandKind;
    auto& motion = job.scene.store.motion()[unit.index];
    REQUIRE(motion.surfaceWater);
    REQUIRE(motion.submersible);
    REQUIRE(motion.submerged);
    CHECK(motion.submarineOffset == Fx::fromInt(-12));
    CHECK(sub->diveSurfaceSpeedElmosPerSecond == 8.0f);
    const std::array<const rm::unitdef::UnitDef*, 1> selected{&*sub};
    CHECK(rm::ui::commandAvailability(selected)[6]);
    const auto plasma = std::ranges::find(sub->weapons, "PlasmaGun", &rm::unitdef::Weapon::label);
    const auto torpedo = std::ranges::find(sub->weapons, "Torpedo01", &rm::unitdef::Weapon::label);
    REQUIRE(plasma != sub->weapons.end());
    REQUIRE(torpedo != sub->weapons.end());
    CHECK_FALSE(plasma->canTarget(false, false, true));
    CHECK(plasma->canTarget(false, false, false));
    CHECK_FALSE(plasma->canTarget(false, true, false));
    CHECK(torpedo->canTarget(false, true, true));
    CHECK(torpedo->canTarget(false, true, false));
    auto runner = job.runner();
    int tick = 0;
    const auto step = [&] { (void)rm::app::advanceMatch(runner, tick++, 0); };
    const auto issue = [&](CommandKind kind, rm::PlayerIndex player = 0) {
        const auto submitted = rm::app::submitCommand(job.scene, rm::sim::CommandIssue{
            .tick = static_cast<rm::TickIndex>(tick), .source = 0, .player = player, .kind = kind,
            .units = {unit}, .targetX = Fx::fromInt(400), .targetZ = Fx::fromInt(400)});
        CHECK(static_cast<bool>(submitted) == (player == 0));
        step();
    };
    step();
    CHECK(job.scene.store.transforms()[unit.index].y == Fx::fromInt(68));
    issue(CommandKind::Dive, 1);  // another army cannot surface our submarine
    CHECK(motion.diveTargetSubmerged);
    issue(CommandKind::Dive);
    CHECK_FALSE(motion.diveTargetSubmerged);
    CHECK(motion.submerged);
    CHECK(motion.submarineOffset > Fx::fromInt(-12));
    issue(CommandKind::Dive);  // current Sub layer still chooses Water
    CHECK_FALSE(motion.diveTargetSubmerged);
    SECTION("surface then dive, committing weapons only at the endpoint") {
        issue(CommandKind::Move);
        CHECK_FALSE(motion.diveTargetSubmerged);
        issue(CommandKind::Stop);
        CHECK_FALSE(motion.diveTargetSubmerged);
        for (int i = 0; i < 600 && motion.submerged; ++i) {
            CHECK_FALSE(plasma->canTarget(false, false, motion.submerged));
            step();
        }
        REQUIRE_FALSE(motion.submerged);
        CHECK(job.scene.store.transforms()[unit.index].y == Fx::fromInt(80));
        issue(CommandKind::Dive);
        CHECK(motion.diveTargetSubmerged);
        CHECK_FALSE(motion.submerged);
        issue(CommandKind::Dive);
        CHECK(motion.diveTargetSubmerged);
        for (int i = 0; i < 600 && !motion.submerged; ++i) {
            CHECK(plasma->canTarget(false, false, motion.submerged));
            step();
        }
        REQUIRE(motion.submerged);
        CHECK(job.scene.store.transforms()[unit.index].y == Fx::fromInt(68));
    }
    SECTION("save/load continues either transition with identical hashes") {
        SECTION("surfacing") {}
        SECTION("diving") {
            for (int i = 0; i < 600 && motion.submerged; ++i) step();
            REQUIRE_FALSE(motion.submerged);
            issue(CommandKind::Dive);
        }
        const auto saved = rm::sim::SaveState::decode(rm::sim::SaveState::encode({
            .tick = static_cast<rm::TickIndex>(tick), .random = runner.match.random.snapshot(),
            .pathServiceBeats = runner.pathService.serviceBeats(),
            .units = job.scene.store.snapshot(),
            .economyArmies = rm::sim::EconomyArmyState::capture(runner.match)}));
        REQUIRE(saved);
        Scenario resumed(flatField(), true, 80);
        (void)resumed.registerType(*sub);
        resumed.scene.store = rm::sim::UnitStore{saved->units};
        REQUIRE(rm::sim::hashMatch(job.scene.store, runner.match)
            == rm::sim::hashMatch(resumed.scene.store, runner.match));
        auto continued = resumed.runner();
        saved->economyArmies->restore(continued.match, resumed.scene.economies, resumed.scene.commandersEver);
        continued.match.random = rm::sim::RandomStream{saved->random};
        continued.pathService.restoreServiceBeats(saved->pathServiceBeats);
        continued.match.pathService = &continued.pathService;
        for (int i = 0; i < 600; ++i) {
            INFO("continuation tick " << tick << " step " << i);
            REQUIRE(rm::sim::hashMatch(job.scene.store, runner.match)
                == rm::sim::hashMatch(resumed.scene.store, continued.match));
            (void)rm::app::advanceMatch(continued, tick, 0);
            step();
        }
    }
    const auto path = std::filesystem::temp_directory_path()
        / ("rm-submarine-" + std::to_string(::getpid()) + ".commands");
    REQUIRE(rm::sim::writeCommandLog(job.scene.commands, path.string()));
    const auto log = rm::sim::readCommandLog(path.string());
    REQUIRE(log);
    CHECK(log->size() == job.scene.commands.size());
    CHECK(std::ranges::any_of(log->all(), [](const auto& order) {
        return order.kind == CommandKind::Dive;
    }));
    Scenario replayed(flatField(), true, 80);
    (void)replayed.spawn(*sub, 300, 300);
    auto playback = replayed.runner();
    playback.replay = &*log;
    for (int frame = 0; frame < tick; ++frame) {
        (void)rm::app::advanceMatch(playback, frame, 0);
    }
    CHECK(rm::sim::hashMatch(job.scene.store, runner.match)
        == rm::sim::hashMatch(replayed.scene.store, playback.match));
    std::filesystem::remove(path);

}

TEST_CASE("Tigershark depth clamps above the seabed and its plasma waits for Water",
          "[corpus][submarine]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    const auto sub = rm::unitbp::loadFile(root / "UES0203/UES0203_unit.bp");
    const auto ship = rm::unitbp::loadFile(root / "UES0103/UES0103_unit.bp");
    REQUIRE(sub);
    REQUIRE(ship);
    using rm::sim::Fx;
    SECTION("shallow seabed limits authored depth") {
        Scenario job(flatField(), true, 4);
        const auto unit = job.spawn(*sub, 300, 300);
        auto runner = job.runner();
        for (int tick = 0; tick < 600; ++tick) (void)rm::app::advanceMatch(runner, tick, 0);
        CHECK(job.scene.store.motion()[unit.index].submerged);
        CHECK(job.scene.store.motion()[unit.index].submarineOffset == Fx::fromInt(-2));
        CHECK(job.scene.store.transforms()[unit.index].y == Fx::fromInt(2));
    }
    SECTION("actual fire pass uses the source's committed layer") {
        Scenario job(flatField(), true, 80);
        const auto unit = job.spawn(*sub, 300, 300);
        const auto target = job.spawn(*ship, 300, 350, 1);
        const auto terrain = job.scene.terrain(job.field);
        job.scene.store.reindex(Fx::fromInt(64));
        rm::sim::placeOnMotionLayer(job.scene.store.transforms()[target.index],
            job.scene.store.motion()[target.index], terrain);
        auto& motion = job.scene.store.motion()[unit.index];
        rm::TickIndex fireTick = 0;
        const auto firesPlasma = [&] {
            job.scene.store.health()[unit.index].reloadRemaining.assign(sub->weapons.size(), 0);
            rm::sim::EventQueue events;
            std::vector<rm::sim::Projectile> shots;
            // `C-093`: a failed scan reschedules by the weapon's
            // TargetCheckInterval (2s on this gun ≈ 21 ticks), so each probe
            // stands a full cadence apart — the submerged probes' misses must
            // not gate the surfaced one.
            (void)rm::sim::fireWeapons(job.scene.store, job.scene.catalog, job.scene.armies,
                shots, rm::app::gAppTickRate, &events, nullptr, nullptr, fireTick);
            fireTick += 100;
            return std::ranges::any_of(events.all(), [&](const auto& event) {
                return event.visualId == sub->name + ":PlasmaGun";
            });
        };
        rm::sim::tick(job.scene.store.transforms(), job.scene.store.motion(), terrain);
        CHECK_FALSE(firesPlasma());
        motion.diveTargetSubmerged = false;
        rm::sim::tick(job.scene.store.transforms(), job.scene.store.motion(), terrain);
        CHECK_FALSE(firesPlasma());
        for (int tick = 0; tick < 600 && motion.submerged; ++tick)
            rm::sim::tick(job.scene.store.transforms(), job.scene.store.motion(), terrain);
        REQUIRE_FALSE(motion.submerged);
        CHECK(firesPlasma());
        motion.diveTargetSubmerged = true;
        rm::sim::tick(job.scene.store.transforms(), job.scene.store.motion(), terrain);
        CHECK(firesPlasma());
        for (int tick = 0; tick < 600 && !motion.submerged; ++tick)
            rm::sim::tick(job.scene.store.transforms(), job.scene.store.motion(), terrain);
        REQUIRE(motion.submerged);
        CHECK_FALSE(firesPlasma());
    }
}

TEST_CASE("retail interceptor combat tuning reaches its spawned mover", "[corpus][air-combat]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto def = rm::unitbp::loadFile(root / "UEA0102/UEA0102_unit.bp");
    REQUIRE(def);
    const auto motion = rm::app::motionFor(*def, 0);
    CHECK(motion.airTurnSpeed == rm::sim::Fx::fromRatio(3, 2));
    CHECK(motion.airCombatTurnSpeed == rm::sim::Fx::fromRatio(3, 2));
    CHECK(motion.airKTurn == rm::sim::kFxOne);
    CHECK(motion.airKTurnDamping == rm::sim::Fx::fromRatio(3, 2));
    CHECK(motion.airKRoll == rm::sim::Fx::fromInt(2));
    CHECK(motion.airBankFactor == rm::sim::Fx::fromInt(2));
    CHECK(motion.airBreakOffTrigger == rm::sim::Fx::fromInt(120));
    CHECK(motion.airBreakOffDistance == rm::sim::Fx::fromInt(40));
    CHECK(motion.airMinChangeTicks == 30);
    CHECK(motion.airMaxChangeTicks == 60);
}

TEST_CASE("a saved interceptor continues its turns with the same random stream",
          "[corpus][air-combat][save-state]") {
    using rm::sim::Fx;
    using State = rm::sim::MoveState::AirCombatState;
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto def = rm::unitbp::loadFile(root / "UEA0102/UEA0102_unit.bp");
    REQUIRE(def);
    Scenario live;
    const auto fighter = live.spawn(*def, 400, 400);
    const auto target = live.spawn(*def, 400, 200, 1);
    // Isolate the aircraft controller: no outstanding projectile state at the save.
    // Reload timers are ordinary serialized state; blueprint weapons stay unmodified.
    for (auto id : {fighter, target}) {
        live.scene.store.health()[id.index].reloadRemaining.assign(def->weapons.size(), 10000);
        live.scene.store.motion()[id.index].idleLandThreshold = 10000;
    }
    const std::array selection{fighter};
    REQUIRE(rm::app::issueAttack(live.scene, selection, 0, 0, target,
        Fx::fromInt(400), Fx::fromInt(200)));
    auto runner = live.runner();
    for (int tick = 0; tick < 10; ++tick) (void)rm::app::advanceMatch(runner, tick, 0);
    REQUIRE(live.scene.store.motion()[fighter.index].airCombatState >= State::HardTurn);
    REQUIRE(live.scene.store.motion()[fighter.index].airCombatDeadline > 10);
    REQUIRE(live.scene.projectiles.empty());
    SECTION("continue a sustained turn") {}
    SECTION("continue an off-map recovery") {
        live.scene.store.transforms()[fighter.index].x = Fx::fromInt(-20);
        (void)rm::app::advanceMatch(runner, 10, 0);
        REQUIRE(live.scene.store.motion()[fighter.index].airCombatState == State::Recovery);
    }
    const auto saved = rm::sim::SaveState::decode(rm::sim::SaveState::encode({
        .tick = runner.pathService.serviceBeats(), .random = runner.match.random.snapshot(),
        .pathServiceBeats = runner.pathService.serviceBeats(), .units = live.scene.store.snapshot(),
        .economyArmies = rm::sim::EconomyArmyState::capture(runner.match)}));
    REQUIRE(saved);
    Scenario resumed;
    (void)resumed.registerType(*def);
    (void)resumed.registerType(*def);
    resumed.scene.store = rm::sim::UnitStore{saved->units};
    auto continued = resumed.runner();
    saved->economyArmies->restore(continued.match, resumed.scene.economies, resumed.scene.commandersEver);
    continued.match.random = rm::sim::RandomStream{saved->random};
    continued.pathService.restoreServiceBeats(saved->pathServiceBeats);
    continued.match.pathService = &continued.pathService;
    REQUIRE(rm::sim::hashMatch(live.scene.store, runner.match)
        == rm::sim::hashMatch(resumed.scene.store, continued.match));
    std::array<bool, 8> seen{};
    for (int tick = static_cast<int>(saved->tick); tick < 610; ++tick) {
        (void)rm::app::advanceMatch(runner, tick, 0);
        (void)rm::app::advanceMatch(continued, tick, 0);
        INFO("air continuation tick " << tick);
        REQUIRE(rm::sim::hashMatch(live.scene.store, runner.match)
            == rm::sim::hashMatch(resumed.scene.store, continued.match));
        seen[static_cast<std::size_t>(live.scene.store.motion()[fighter.index].airCombatState)] = true;
    }
    CHECK(seen[static_cast<std::size_t>(State::BreakOff)]);
    CHECK(live.scene.projectiles.empty());
    CHECK(live.scene.store.motion()[fighter.index].moving);
}

TEST_CASE("a combat Guard escorts and fights without becoming a builder",
          "[corpus][guard]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto tank = rm::unitbp::loadFile(root / "UEL0201/UEL0201_unit.bp");
    const auto generator = rm::unitbp::loadFile(root / "UEB1101/UEB1101_unit.bp");
    REQUIRE(tank);
    REQUIRE(generator);
    REQUIRE_FALSE(tank->isBuilder());
    Scenario scenario;
    scenario.scene.intel.configure(2, rm::sim::Fx::fromInt(1024), rm::sim::Fx::fromInt(1024),
        rm::sim::VisionStyle::ForgedAlliance);
    const auto guard = scenario.spawn(*tank, 100, 200);
    const auto guarded = scenario.spawn(*generator, 300, 200);
    const auto target = scenario.spawn(*generator, 340, 200, 1);
    const std::array guards{guard};
    REQUIRE(rm::app::issueGuard(scenario.scene, guards, 0, 0, guarded));
    REQUIRE(rm::app::issueMove(scenario.scene, guard, 0, 0,
        rm::sim::Fx::fromInt(700), rm::sim::Fx::fromInt(200), true));
    auto runner = scenario.runner();
    std::size_t shots = 0;
    for (int tick = 0; tick < 100; ++tick) {
        shots += rm::app::advanceMatch(runner, tick, 0).shotsFired;
    }
    REQUIRE(scenario.scene.store.orders()[guard.index].active());
    CHECK(scenario.scene.store.orders()[guard.index].active()->kind() == rm::sim::CommandKind::Guard);
    CHECK(scenario.scene.store.transforms()[guard.index].x > rm::sim::Fx::fromInt(100));
    CHECK(scenario.scene.intel.sees(0, rm::sim::IntelKind::Vision,
        rm::sim::Fx::fromInt(340), rm::sim::Fx::fromInt(200)));
    CHECK(shots > 0);
    CHECK((!scenario.scene.store.alive(target)
        || scenario.scene.store.health()[target.index].current < generator->health));
    CHECK(scenario.scene.building.empty());
    CHECK(scenario.scene.catalog.rates(scenario.scene.store.typeAt(guard.index)).buildPerTick
        == rm::sim::Mag{});
    const auto guardOrder = scenario.scene.store.orders()[guard.index].active()->payload().id;
    CHECK(guardOrder == scenario.scene.commands.all().front().id);
    rm::sim::RandomStream random{std::uint32_t{1}};
    const auto saved = rm::sim::SaveState::decode(rm::sim::SaveState::encode({
        .random = random.snapshot(), .units = scenario.scene.store.snapshot()}));
    REQUIRE(saved);
    REQUIRE(saved->units.sharedCommands.size() == 2);
    CHECK(saved->units.sharedCommands.front().kind == rm::sim::CommandKind::Guard);

    Scenario replay;
    replay.scene.intel.configure(2, rm::sim::Fx::fromInt(1024), rm::sim::Fx::fromInt(1024),
        rm::sim::VisionStyle::ForgedAlliance);
    (void)replay.spawn(*tank, 100, 200);
    (void)replay.spawn(*generator, 300, 200);
    (void)replay.spawn(*generator, 340, 200, 1);
    auto replayRunner = replay.runner();
    replayRunner.replay = &scenario.scene.commands;
    for (int tick = 0; tick < 100; ++tick) {
        (void)rm::app::advanceMatch(replayRunner, tick, 0);
    }
    CHECK(rm::sim::hashMatch(replay.scene.store, replayRunner.match)
        == rm::sim::hashMatch(scenario.scene.store, runner.match));
    scenario.scene.store.kill(guarded);
    (void)rm::app::advanceMatch(runner, 100, 0);
    REQUIRE(scenario.scene.store.orders()[guard.index].active());
    CHECK(scenario.scene.store.orders()[guard.index].active()->kind() == rm::sim::CommandKind::Move);
}

TEST_CASE("Guard validates capability ownership alliance and target lifetime", "[corpus][guard]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto tank = rm::unitbp::loadFile(root / "UEL0201/UEL0201_unit.bp");
    REQUIRE(tank);
    for (const std::string condition : {"ally", "enemy", "self", "dead", "forbidden", "unauthorized"}) {
        DYNAMIC_SECTION(condition) {
            Scenario scenario;
            scenario.scene.armies[1].alliance = 0;
            auto actorDef = *tank;
            if (condition == "forbidden") {
                actorDef.commandCapsDeclared = true;
                actorDef.commandCaps.clear();
            }
            const auto guard = scenario.spawn(actorDef, 200, 200);
            auto target = scenario.spawn(*tank, 240, 200, 1);
            if (condition == "enemy") scenario.scene.armies[1].alliance = 1;
            if (condition == "self") target = guard;
            if (condition == "dead") scenario.scene.store.kill(target);
            const std::array guards{guard};
            (void)rm::app::issueGuard(scenario.scene, guards,
                condition == "unauthorized" ? 1 : 0, 0, target);
            auto runner = scenario.runner();
            (void)rm::app::advanceMatch(runner, 0, 0);
            CHECK(scenario.scene.store.orders()[guard.index].empty() == (condition != "ally"));
            if (condition == "ally") {
                scenario.scene.armies[1].alliance = 1;
                (void)rm::app::advanceMatch(runner, 1, 0);
                CHECK(scenario.scene.store.orders()[guard.index].empty());
            }
        }
    }
}

TEST_CASE("retail Mantis repairs an ally without gaining reclaim capability",
          "[corpus][exceptional]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto mantis = rm::unitbp::loadFile(root / "URL0107/URL0107_unit.bp");
    REQUIRE(mantis);
    REQUIRE(mantis->hasCommandCap("RULEUCC_Repair"));
    REQUIRE_FALSE(mantis->hasCommandCap("RULEUCC_Reclaim"));
    Scenario scenario;
    const auto repairer = scenario.spawn(*mantis, 200, 200);
    const auto target = scenario.spawn(*mantis, 215, 200);
    const auto damaged = mantis->health - rm::sim::Mag::fromInt(5);
    scenario.scene.store.health()[target.index].current = damaged;
    auto runner = scenario.runner();
    runner.match.baseStorage = {rm::sim::Mag::fromInt(1000), rm::sim::Mag::fromInt(10000)};
    scenario.scene.economies[0].stored = runner.match.baseStorage;
    const std::array selection{repairer};
    REQUIRE(rm::app::issueRepair(scenario.scene, selection, 0, 0, target));
    const int limit = static_cast<int>(rm::app::gAppTickRate.ticks(rm::sim::Seconds{30}));
    for (int tick = 0; tick < limit; ++tick) {
        (void)rm::app::advanceMatch(runner, tick, 0);
    }
    CHECK(scenario.scene.store.health()[target.index].current == mantis->health);
    CHECK(scenario.scene.store.orders()[repairer.index].empty());
    CHECK(scenario.scene.economies[0].stored.mass < runner.match.baseStorage.mass);
}

TEST_CASE("retail Aurora crosses water above the seabed and returns to land",
          "[corpus][exceptional]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto aurora = rm::unitbp::loadFile(root / "UAL0201/UAL0201_unit.bp");
    REQUIRE(aurora);
    REQUIRE(aurora->motion == rm::unitdef::MotionType::Hover);
    // A shallow channel with gentle shores: no slope barrier can conceal a water-layer bug.
    auto field = flatField();
    for (int z = 0; z < field.verticesZ(); ++z) {
        for (int x = 0; x < field.verticesX(); ++x) {
            const int shore = std::clamp(std::max(40 - x, x - 88), 0, 8);
            field.raw[static_cast<std::size_t>(z * field.verticesX() + x)] =
                static_cast<std::uint16_t>(shore * 2);
        }
    }
    Scenario scenario(std::move(field), true, 8);
    const auto unit = scenario.spawn(*aurora, 160, 200);
    auto runner = scenario.runner();
    REQUIRE(rm::app::issueMove(scenario.scene, unit, 0, 0,
        rm::sim::Fx::fromInt(840), rm::sim::Fx::fromInt(200)));
    bool crossed = false;
    const int limit = static_cast<int>(rm::app::gAppTickRate.ticks(rm::sim::Seconds{60}));
    for (int tick = 0; tick < limit; ++tick) {
        (void)rm::app::advanceMatch(runner, tick, 0);
        const auto& at = scenario.scene.store.transforms()[unit.index];
        if (at.x > rm::sim::Fx::fromInt(350) && at.x < rm::sim::Fx::fromInt(680)) {
            crossed = true;
            REQUIRE(at.y >= rm::sim::Fx::fromInt(8));
        }
    }
    CHECK(crossed);
    const auto& at = scenario.scene.store.transforms()[unit.index];
    CHECK(at.x > rm::sim::Fx::fromInt(820));
    CHECK(at.y >= rm::sim::Fx::fromInt(16));
}

TEST_CASE("projectile parse accepts the native Lifetime spelling", "[capability][guidance]") {
    // Engine schema `RProjectileBlueprintPhysics.Lifetime+0x1f4`
    // (`blueprint_layout.tsv:424`, "Numbers of seconds I'm alive"): 84 shipped
    // `_proj.bp` files author `Lifetime`, including every strategic nuke
    // (`TIFMissileNuke01_proj.bp: Lifetime = 600`); 11 author `LifeTime`.
    const auto traits = rm::unitbp::loadProjectileTraits(R"(
        ProjectileBlueprint { Physics = { Lifetime = 600 } }
    )");
    REQUIRE(traits);
    CHECK(traits->lifeTimeTicks
          == static_cast<int>(rm::app::gAppTickRate.ticks(rm::sim::Seconds{600.0f})));
}

TEST_CASE("projectile guidance does not require a silo economy table", "[capability][guidance]") {
    const auto traits = rm::unitbp::loadProjectileTraits(R"(
        ProjectileBlueprint { Physics = { TrackTarget = true, TurnRate = 80,
            Acceleration = 2, MaxSpeed = 25 } }
    )");
    REQUIRE(traits);
    CHECK(traits->trackTarget);
    CHECK(traits->turnRateDegreesPerSecond == 80.0f);
    CHECK(traits->accelerationElmosPerSecond2 == 16.0f);
    CHECK(traits->maxSpeedElmosPerSecond == 200.0f);
    CHECK(traits->buildTime == rm::sim::Mag{});
}


TEST_CASE("guided shots turn within their budget and do not follow recycled targets", "[guidance]") {
    Scenario scenario;
    rm::unitdef::UnitDef def;
    def.health = rm::sim::Mag::fromInt(100);
    const auto target = scenario.spawn(def, 300, 200, 1);
    scenario.scene.store.transforms()[target.index].y = rm::sim::Fx::fromInt(100);
    rm::sim::Projectile shot;
    shot.position = {rm::sim::Fx::fromInt(200), rm::sim::Fx::fromInt(100), rm::sim::Fx::fromInt(200)};
    shot.velocity[2] = rm::sim::Fx::fromInt(10);
    shot.guidanceTarget = target;
    shot.turnPerTick = rm::app::gAppTickRate.bradPerTick(80.0f * 0.017453292519943295f);
    shot.maxSpeedPerTick = rm::sim::Fx::fromInt(20);
    shot.accelerationPerTickSquared = rm::sim::Fx::fromRatio(16, 100);
    shot.ticksRemaining = static_cast<int>(rm::app::gAppTickRate.ticks(rm::sim::Seconds{1.0f}));
    shot.firedByArmy = 0;
    std::vector shots{shot};
    rm::sim::advanceProjectiles(shots, scenario.scene.store, scenario.scene.armies,
        scenario.scene.terrain(scenario.field), rm::app::gAppTickRate);
    REQUIRE(shots.size() == 1);
    CHECK(shots.front().velocity[0] > rm::sim::Fx{});
    CHECK(rm::sim::fxBearing(shots.front().velocity[0], shots.front().velocity[2])
          <= shot.turnPerTick + 2); // CORDIC/angle quantization, two binary radians.
    CHECK(rm::sim::fxHypot(shots.front().velocity[0], shots.front().velocity[2]) > rm::sim::Fx::fromInt(10));
    scenario.scene.store.kill(target);
    const auto replacement = scenario.spawn(def, 100, 200, 1);
    REQUIRE(replacement.index == target.index);
    REQUIRE(replacement.generation != target.generation);
    const auto velocity = shots.front().velocity;
    rm::sim::advanceProjectiles(shots, scenario.scene.store, scenario.scene.armies,
        scenario.scene.terrain(scenario.field), rm::app::gAppTickRate);
    REQUIRE(shots.size() == 1);
    CHECK(shots.front().velocity == velocity);
}

TEST_CASE("guided projectile state participates in the match hash", "[guidance][state-hash]") {
    Scenario scenario;
    auto runner = scenario.runner();
    scenario.scene.projectiles.resize(1);
    auto& shot = scenario.scene.projectiles.front();
    shot.guidanceTarget = {1, 1};
    shot.turnPerTick = 100;
    const auto original = shot;
    const auto hash = rm::sim::hashMatch(scenario.scene.store, runner.match);
    for (int field = 0; field < 5; ++field) {
        shot = original;
        if (field == 0) ++shot.guidanceTarget.index;
        if (field == 1) ++shot.guidanceTarget.generation;
        if (field == 2) ++shot.turnPerTick;
        if (field == 3) shot.accelerationPerTickSquared = rm::sim::Fx::fromInt(1);
        if (field == 4) shot.maxSpeedPerTick = rm::sim::Fx::fromInt(1);
        CHECK(rm::sim::hashMatch(scenario.scene.store, runner.match) != hash);
    }
}

TEST_CASE("world construction bars follow selection hover progress and sight", "[ui][world-progress]") {
    Scenario scenario;
    rm::unitdef::UnitDef def;
    def.visionRadiusElmos = 100;
    def.health = rm::sim::Mag::fromInt(100);
    const auto builder = scenario.spawn(def, 200, 200);
    scenario.scene.playerArmy = rm::sim::kNoArmy;
    rm::sim::Construction work{
        .buildTimeRemaining = rm::sim::Mag::fromInt(30),
        .totalBuildTime = rm::sim::Mag::fromInt(60),
    };
    work.builder = builder;
    work.blueprintIndex = scenario.scene.store.typeAt(builder.index);
    work.position = {rm::sim::Fx::fromInt(200), {}, rm::sim::Fx::fromInt(200)};
    scenario.scene.building.push_back(work);
    rm::OrbitCamera camera;
    camera.target = simd_make_float3(200, 0, 200);
    camera.distance = 200;
    std::vector<rm::text::Glyph> glyphs(rm::text::kGlyphCount);
    const rm::text::Font font{.glyphs = glyphs, .lineHeight = 18,
        .solidUv = {0.5f, 0.5f, 0.6f, 0.6f}};
    const auto viewport = rm::ui::UiViewport::authored(1600, 900);
    const std::array selected{builder};
    const auto draw = [&](std::span<const rm::sim::UnitId> selection,
                          std::optional<std::array<float, 2>> cursor = std::nullopt) {
        rm::ui::Geometry geometry;
        const auto count = rm::app::appendConstructionBars(geometry, scenario.scene, camera,
            scenario.field, font, viewport, selection, cursor);
        return std::pair{count, geometry};
    };
    CHECK(draw({}).first == 0);
    const auto [count, geometry] = draw(selected);
    REQUIRE(count == 1);
    REQUIRE(geometry.worldOverlay.solid.size() == 12);
    const auto& vertices = geometry.worldOverlay.solid;
    const auto width = [&](std::size_t first) {
        float left = vertices[first].position[0], right = left;
        for (std::size_t i = first; i < first + 6; ++i) {
            left = std::min(left, vertices[i].position[0]);
            right = std::max(right, vertices[i].position[0]);
        }
        return right - left;
    };
    CHECK(width(6) == width(0) / 2);
    const auto extent = viewport.hudExtent();
    CHECK(draw({}, std::array{extent.width / 2, extent.height / 2}).first == 1);
    CHECK(draw({}, std::array{0.0f, 0.0f}).first == 0);
    scenario.scene.building.front().buildTimeRemaining = {};
    CHECK(draw(selected).first == 0);
    scenario.scene.building.front() = work;
    scenario.scene.playerArmy = 0;
    scenario.scene.intel.configure(2, rm::sim::Fx::fromInt(1024), rm::sim::Fx::fromInt(1024),
        rm::sim::VisionStyle::ForgedAlliance);
    CHECK(draw(selected).first == 0);  // selection cannot bypass fog
    scenario.scene.playerArmy = rm::sim::kNoArmy;
    scenario.scene.store.kill(builder);
    CHECK(draw(selected).first == 0);
}

TEST_CASE("a build ghost's adjacency preview labels what each neighbour gains",
          "[ui][adjacency]") {
    // The screenshot path cannot click, so this is the label's regression net: a pgen
    // ghost beside a standing factory must put the factory's discount in the label
    // channel — and nothing at all where no bonus crosses.
    Scenario scenario;
    const auto structure = [](std::string name) {
        rm::unitdef::UnitDef def;
        def.name = std::move(name);
        def.motion = rm::unitdef::MotionType::None;
        def.skirtSquaresX = 2.0f;
        def.skirtSquaresZ = 2.0f;
        def.categories = {"STRUCTURE", "SIZE4"};
        return def;
    };
    rm::unitdef::UnitDef factory = structure("test_factory");
    (void)scenario.spawn(factory, 200, 200);
    rm::unitdef::UnitDef pgen = structure("test_pgen");
    pgen.adjacencyBuffs = "T1PowerGeneratorAdjacencyBuffs";
    const rm::UnitTypeIndex ghostType = scenario.registerType(pgen);

    rm::OrbitCamera camera;
    camera.target = simd_make_float3(200, 0, 200);
    camera.distance = 200;
    std::vector<rm::text::Glyph> glyphs(rm::text::kGlyphCount);
    for (rm::text::Glyph& glyph : glyphs) {
        glyph.advance = 8.0f;
        glyph.width = 6.0f;
        glyph.height = 10.0f;
    }
    const rm::text::Font font{.glyphs = glyphs, .lineHeight = 18,
        .solidUv = {0.5f, 0.5f, 0.6f, 0.6f}};
    const auto viewport = rm::ui::UiViewport::authored(1600, 900);

    // Touching the factory's skirt: the ghost's upkeep discount lands on it, so a label
    // does too — "-6%E" over the factory.
    rm::ui::Geometry geometry;
    const auto preview = rm::app::appendAdjacencyPreview(geometry, scenario.scene, camera,
        scenario.field, font, viewport, ghostType, {216.0f, 200.0f});
    REQUIRE(preview.links.size() == 1);
    CHECK(rm::sim::fxToFloat(preview.links.front().fromGhost.energyUpkeep)
          == Catch::Approx(-0.0625f));
    CHECK(!geometry.label.empty());

    // Out of reach, nothing is drawn: a label where no bonus crosses is a lie.
    rm::ui::Geometry away;
    const auto far = rm::app::appendAdjacencyPreview(away, scenario.scene, camera,
        scenario.field, font, viewport, ghostType, {300.0f, 200.0f});
    CHECK(far.links.empty());
    CHECK(away.label.empty());
}

TEST_CASE("a shift-held queue hangs a predicted time on each node", "[ui][order-times]") {
    // The screenshot path cannot hold a modifier, so this is the label's regression
    // net: two queued moves of 100 elmos at 10 elmos/s must wear "0:10" and "0:20"
    // at their nodes, and an idle unit nothing at all.
    Scenario scenario;
    rm::unitdef::UnitDef def;
    def.name = "test_mover";
    def.speedElmosPerSecond = 10.0f;
    const auto mover = scenario.spawn(def, 200, 200);
    const auto idle = scenario.spawn(def, 600, 200);
    auto& queue = scenario.scene.store.orders()[mover.index];
    (void)queue.give(rm::sim::Command{
        .kind = rm::sim::CommandKind::Move, .queued = true,
        .targetX = rm::sim::Fx::fromInt(300), .targetZ = rm::sim::Fx::fromInt(200)}, true);
    (void)queue.give(rm::sim::Command{
        .kind = rm::sim::CommandKind::Move, .queued = true,
        .targetX = rm::sim::Fx::fromInt(300), .targetZ = rm::sim::Fx::fromInt(300)}, true);
    (void)queue.give(rm::sim::Command{.kind = rm::sim::CommandKind::Stop, .queued = true},
                     true);  // a stop draws no node, so it hangs no label

    rm::OrbitCamera camera;
    camera.target = simd_make_float3(400, 0, 250);
    camera.distance = 600;
    std::vector<rm::text::Glyph> glyphs(rm::text::kGlyphCount);
    for (rm::text::Glyph& glyph : glyphs) {
        glyph.advance = 8.0f;
        glyph.width = 6.0f;
        glyph.height = 10.0f;
    }
    const rm::text::Font font{.glyphs = glyphs, .lineHeight = 18,
        .solidUv = {0.5f, 0.5f, 0.6f, 0.6f}};
    const auto viewport = rm::ui::UiViewport::authored(1600, 900);

    rm::ui::Geometry geometry;
    std::vector<rm::ui::Rect> occupied;
    const auto count = rm::app::appendOrderTimes(geometry, scenario.scene, camera,
        scenario.field, font, viewport, mover.index, &occupied);
    CHECK(count == 2);
    CHECK(!geometry.label.empty());

    // A formation sharing the same waypoints gets one readable label per node.
    const auto wing = scenario.spawn(def, 210, 200);
    auto& wingQueue = scenario.scene.store.orders()[wing.index];
    for (int z : {200, 300}) {
        (void)wingQueue.give(rm::sim::Command{
            .kind = rm::sim::CommandKind::Move, .queued = true,
            .targetX = rm::sim::Fx::fromInt(300), .targetZ = rm::sim::Fx::fromInt(z)}, true);
    }
    CHECK(rm::app::appendOrderTimes(geometry, scenario.scene, camera,
        scenario.field, font, viewport, wing.index, &occupied) == 0);

    rm::ui::Geometry empty;
    CHECK(rm::app::appendOrderTimes(empty, scenario.scene, camera,
        scenario.field, font, viewport, idle.index) == 0);
    CHECK(empty.label.empty());
}

TEST_CASE("a spread move gives each unit its own destination off the click",
          "[orders][spread-move]") {
    // Option-right-click: the blob lands LOOSE — each unit keeps its bearing from the
    // group's centroid at three times the distance — rather than piling onto one
    // AoE-sized point. The queued order stays an ordinary Move so routes and the
    // predicted-time labels keep working unchanged.
    Scenario scenario;
    rm::unitdef::UnitDef def;
    def.name = "test_tank";
    def.speedElmosPerSecond = 10.0f;
    def.health = rm::sim::Mag::fromInt(100);  // live movement fixture: 100 HP, not a corpse
    const auto a = scenario.spawn(def, 200, 200);
    const auto b = scenario.spawn(def, 240, 200);
    const auto c = scenario.spawn(def, 220, 240);
    const rm::sim::UnitId group[]{a, b, c};
    auto runner = scenario.runner();
    int tick = 0;

    // Centroid (220, 213.3); click (500, 500) → destination = click + offset * 3:
    // a lands (440, 460), b (560, 460), c (500, 580).
    CHECK(rm::app::issueSpreadMove(scenario.scene, group, 0,
                                   static_cast<rm::TickIndex>(tick),
                                   rm::sim::Fx::fromInt(500), rm::sim::Fx::fromInt(500),
                                   false));
    (void)rm::app::advanceMatch(runner, tick++, 0);
    const auto head = [&](rm::sim::UnitId id) {
        const auto& entries = scenario.scene.store.orders()[id.index].entries();
        REQUIRE(!entries.empty());
        const rm::sim::QueuedCommand& order = entries.front();
        CHECK(order.kind() == rm::sim::CommandKind::Move);
        return std::pair{rm::sim::fxToFloat(order.targetX()),
                         rm::sim::fxToFloat(order.targetZ())};
    };
    CHECK(head(a).first == Catch::Approx(440.0f).margin(2.0f));
    CHECK(head(a).second == Catch::Approx(460.0f).margin(2.0f));
    CHECK(head(b).first == Catch::Approx(560.0f).margin(2.0f));
    CHECK(head(b).second == Catch::Approx(460.0f).margin(2.0f));
    CHECK(head(c).first == Catch::Approx(500.0f).margin(2.0f));
    CHECK(head(c).second == Catch::Approx(580.0f).margin(2.0f));

    // One unit has nothing to spread from — a spread move of one is a move.
    const rm::sim::UnitId lone[]{a};
    CHECK(rm::app::issueSpreadMove(scenario.scene, lone, 0,
                                   static_cast<rm::TickIndex>(tick),
                                   rm::sim::Fx::fromInt(600), rm::sim::Fx::fromInt(600),
                                   false));
    (void)rm::app::advanceMatch(runner, tick++, 0);
    CHECK(head(a).first == Catch::Approx(600.0f).margin(2.0f));
    CHECK(head(a).second == Catch::Approx(600.0f).margin(2.0f));
}

TEST_CASE("a selected builder's reclaim fields wear their totals", "[ui][reclaim]") {
    // The overlay's regression net: a field of two merged wrecks must put one label in
    // the label channel; ground with nothing reclaimable puts none.
    Scenario scenario;
    rm::unitdef::UnitDef def;
    def.name = "test_engineer";
    def.speedElmosPerSecond = 5.0f;
    const auto engineer = scenario.spawn(def, 200, 200);
    (void)engineer;
    const auto wreck = [&](float x, float z, float mass) {
        return scenario.scene.features.add(rm::sim::Feature{
            .at = {rm::sim::fxFromFloat(x), rm::sim::Fx{}, rm::sim::fxFromFloat(z)},
            .radiusElmos = rm::sim::fxFromFloat(4.0f),
            .massRemaining = rm::sim::magFromFloat(mass)});
    };
    (void)wreck(300.0f, 200.0f, 90.0f);
    (void)wreck(310.0f, 204.0f, 90.0f);   // same cell: one label, priced 180
    (void)wreck(700.0f, 700.0f, 0.0f);    // a bare scorch prices nothing

    rm::OrbitCamera camera;
    camera.target = simd_make_float3(300, 0, 200);
    camera.distance = 400;
    std::vector<rm::text::Glyph> glyphs(rm::text::kGlyphCount);
    for (rm::text::Glyph& glyph : glyphs) {
        glyph.advance = 8.0f;
        glyph.width = 6.0f;
        glyph.height = 10.0f;
    }
    const rm::text::Font font{.glyphs = glyphs, .lineHeight = 18,
        .solidUv = {0.5f, 0.5f, 0.6f, 0.6f}};
    const auto viewport = rm::ui::UiViewport::authored(1600, 900);

    rm::ui::Geometry geometry;
    CHECK(rm::app::appendReclaimLabels(geometry, scenario.scene, camera,
        scenario.field, font, viewport) == 1);
    CHECK(!geometry.label.empty());
}

TEST_CASE("factory panel clicks control the real production queue", "[corpus][ui][production]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus at " + root.string());
    const auto factory = rm::unitbp::loadFile(root / "UEB0101/UEB0101_unit.bp");
    const auto tank = rm::unitbp::loadFile(root / "UEL0201/UEL0201_unit.bp");
    REQUIRE(factory);
    REQUIRE(tank);
    Scenario scenario;
    const auto builder = scenario.spawn(*factory, 200, 200);
    const auto type = scenario.registerType(*tank);
    auto& bank = scenario.scene.economies[0];
    bank.storage = bank.stored = {rm::sim::Mag::fromInt(10000), rm::sim::Mag::fromInt(100000)};
    auto runner = scenario.runner();
    const auto frame = rm::ui::frameLayout(rm::ui::UiViewport::authored(1600, 900));
    const auto rect = rm::ui::productionPanelRect(frame);
    const auto repeat = rm::ui::productionRepeatRect(rect);
    const auto clear = rm::ui::productionClearRect(rect);
    const auto click = [&](rm::ui::Rect button, rm::PlayerIndex player, rm::TickIndex tick) {
        return rm::app::submitProductionControl(scenario.scene, builder, player, tick,
            frame, button.x + 1, button.y + 1);
    };
    REQUIRE(rm::app::gatherProduction(scenario.scene, builder));
    CHECK_FALSE(click(clear, 0, 0));  // idle clear is disabled
    REQUIRE(rm::app::issueBuild(scenario.scene, builder, 0, 0, type,
        rm::sim::Fx::fromInt(240), rm::sim::Fx::fromInt(200), true));
    REQUIRE(rm::app::issueBuild(scenario.scene, builder, 0, 0, type,
        rm::sim::Fx::fromInt(240), rm::sim::Fx::fromInt(200), true));
    for (int tick = 0; tick < 20; ++tick) (void)rm::app::advanceMatch(runner, tick, 0);
    const auto view = rm::app::gatherProduction(scenario.scene, builder);
    REQUIRE(view);
    REQUIRE_FALSE(view->queue.empty());
    std::uint32_t count = 0;
    for (const auto& row : view->queue) count += row.count;
    CHECK(count == 2);
    CHECK(view->queue.front().id == "UEL0201");
    CHECK(view->building);
    CHECK(view->progress > 0.0F);
    CHECK(view->progress < 1.0F);
    REQUIRE(click(repeat, 0, 20));
    (void)rm::app::advanceMatch(runner, 20, 0);
    CHECK(rm::app::gatherProduction(scenario.scene, builder)->repeat);
    REQUIRE(click(repeat, 1, 21));  // queued, but dispatch must reject the enemy player
    (void)rm::app::advanceMatch(runner, 21, 0);
    CHECK(rm::app::gatherProduction(scenario.scene, builder)->repeat);
    REQUIRE(click(repeat, 0, 22));
    (void)rm::app::advanceMatch(runner, 22, 0);
    CHECK_FALSE(rm::app::gatherProduction(scenario.scene, builder)->repeat);
    REQUIRE(click(clear, 0, 23));
    for (int tick = 23; tick < 1200; ++tick) (void)rm::app::advanceMatch(runner, tick, 0);
    const auto stopped = rm::app::gatherProduction(scenario.scene, builder);
    REQUIRE(stopped);
    CHECK(stopped->queue.empty());
    CHECK_FALSE(stopped->building);
    CHECK(scenario.scene.store.liveCount() == 1);
    scenario.scene.store.kill(builder);
    CHECK_FALSE(click(repeat, 0, 1200));
    CHECK_FALSE(rm::app::gatherProduction(scenario.scene, builder));
}

TEST_CASE("a factory's products walk to its rally point, not the roll-off", "[corpus][rally]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto factory = rm::unitbp::loadFile(root / "UEB0101/UEB0101_unit.bp");
    const auto tank = rm::unitbp::loadFile(root / "UEL0201/UEL0201_unit.bp");
    REQUIRE(factory);
    REQUIRE(tank);
    Scenario scenario;
    const auto builder = scenario.spawn(*factory, 200, 200);
    const auto type = scenario.registerType(*tank);
    auto& bank = scenario.scene.economies[0];
    bank.storage = bank.stored = {rm::sim::Mag::fromInt(10000), rm::sim::Mag::fromInt(100000)};
    // Right-click-the-map state, set the way the windowed handler sets it.
    scenario.scene.rallyPoints[builder.index] = {400.0f, 300.0f};
    REQUIRE(rm::app::issueBuild(scenario.scene, builder, 0, 0, type,
        rm::sim::Fx::fromInt(240), rm::sim::Fx::fromInt(200), true));
    auto runner = scenario.runner();
    const auto before = scenario.scene.store.slotCount();
    int tick = 0;
    for (; tick < 3000 && scenario.scene.store.slotCount() == before; ++tick) {
        (void)rm::app::advanceMatch(runner, tick, 0);
    }
    REQUIRE(scenario.scene.store.slotCount() > before);
    const auto product = static_cast<rm::UnitIndex>(before);
    REQUIRE(scenario.scene.store.alive(scenario.scene.store.idAt(product)));
    // The PostSpawn move dispatches a few ticks after the spawn tick: queued,
    // then routed, then walking. Read once it walks — long before it arrives.
    for (int settle = 0; settle < 10; ++settle) {
        (void)rm::app::advanceMatch(runner, tick + settle, 0);
    }
    // The PostSpawn move carries the rally point, not the factory roll-off.
    // `destination` tracks the current waypoint, so read the path's end: that
    // is where the order is actually taking it.
    const auto& path = scenario.scene.store.motion()[product].path;
    REQUIRE_FALSE(path.empty());
    CHECK(rm::sim::fxToFloat(path.back()[0]) == Catch::Approx(400.0f));
    CHECK(rm::sim::fxToFloat(path.back()[1]) == Catch::Approx(300.0f));
}

TEST_CASE("a dead factory's rally point dies with it", "[corpus][rally]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto factory = rm::unitbp::loadFile(root / "UEB0101/UEB0101_unit.bp");
    REQUIRE(factory);
    Scenario scenario;
    const auto builder = scenario.spawn(*factory, 200, 200);
    scenario.scene.rallyPoints[builder.index] = {400.0f, 300.0f};
    // Damage, not removal: only a real death retires through the event loop
    // that forgets the rally point.
    scenario.scene.store.health()[builder.index].current = rm::sim::Mag{};
    auto runner = scenario.runner();
    (void)rm::app::advanceMatch(runner, 0, 0);
    (void)rm::app::advanceMatch(runner, 1, 0);
    CHECK_FALSE(scenario.scene.rallyPoints.contains(builder.index));
}

TEST_CASE("the rally line draws only for a set rally point", "[corpus][rally]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto factory = rm::unitbp::loadFile(root / "UEB0101/UEB0101_unit.bp");
    REQUIRE(factory);
    Scenario scenario;
    const auto builder = scenario.spawn(*factory, 200, 200);
    std::vector<rm::DecalVertex> out;
    rm::app::appendRallyLine(out, scenario.field, scenario.scene, builder.index);
    CHECK(out.empty());
    scenario.scene.rallyPoints[builder.index] = {400.0f, 300.0f};
    rm::app::appendRallyLine(out, scenario.field, scenario.scene, builder.index);
    CHECK_FALSE(out.empty());
}

TEST_CASE("an order click needs the unit's body, not its neighbourhood", "[orders]") {
    // A ray straight down at the origin: the 40-elmo selection grace would call
    // anything in the room a hit. Orders keep only what the click touches.
    const rm::Ray ray{simd_make_float3(0.0f, 10.0f, 0.0f),
                       simd_make_float3(0.0f, -1.0f, 0.0f)};
    CHECK(rm::app::orderHitConfirmed(ray, {0.0f, 0.0f, 0.0f}, 2.0f));
    // Near but outside the body and the floor: a move, not an assist.
    CHECK_FALSE(rm::app::orderHitConfirmed(ray, {20.0f, 0.0f, 0.0f}, 2.0f));
    // The floor forgives small units a finger's width.
    CHECK(rm::app::orderHitConfirmed(ray, {5.0f, 0.0f, 0.0f}, 2.0f));
    // A big body keeps its full reach: the click is on the factory.
    CHECK(rm::app::orderHitConfirmed(ray, {5.0f, 0.0f, 0.0f}, 10.0f));
    CHECK_FALSE(rm::app::orderHitConfirmed(ray, {15.0f, 0.0f, 0.0f}, 10.0f));
}

TEST_CASE("a scaffold click resolves to the site itself", "[corpus][orders]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto factory = rm::unitbp::loadFile(root / "UEB0101/UEB0101_unit.bp");
    const auto tank = rm::unitbp::loadFile(root / "UEL0201/UEL0201_unit.bp");
    REQUIRE(factory);
    REQUIRE(tank);
    Scenario scenario;
    const auto founder = scenario.spawn(*factory, 200, 200);
    const auto type = scenario.registerType(*tank);
    rm::sim::Construction work;
    work.builder = founder;
    work.armyIndex = 0;
    work.position = {rm::sim::fxFromFloat(240.0f), {}, rm::sim::fxFromFloat(200.0f)};
    work.buildTimeRemaining = rm::sim::Mag::fromInt(100);
    work.totalBuildTime = rm::sim::Mag::fromInt(100);
    work.blueprintIndex = static_cast<std::size_t>(type);
    scenario.scene.building.push_back(work);
    // On the scaffold: the row, whose site and blueprint the click's Build order takes.
    const rm::sim::Construction* found =
        rm::app::constructionSiteAt(scenario.scene, 240.0f, 200.0f, 0);
    REQUIRE(found != nullptr);
    CHECK(found->builder == founder);
    CHECK(found->position[0] == rm::sim::fxFromFloat(240.0f));
    // Across the map: plain ground, a move.
    CHECK(rm::app::constructionSiteAt(scenario.scene, 600.0f, 600.0f, 0) == nullptr);
    // Another army's site is not ours to join.
    CHECK(rm::app::constructionSiteAt(scenario.scene, 240.0f, 200.0f, 1) == nullptr);
    // A finished site is a building, not a scaffold.
    scenario.scene.building[0].buildTimeRemaining = rm::sim::Mag{};
    CHECK(rm::app::constructionSiteAt(scenario.scene, 240.0f, 200.0f, 0) == nullptr);
}

TEST_CASE("factory cancellation removes only the named entry and replays", "[corpus][factory-cancel]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto factory = rm::unitbp::loadFile(root / "UEB0101/UEB0101_unit.bp");
    const auto tank = rm::unitbp::loadFile(root / "UEL0201/UEL0201_unit.bp");
    REQUIRE(factory);
    REQUIRE(tank);
    for (const std::size_t cancelledRow : {std::size_t{0}, std::size_t{1}}) {
        DYNAMIC_SECTION("cancel " << (cancelledRow == 0 ? "active" : "pending")) {
            Scenario live;
            const auto builder = live.spawn(*factory, 200, 200);
            const auto type = live.registerType(*tank);
            live.scene.economies[0].stored = {rm::sim::Mag::fromInt(1000), rm::sim::Mag::fromInt(10000)};
            auto runner = live.runner();
            for (int entry = 0; entry < 3; ++entry) {
                REQUIRE(rm::app::submitCommand(live.scene, rm::sim::CommandIssue{
                    .tick = 0, .source = 0, .player = 0,
                    .kind = rm::sim::CommandKind::Build, .queued = true,
                    .units = {builder}, .buildType = type,
                    .count = entry == 1 ? 5u : 1u,
                }));
            }
            for (int tick = 0; tick < 5; ++tick) (void)rm::app::advanceMatch(runner, tick, 0);
            auto& queue = live.scene.store.orders()[builder.index];
            REQUIRE(queue.size() == 3);
            REQUIRE(live.scene.building.size() == 1);
            const auto firstId = queue.entries()[0].payload().id;
            const auto secondId = queue.entries()[1].payload().id;
            const auto lastId = queue.entries()[2].payload().id;
            const auto cancelId = queue.entries()[cancelledRow].payload().id;
            const auto remaining = live.scene.building.front().buildTimeRemaining;
            REQUIRE(rm::app::issueCancelFactoryBuild(live.scene, builder, 1, 5, cancelId));
            (void)rm::app::advanceMatch(runner, 5, 0);
            CHECK(queue.size() == 3);  // another player cannot edit the queue
            const auto frame = rm::ui::frameLayout(rm::ui::UiViewport::authored(1600, 900));
            const auto button = rm::ui::productionCancelRect(rm::ui::productionPanelRect(frame), cancelledRow);
            REQUIRE(rm::app::submitProductionControl(live.scene, builder, 0, 6, frame,
                button.x + 1, button.y + 1));
            (void)rm::app::advanceMatch(runner, 6, 0);
            REQUIRE(queue.size() == 2);
            CHECK(queue.entries()[0].payload().id == (cancelledRow == 0 ? secondId : firstId));
            CHECK(queue.entries()[1].payload().id == lastId);
            REQUIRE(live.scene.building.size() == 1);
            if (cancelledRow == 0) {
                CHECK(live.scene.building.front().buildTimeRemaining > remaining);
                CHECK(queue.entries()[0].payload().remainingCount == 5);
            } else {
                CHECK(live.scene.building.front().buildTimeRemaining < remaining);
            }
            REQUIRE(rm::app::issueCancelFactoryBuild(live.scene, builder, 0, 7, cancelId));
            (void)rm::app::advanceMatch(runner, 7, 0);
            CHECK(queue.size() == 2);  // stale UI clicks never remove the replacement row

            const auto path = std::filesystem::temp_directory_path() / "rm-factory-cancel.commands";
            REQUIRE(rm::sim::writeCommandLog(live.scene.commands, path.string()));
            const auto commands = rm::sim::readCommandLog(path.string());
            REQUIRE(commands);
            CHECK(std::ranges::equal(commands->all(), live.scene.commands.all()));
            CHECK(commands->all()[4].cancelCommandId == cancelId);
            Scenario replay;
            (void)replay.spawn(*factory, 200, 200);
            (void)replay.registerType(*tank);
            replay.scene.economies[0].stored = {rm::sim::Mag::fromInt(1000), rm::sim::Mag::fromInt(10000)};
            auto replayRunner = replay.runner();
            replayRunner.replay = &*commands;
            for (int tick = 0; tick < 8; ++tick) (void)rm::app::advanceMatch(replayRunner, tick, 0);
            CHECK(rm::sim::hashMatch(replay.scene.store, replayRunner.match)
                == rm::sim::hashMatch(live.scene.store, runner.match));
            for (int tick = 8; tick < 80; ++tick) {
                (void)rm::app::advanceMatch(runner, tick, 0);
                (void)rm::app::advanceMatch(replayRunner, tick, 0);
                CHECK(rm::sim::hashMatch(replay.scene.store, replayRunner.match)
                    == rm::sim::hashMatch(live.scene.store, runner.match));
            }
            std::filesystem::remove(path);
        }
    }
}

TEST_CASE("cancelling one factory leaves a shared build on the other factory", "[corpus][factory-cancel]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto factory = rm::unitbp::loadFile(root / "UEB0101/UEB0101_unit.bp");
    const auto tank = rm::unitbp::loadFile(root / "UEL0201/UEL0201_unit.bp");
    REQUIRE(factory);
    REQUIRE(tank);
    Scenario scene;
    const auto first = scene.spawn(*factory, 200, 200);
    const auto second = scene.spawn(*factory, 400, 200);
    const auto type = scene.registerType(*tank);
    REQUIRE(scene.scene.store.setFactoryRepeat(first, true));
    const auto order = rm::app::submitCommand(scene.scene, rm::sim::CommandIssue{
        .source = 0, .player = 0, .kind = rm::sim::CommandKind::Build,
        .units = {first, second}, .buildType = type, .count = 3,
    });
    REQUIRE(order);
    auto runner = scene.runner();
    (void)rm::app::advanceMatch(runner, 0, 0);
    REQUIRE(scene.scene.building.size() == 2);
    REQUIRE(rm::app::issueCancelFactoryBuild(scene.scene, first, 0, 1, *order));
    for (int tick = 1; tick < 20; ++tick) (void)rm::app::advanceMatch(runner, tick, 0);
    CHECK(scene.scene.store.orders()[first.index].empty());
    CHECK(scene.scene.store.factoryRepeat(first));
    REQUIRE(scene.scene.store.orders()[second.index].size() == 1);
    CHECK(scene.scene.store.orders()[second.index].active()->payload().id == *order);
    CHECK(scene.scene.store.orders()[second.index].active()->payload().remainingCount == 3);
    REQUIRE(scene.scene.building.size() == 1);
    CHECK(scene.scene.building.front().builder == second);
}

TEST_CASE("factory cancellation aborts its own build behind a standing Guard", "[corpus][factory-cancel]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto factory = rm::unitbp::loadFile(root / "UEB0101/UEB0101_unit.bp");
    const auto tank = rm::unitbp::loadFile(root / "UEL0201/UEL0201_unit.bp");
    const auto scout = rm::unitbp::loadFile(root / "UEL0101/UEL0101_unit.bp");
    REQUIRE(factory);
    REQUIRE(tank);
    REQUIRE(scout);
    Scenario scene;
    const auto builder = scene.spawn(*factory, 200, 200);
    const auto guarded = scene.spawn(*factory, 250, 200);
    const auto tankType = scene.registerType(*tank);
    const auto scoutType = scene.registerType(*scout);
    const std::array selected{builder};
    REQUIRE(rm::app::issueGuard(scene.scene, selected, 0, 0, guarded));
    REQUIRE(rm::app::issueBuild(scene.scene, builder, 0, 0, tankType, {}, {}, true));
    REQUIRE(rm::app::issueBuild(scene.scene, builder, 0, 0, scoutType, {}, {}, true));
    auto runner = scene.runner();
    (void)rm::app::advanceMatch(runner, 0, 0);
    (void)rm::app::advanceMatch(runner, 1, 0);
    auto& queue = scene.scene.store.orders()[builder.index];
    REQUIRE(queue.size() == 3);
    REQUIRE(queue.active()->kind() == rm::sim::CommandKind::Guard);
    REQUIRE(scene.scene.building.size() == 1);
    REQUIRE(scene.scene.building.front().blueprintIndex == tankType);
    REQUIRE(rm::app::issueCancelFactoryBuild(scene.scene, builder, 0, 2, queue.entries()[1].payload().id));
    (void)rm::app::advanceMatch(runner, 2, 0);
    REQUIRE(queue.size() == 2);
    CHECK(queue.active()->kind() == rm::sim::CommandKind::Guard);
    REQUIRE(scene.scene.building.size() == 1);
    CHECK(scene.scene.building.front().blueprintIndex == scoutType);
}

TEST_CASE("mirrored factory work never acquires a later matching build command", "[corpus][factory-cancel]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto factory = rm::unitbp::loadFile(root / "UEB0101/UEB0101_unit.bp");
    const auto tank = rm::unitbp::loadFile(root / "UEL0201/UEL0201_unit.bp");
    REQUIRE(factory);
    REQUIRE(tank);
    Scenario scenario;
    const auto builder = scenario.spawn(*factory, 200, 200);
    const auto guarded = scenario.spawn(*factory, 250, 200);
    const auto type = scenario.registerType(*tank);
    const std::array selected{builder};
    REQUIRE(rm::app::issueGuard(scenario.scene, selected, 0, 0, guarded));
    REQUIRE(rm::app::submitCommand(scenario.scene, rm::sim::CommandIssue{
        .source = 0, .player = 0, .kind = rm::sim::CommandKind::Build,
        .units = {guarded}, .buildType = type, .count = 2,
    }));
    auto runner = scenario.runner();
    (void)rm::app::advanceMatch(runner, 0, 0);
    (void)rm::app::advanceMatch(runner, 1, 0);
    const auto work = [&]() -> rm::sim::Construction& {
        const auto found = std::ranges::find_if(scenario.scene.building, [&](const auto& child) {
            return child.builder == builder && !child.finished();
        });
        REQUIRE(found != scenario.scene.building.end());
        return *found;
    };
    REQUIRE(work().retainedCommandId == rm::kInvalidCommandId);
    REQUIRE(rm::app::issueBuild(scenario.scene, builder, 0, 2, type, {}, {}, true));
    (void)rm::app::advanceMatch(runner, 2, 0);
    auto& queue = scenario.scene.store.orders()[builder.index];
    REQUIRE(queue.size() == 2);
    const auto ownId = queue.entries()[1].payload().id;
    SECTION("cancelling the new row leaves the existing mirror child") {
        const auto remaining = work().buildTimeRemaining;
        REQUIRE(rm::app::issueCancelFactoryBuild(scenario.scene, builder, 0, 3, ownId));
        (void)rm::app::advanceMatch(runner, 3, 0);
        CHECK(queue.size() == 1);
        CHECK(work().retainedCommandId == rm::kInvalidCommandId);
        CHECK(work().buildTimeRemaining <= remaining);
    }
    SECTION("completing the mirror child starts the new row without consuming it") {
        work().buildTimeRemaining = rm::sim::Mag::fromRaw(1);
        work().fundedLastTick = rm::sim::kFxOne;
        (void)rm::app::advanceMatch(runner, 3, 0);
        // Completion spawns a unit, which may reallocate the store's queue array.
        const auto& after = scenario.scene.store.orders()[builder.index];
        REQUIRE(after.size() == 2);
        CHECK(after.entries()[1].payload().id == ownId);
        CHECK(work().retainedCommandId == ownId);
    }
}

TEST_CASE("saved economies and armies continue construction sharing and defeat timers", "[corpus][economy-save]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto engineer = rm::unitbp::loadFile(root / "UEL0105/UEL0105_unit.bp");
    const auto generator = rm::unitbp::loadFile(root / "UEB1101/UEB1101_unit.bp");
    REQUIRE(engineer);
    REQUIRE(generator);
    Scenario live;
    const auto builder = live.spawn(*engineer, 200, 200, 1);
    const auto donor = live.spawn(*generator, 800, 800, 0);
    const auto defeatedUnit = live.spawn(*generator, 900, 800, 2);
    const auto type = live.registerType(*generator);
    live.scene.armies = rm::sim::freeForAll(3);
    live.scene.armies[1].alliance = 0;
    live.scene.players = rm::sim::onePlayerPerArmy(3, 1);
    live.scene.economies.resize(3);
    live.scene.commandersEver.resize(3);
    live.scene.economies[0].stored = {rm::sim::Mag::fromInt(10000), rm::sim::Mag::fromInt(100000)};
    // Enough mass for the authored generator; its energy comes partly from the allied donor.
    live.scene.economies[1].stored = {rm::sim::Mag::fromInt(100), rm::sim::Mag::fromInt(50)};
    REQUIRE(rm::app::issueBuild(live.scene, builder, 1, 0, type,
        rm::sim::Fx::fromInt(225), rm::sim::Fx::fromInt(200)));
    auto runner = live.runner();
    for (int tick = 0; tick < 10; ++tick) (void)rm::app::advanceMatch(runner, tick, 0);
    REQUIRE(live.scene.store.alive(donor));
    REQUIRE(live.scene.building.size() == 1);
    REQUIRE_FALSE(live.scene.building.front().finished());
    REQUIRE(live.scene.building.front().buildTimeRemaining < live.scene.building.front().totalBuildTime);
    REQUIRE(live.scene.economies[1].sharedIn.energy > rm::sim::Mag{});
    SECTION("funded work and the next allied gift") {}
    SECTION("pending winner and delayed defeated-army cleanup") {
        live.scene.armies[2].defeated = true;
        runner.match.winnerPending = true;
        runner.match.pendingWinner = 0;
        runner.match.winnerStableTicks = 100;
        runner.match.defeatCleanupRemainingTicks = {0, 0, 25};
        // `simInit.lua:200` (`C-346`): armies teamed at setup request the
        // allied victory — the gate `victory.lua` checks before a
        // multi-member surviving alliance can win. Armies 0 and 1 share
        // alliance 0 above, so both opt in the way setup would have.
        live.scene.armies[0].requestingAlliedVictory = true;
        live.scene.armies[1].requestingAlliedVictory = true;
    }
    const auto encoded = rm::sim::SaveState::encode({.tick = 10, .random = runner.match.random.snapshot(),
        .pathServiceBeats = runner.pathService.serviceBeats(), .units = live.scene.store.snapshot(),
        .siloAmmo = live.scene.siloAmmo, .redirects = live.scene.redirects,
        .economyArmies = rm::sim::EconomyArmyState::capture(runner.match)});
    const auto saved = rm::sim::SaveState::decode(encoded);
    REQUIRE(saved);
    REQUIRE(saved->economyArmies);
    // Restore into fresh owners, retaining only the immutable map and blueprint registration order.
    Scenario resumed;
    (void)resumed.spawn(*engineer, 200, 200, 1);
    (void)resumed.spawn(*generator, 800, 800, 0);
    (void)resumed.spawn(*generator, 900, 800, 2);
    (void)resumed.registerType(*generator);
    resumed.scene.store = rm::sim::UnitStore{saved->units};
    resumed.scene.armies = saved->economyArmies->armies;
    resumed.scene.players = rm::sim::onePlayerPerArmy(3, 1);
    resumed.scene.siloAmmo = saved->siloAmmo;
    resumed.scene.redirects = saved->redirects;
    auto resumedRunner = resumed.runner();
    resumedRunner.match.random = rm::sim::RandomStream{saved->random};
    saved->economyArmies->restore(resumedRunner.match, resumed.scene.economies, resumed.scene.commandersEver);
    resumedRunner.pathService.restoreServiceBeats(saved->pathServiceBeats);
    resumedRunner.match.pathService = &resumedRunner.pathService;
    REQUIRE(rm::sim::hashMatch(resumed.scene.store, resumedRunner.match)
        == rm::sim::hashMatch(live.scene.store, runner.match));
    CHECK(resumed.scene.economies[1].requestedLastTick.mass == live.scene.economies[1].requestedLastTick.mass);
    CHECK(resumed.scene.economies[1].usageLastTick.energy == live.scene.economies[1].usageLastTick.energy);
    for (int tick = static_cast<int>(saved->tick); tick < 700; ++tick) {
        INFO("continued tick " << tick);
        (void)rm::app::advanceMatch(runner, tick, 0);
        (void)rm::app::advanceMatch(resumedRunner, tick, 0);
        REQUIRE(rm::sim::hashMatch(resumed.scene.store, resumedRunner.match)
            == rm::sim::hashMatch(live.scene.store, runner.match));
    }
    CHECK(live.scene.building.front().finished());
    CHECK(resumed.scene.building.front().finished());
    if (saved->economyArmies->winnerPending) {
        CHECK(runner.match.over);
        CHECK(resumedRunner.match.over);
        CHECK_FALSE(resumed.scene.store.alive(defeatedUnit));
    }
}

TEST_CASE("ordinary artillery splash damages nearby wrecks through the match", "[corpus][wreck-combat]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto artillery = rm::unitbp::loadFile(root / "UEL0103/UEL0103_unit.bp");
    const auto generator = rm::unitbp::loadFile(root / "UEB1101/UEB1101_unit.bp");
    REQUIRE(artillery);
    REQUIRE(generator);
    Scenario scenario;
    const auto gun = scenario.spawn(*artillery, 200, 200);
    const auto target = scenario.spawn(*generator, 340, 200, 1);
    const rm::sim::Feature wreckBody{
        .at = {rm::sim::Fx::fromInt(340), {}, rm::sim::Fx::fromInt(200)},
        .radiusElmos = rm::sim::Fx::fromInt(4), .fromType = scenario.scene.store.typeAt(target.index),
        .armyIndex = 0, .health = rm::sim::Mag::fromInt(1000),
        .maximumHealth = rm::sim::Mag::fromInt(1000),
        .maximumMassReclaim = rm::sim::Mag::fromInt(100),
        .massRemaining = rm::sim::Mag::fromInt(100),
        .reclaimWorkRemaining = rm::sim::Mag::fromInt(100),
        .reclaimWorkTotal = rm::sim::Mag::fromInt(100),
    };
    const auto wreck = scenario.scene.features.add(wreckBody);
    REQUIRE(wreck == gun); // Separate pools intentionally share numeric handles.
    const std::array guns{gun};
    REQUIRE(rm::app::issueAttack(scenario.scene, guns, 0, 0, target,
        rm::sim::Fx::fromInt(340), rm::sim::Fx::fromInt(200)));
    auto runner = scenario.runner();
    std::size_t shots = 0;
    for (int tick = 0; tick < 100; ++tick) shots += rm::app::advanceMatch(runner, tick, 0).shotsFired;
    REQUIRE(shots > 0);
    const auto* remaining = scenario.scene.features.find(wreck);
    CHECK((remaining == nullptr || remaining->health < rm::sim::Mag::fromInt(1000)));
    CHECK((remaining == nullptr || remaining->massRemaining < rm::sim::Mag::fromInt(100)));
    CHECK(scenario.scene.store.health()[gun.index].current == artillery->health);
    Scenario replay;
    (void)replay.spawn(*artillery, 200, 200);
    (void)replay.spawn(*generator, 340, 200, 1);
    REQUIRE(replay.scene.features.add(wreckBody) == wreck);
    auto replayRunner = replay.runner();
    replayRunner.replay = &scenario.scene.commands;
    for (int tick = 0; tick < 100; ++tick) (void)rm::app::advanceMatch(replayRunner, tick, 0);
    REQUIRE(rm::sim::hashMatch(replay.scene.store, replayRunner.match)
        == rm::sim::hashMatch(scenario.scene.store, runner.match));
    for (int tick = 100; tick < 160; ++tick) {
        (void)rm::app::advanceMatch(runner, tick, 0);
        (void)rm::app::advanceMatch(replayRunner, tick, 0);
        REQUIRE(rm::sim::hashMatch(replay.scene.store, replayRunner.match)
            == rm::sim::hashMatch(scenario.scene.store, runner.match));
    }
}

TEST_CASE("construction inspector explains partial funding and the allocation limit", "[ui][funding]") {
    Scenario scene;
    rm::unitdef::UnitDef def;
    const auto builder = scene.spawn(def, 200, 200);
    rm::sim::Construction work{
        .armyIndex = 0,
        .buildTimeRemaining = rm::sim::Mag::fromInt(30),
        .totalBuildTime = rm::sim::Mag::fromInt(60),
    };
    work.builder = builder;
    work.fundedLastTick = rm::sim::kFxOne / rm::sim::Fx::fromInt(4);
    // A row alone is not work: the inspector shows it while the named builder's active
    // order is on its site, which is also what an abandoned scaffold fails to satisfy.
    scene.scene.store.orders()[builder.index].append(rm::sim::QueuedCommand{
        builder, std::make_shared<const rm::sim::SharedCommand>(rm::sim::SharedCommand{
                     .kind = rm::sim::CommandKind::Build})});
    scene.scene.store.orders()[builder.index].markCurrentActive();
    scene.scene.building.push_back(work);
    scene.scene.economies[0].massIsBinding = true;
    auto card = rm::app::constructionCard(scene.scene, builder);
    REQUIRE(card);
    REQUIRE(card->rows.size() <= 2);  // the progress inspector's visible row budget
    CHECK(card->rows.back().value == "25% FUNDED");
    CHECK(card->rows.back().label == "MASS");
    scene.scene.economies[0].massIsBinding = false;
    CHECK(rm::app::constructionCard(scene.scene, builder)->rows.back().label == "ENERGY");
    scene.scene.building.front().fundedLastTick = rm::sim::Fx::fromRaw(1);
    CHECK(rm::app::constructionCard(scene.scene, builder)->rows.back().value == "<1% FUNDED");
    scene.scene.building.front().fundedLastTick = {};
    CHECK(rm::app::constructionCard(scene.scene, builder)->rows.back().value == "STALLED");
    scene.scene.building.front().fundedLastTick = rm::sim::kFxOne;
    CHECK(rm::app::constructionCard(scene.scene, builder)->rows.back().value == "ACTIVE");
}

TEST_CASE("order logging joins submission rejection and construction transitions", "[corpus][order-trace]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus at " + root.string());
    const auto engineer = rm::unitbp::loadFile(root / "UEL0105/UEL0105_unit.bp");
    const auto generator = rm::unitbp::loadFile(root / "UEB1101/UEB1101_unit.bp");
    REQUIRE(engineer);
    REQUIRE(generator);
    const auto path = std::filesystem::temp_directory_path()
        / ("recoil-order-trace-" + std::to_string(getpid()) + ".log");
    std::ofstream{path, std::ios::trunc}.close();
    struct RestoreLog {
        ~RestoreLog() { (void)rm::log::configure({}); }
    } restore;
    REQUIRE(rm::log::configure({.level = rm::log::Level::Debug,
        .filePath = path.string(), .stderrEnabled = false}));
    Scenario scene;
    const auto builder = scene.spawn(*engineer, 200, 200);
    const auto product = scene.registerType(*generator);
    auto& bank = scene.scene.economies[0];
    const rm::sim::Resources supply{rm::sim::Mag::fromInt(10000), rm::sim::Mag::fromInt(100000)};
    bank.storage = bank.stored = supply;
    auto runner = scene.runner();
    int tick = 0;
    const auto advance = [&](int count) {
        for (int i = 0; i < count; ++i) (void)rm::app::advanceMatch(runner, tick++, 0);
    };
    REQUIRE(rm::app::issueBuild(scene.scene, builder, 0, 0, product,
        rm::sim::Fx::fromInt(240), rm::sim::Fx::fromInt(200)));
    advance(20);
    REQUIRE(rm::app::issueMove(scene.scene, builder, 1, static_cast<rm::TickIndex>(tick),
        {}, {}, false, rm::sim::CommandKind::Stop));  // unauthorized player
    bank.stored = {};
    advance(40);
    bank.stored = supply;
    advance(1200);
    std::ifstream input{path};
    const std::string log{std::istreambuf_iterator<char>{input}, {}};
    for (const auto* stage : {"submitted", "accepted", "rejected", "started", "stalled",
                              "resumed", "completed"}) {
        INFO(stage);
        CHECK(log.find(std::string{"stage="} + stage) != std::string::npos);
    }
    CHECK(log.find("command=0 unit=0:1") != std::string::npos);
    CHECK(log.find("[construction] tick=") != std::string::npos);
    std::size_t economyLines = 0, summaries = 0;
    std::istringstream lines{log};
    for (std::string line; std::getline(lines, line);) {
        const auto start = line.find("[economy] tick=");
        if (start == std::string::npos) continue;
        ++economyLines;
        const int loggedTick = std::stoi(line.substr(start + std::string{"[economy] tick="}.size()));
        CHECK(loggedTick % 50 == 0); // Five seconds at the app's 10 Hz clock.
        if (line.find("stored=") != std::string::npos) ++summaries;
    }
    CHECK(summaries == 26 * scene.scene.economies.size()); // Ticks 0..1250, each army.
    CHECK(log.find("type=UEB1101 income/s=M:0.00,E:20.00") != std::string::npos);
    CHECK(static_cast<std::size_t>(std::count(log.begin(), log.end(), '\n')) - economyLines < 20);
}

TEST_CASE("real construction lifecycle is reflected by the active inspector", "[corpus][ui][lifecycle]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus at " + root.string());
    const auto engineer = rm::unitbp::loadFile(root / "UEL0105/UEL0105_unit.bp");
    const auto generator = rm::unitbp::loadFile(root / "UEB1101/UEB1101_unit.bp");
    REQUIRE(engineer);
    REQUIRE(generator);
    Scenario scene;
    const auto builder = scene.spawn(*engineer, 200, 200);
    const auto product = scene.registerType(*generator);
    auto& economy = scene.scene.economies[0];
    const rm::sim::Resources fullBank{rm::sim::Mag::fromInt(10000), rm::sim::Mag::fromInt(100000)};
    economy.storage = economy.stored = fullBank;
    auto runner = scene.runner();
    int tick = 0;
    const auto advance = [&](float seconds) {
        const int count = static_cast<int>(rm::app::gAppTickRate.ticks(rm::sim::Seconds{seconds}));
        for (int step = 0; step < count; ++step) {
            (void)rm::app::advanceMatch(runner, tick++, 0.0f);
        }
    };
    CHECK_FALSE(rm::app::constructionCard(scene.scene, builder));
    REQUIRE(rm::app::issueBuild(scene.scene, builder, 0, 0, product,
        rm::sim::Fx::fromInt(240), rm::sim::Fx::fromInt(200)));
    advance(2);
    const auto started = rm::app::constructionCard(scene.scene, builder);
    REQUIRE(started);
    REQUIRE(started->progress);
    CHECK(*started->progress > 0.0F);
    CHECK(*started->progress < 1.0F);
    CHECK(started->rows.back().value == "ACTIVE");

    SECTION("stall then funding recovery and completion") {
        economy.stored = {};
        advance(2); // Drain the previous beat's allocation and its retained residue.
        const auto stalled = rm::app::constructionCard(scene.scene, builder);
        REQUIRE(stalled);
        CHECK(stalled->rows.back().value == "STALLED");
        advance(2);
        REQUIRE(rm::app::constructionCard(scene.scene, builder));
        CHECK(rm::app::constructionCard(scene.scene, builder)->progress == stalled->progress);
        economy.stored = fullBank;
        advance(2);
        const auto resumed = rm::app::constructionCard(scene.scene, builder);
        REQUIRE(resumed);
        CHECK(*resumed->progress > *stalled->progress);
        CHECK(resumed->rows.back().value == "ACTIVE");
        advance(120);
        CHECK_FALSE(rm::app::constructionCard(scene.scene, builder));
        REQUIRE(scene.scene.building.size() == 1);
        CHECK(scene.scene.building.front().finished());
        CHECK(scene.scene.store.liveCount() == 2);
    }
    SECTION("stop cancels the active work and its inspector") {
        REQUIRE(rm::app::issueMove(scene.scene, builder, 0, static_cast<rm::TickIndex>(tick),
            {}, {}, false, rm::sim::CommandKind::Stop));
        advance(1);
        CHECK_FALSE(rm::app::constructionCard(scene.scene, builder));
        advance(120);
        CHECK(scene.scene.store.liveCount() == 1);
    }
    SECTION("builder death stops progress and removes its inspector") {
        const auto remaining = scene.scene.building.front().buildTimeRemaining;
        scene.scene.store.kill(builder);
        advance(2);
        CHECK_FALSE(rm::app::constructionCard(scene.scene, builder));
        REQUIRE(scene.scene.building.size() == 1);
        CHECK(scene.scene.building.front().buildTimeRemaining == remaining);
        CHECK(scene.scene.store.liveCount() == 0);
    }
}

TEST_CASE("HUD capture replays have explicit setup-relative identities and blueprint paths", "[ui][replay]") {
    const auto fixtures = std::filesystem::path{__FILE__}.parent_path() / "fixtures";
    for (const std::string name : {"hud-construction.commands", "hud-production.commands", "hud-factory-t2.commands", "hud-extractor-upgrade.commands"}) {
        INFO(name);
        std::vector<std::string> paths;
        const auto log = rm::sim::readCommandLog((fixtures / name).string(), &paths);
        REQUIRE(log);
        REQUIRE_FALSE(log->empty());
        CHECK(log->all().front().tick == 70);
        CHECK(log->all().front().id == 1); // Opening extractor consumed source 0's first ID.
        REQUIRE(paths.size() == log->size());
        for (const auto& path : paths) CHECK(path.starts_with("/units/"));
        if (name == "hud-production.commands") {
            REQUIRE(log->size() == 2);
            CHECK(log->all().back().tick == 4000);
            CHECK(log->all().back().count == 30);
            CHECK(log->all().back().units == std::vector{rm::sim::UnitId{4, 1}});
        }
    }
}

TEST_CASE("every retail T1 land factory product performs its role through the match runner",
          "[corpus][capability][scenario]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) {
        SKIP("no retail unit corpus at " + root.string());
    }
    std::vector<rm::unitdef::UnitDef> units;
    rm::vfs::Vfs projectiles;
    const auto archive = rm::test::retailInstall() / "gamedata/projectiles.scd";
    if (!std::filesystem::is_regular_file(archive)) {
        SKIP("no projectiles.scd at " + archive.string());
    }
    REQUIRE(projectiles.mountArchive(archive.string()));
    for (const auto& file : std::filesystem::recursive_directory_iterator{root}) {
        if (!file.is_regular_file() || !file.path().string().ends_with("_unit.bp")) {
            continue;
        }
        auto def = rm::unitbp::loadFile(file.path());
        REQUIRE(def);
        for (auto& weapon : def->weapons) {
            if (weapon.projectileId.empty()) continue;
            if (const auto bytes = projectiles.read(weapon.projectileId)) {
                const auto traits = rm::unitbp::loadProjectileTraits(std::string_view{
                    reinterpret_cast<const char*>(bytes->data()), bytes->size()});
                REQUIRE(traits);
                weapon.projectileTraits = *traits;
            }
        }
        units.push_back(std::move(*def));
    }
    std::size_t tested = 0;
    for (const std::string factoryId : {"UEB0101", "UAB0101", "URB0101", "XSB0101"}) {
        const auto factory = std::ranges::find(units, factoryId, &rm::unitdef::UnitDef::name);
        REQUIRE(factory != units.end());
        for (const auto& def : units) {
            if (!def.hasCategory("TECH1") || !def.hasCategory("MOBILE")
                || !rm::unitdef::matchesExpression(factory->buildableCategory, def)) {
                continue;
            }
            DYNAMIC_SECTION(factoryId << " / " << def.name) {
                // UI-model evidence is separate from execution evidence below. An enabled
                // descriptor is not proof of hit-testing, factory-tray access or special abilities.
                const std::array selection{&def};
                const auto available = rm::ui::commandAvailability(selection);
                const auto permits = [&](rm::sim::CommandKind kind) {
                    const auto descriptor = std::ranges::find(
                        rm::ui::kCommandDescriptors, kind, &rm::ui::CommandDescriptor::kind);
                    REQUIRE(descriptor != rm::ui::kCommandDescriptors.end());
                    return available[static_cast<std::size_t>(
                        descriptor - rm::ui::kCommandDescriptors.begin())];
                };
                CHECK(permits(rm::sim::CommandKind::Move));
                const auto role = rm::unitdef::roleOf(def);
                if (role != rm::unitdef::Role::Scout && role != rm::unitdef::Role::Builder) {
                    CHECK(permits(rm::sim::CommandKind::Attack));
                }
                Scenario scenario;
                const auto unit = scenario.spawn(def, 200.0f, 200.0f);
                auto runner = scenario.runner();
                REQUIRE(rm::app::issueMove(scenario.scene, unit, 0, 0,
                    rm::sim::fxFromFloat(300.0f), rm::sim::fxFromFloat(200.0f)));
                const int ticks = static_cast<int>(rm::app::gAppTickRate.ticks(rm::sim::Seconds{30.0f}));
                for (int tick = 0; tick < ticks; ++tick) {
                    (void)rm::app::advanceMatch(runner, tick, 0.0f);
                }
                REQUIRE(scenario.scene.store.alive(unit));
                CHECK(rm::sim::fxToFloat(scenario.scene.store.transforms()[unit.index].x) > 290.0f);

                // Each job starts in isolation: movement must not accidentally pre-acquire
                // a target or consume the resources that the role scenario needs.
                Scenario job;
                const auto actor = job.spawn(def, 200.0f, 200.0f);
                // Scouts carry energy upkeep (URL0101: 5/s), and C-284 browns intel
                // out when upkeep goes unpaid — fund the army so its sensors stay on.
                job.scene.economies[0].storage = rm::app::kStartingStorage;
                job.scene.economies[0].stored = rm::app::kStartingStorage;
                if (role == rm::unitdef::Role::Scout) {
                    job.scene.intel.configure(2, rm::sim::Fx::fromInt(1024),
                        rm::sim::Fx::fromInt(1024), rm::sim::VisionStyle::ForgedAlliance);
                    auto scan = job.runner();
                    (void)rm::app::advanceMatch(scan, 0, 0.0f);
                    const auto probeX = rm::sim::Fx::fromInt(600);
                    const auto probeZ = rm::sim::Fx::fromInt(200);
                    REQUIRE_FALSE(job.scene.intel.sees(0, rm::sim::IntelKind::Vision, probeX, probeZ));
                    REQUIRE(rm::app::issueMove(job.scene, actor, 0, 1,
                        rm::sim::Fx::fromInt(500), probeZ));
                    for (int tick = 1; tick < ticks; ++tick) {
                        (void)rm::app::advanceMatch(scan, tick, 0.0f);
                    }
                    CHECK(job.scene.intel.sees(0, rm::sim::IntelKind::Vision, probeX, probeZ));
                    CHECK(job.scene.intel.sees(0, rm::sim::IntelKind::Radar, probeX, probeZ));
                } else if (role == rm::unitdef::Role::Builder) {
                    const std::string productId = factoryId.substr(0, 3) + "1101";
                    const auto product = std::ranges::find(units, productId, &rm::unitdef::UnitDef::name);
                    REQUIRE(product != units.end());
                    const auto productType = job.registerType(*product);
                    auto& bank = job.scene.economies[0];
                    bank.storage = bank.stored = {rm::sim::Mag::fromInt(10000), rm::sim::Mag::fromInt(100000)};
                    REQUIRE(rm::app::issueBuild(job.scene, actor, 0, 0, productType,
                        rm::sim::Fx::fromInt(240), rm::sim::Fx::fromInt(200)));
                    auto build = job.runner();
                    const int buildTicks = static_cast<int>(rm::app::gAppTickRate.ticks(rm::sim::Seconds{120.0f}));
                    for (int tick = 0; tick < buildTicks; ++tick) {
                        (void)rm::app::advanceMatch(build, tick, 0.0f);
                    }
                    REQUIRE(job.scene.building.size() == 1);
                    CHECK(job.scene.building.front().finished());
                    CHECK(job.scene.store.liveCount() == 2);
                } else {
                    // A passive target isolates the weapon from retaliation, while retaining
                    // the real target's category, health and movement-layer definitions.
                    const std::string targetId = role == rm::unitdef::Role::AntiAir ? "UEA0101" : "UEB1101";
                    const auto targetDef = std::ranges::find(units, targetId, &rm::unitdef::UnitDef::name);
                    REQUIRE(targetDef != units.end());
                    const auto target = job.spawn(*targetDef, 260.0f, 200.0f, 1);
                    if (role == rm::unitdef::Role::AntiAir) {
                        REQUIRE(rm::app::issueMove(job.scene, target, 1, 0,
                            rm::sim::Fx::fromInt(260), rm::sim::Fx::fromInt(300), false,
                            rm::sim::CommandKind::Patrol));
                    }
                    const std::array actors{actor};
                    REQUIRE(rm::app::issueAttack(job.scene, actors, 0, 0, target,
                        rm::sim::Fx::fromInt(260), rm::sim::Fx::fromInt(200)));
                    auto fight = job.runner();
                    std::size_t shots = 0;
                    bool damaged = false;
                    for (int tick = 0; tick < ticks; ++tick) {
                        shots += rm::app::advanceMatch(fight, tick, 0.0f).shotsFired;
                        damaged = damaged || !job.scene.store.alive(target)
                            || job.scene.store.health()[target.index].current < targetDef->health;
                    }
                    INFO("shots " << shots << " target airborne " << job.scene.store.motion()[target.index].airborne
                        << " y " << rm::sim::fxToFloat(job.scene.store.transforms()[target.index].y));
                    CHECK(damaged);
                }
            }
            ++tested;
        }
    }
    CHECK(tested == 23);
}

TEST_CASE("queued building placements preserve work and complete in click order",
          "[corpus][build-queue]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    const auto engineer = rm::unitbp::loadFile(root / "UEL0105/UEL0105_unit.bp");
    const auto generator = rm::unitbp::loadFile(root / "UEB1101/UEB1101_unit.bp");
    REQUIRE(engineer);
    REQUIRE(generator);
    Scenario job;
    const auto builder = job.spawn(*engineer, 300, 300);
    const auto type = job.registerType(*generator);
    job.scene.economies[0].stored = {rm::sim::Mag::fromInt(650), rm::sim::Mag::fromInt(5000)};
    auto runner = job.runner();
    REQUIRE(rm::app::issueBuild(job.scene, builder, 0, 0, type,
        rm::sim::Fx::fromInt(340), rm::sim::Fx::fromInt(300)));
    for (int tick = 0; tick < 10; ++tick) (void)rm::app::advanceMatch(runner, tick, 0);
    REQUIRE(job.scene.building.size() == 1);
    const auto remaining = job.scene.building.front().buildTimeRemaining;
    REQUIRE(rm::app::issueBuild(job.scene, builder, 0, 10, type,
        rm::sim::Fx::fromInt(300), rm::sim::Fx::fromInt(340), true));
    (void)rm::app::advanceMatch(runner, 10, 0);
    REQUIRE(job.scene.building.size() == 1);
    CHECK(job.scene.building.front().position[0] == rm::sim::Fx::fromInt(340));
    CHECK(job.scene.building.front().buildTimeRemaining < remaining);
    CHECK(job.scene.store.orders()[builder.index].entries().size() == 2);
    for (int tick = 11; tick < 1000; ++tick) (void)rm::app::advanceMatch(runner, tick, 0);
    REQUIRE(job.scene.building.size() == 2);
    CHECK(job.scene.building[0].finished());
    CHECK(job.scene.building[1].finished());
    CHECK(job.scene.building[1].position[2] == rm::sim::Fx::fromInt(340));
    CHECK(job.scene.store.liveCount() == 3);
}

TEST_CASE("structure orders snap to the build grid by default, and not under free placement",
          "[corpus][build-queue][placement]") {
    // The game's rule: an even footprint centres on a grid line, an odd one on a cell centre.
    // Snapping happens once, at intake, so the construction row IS the snapped site.
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    const auto engineer = rm::unitbp::loadFile(root / "UEL0105/UEL0105_unit.bp");
    const auto generator = rm::unitbp::loadFile(root / "UEB1101/UEB1101_unit.bp");
    REQUIRE(engineer);
    REQUIRE(generator);
    REQUIRE(generator->footprintSquaresX > 0);
    const auto click = std::array{rm::sim::fxFromFloat(341.3f), rm::sim::fxFromFloat(299.7f)};
    const auto expectGrid = std::array{
        rm::sim::snapToBuildGrid(click[0], generator->footprintSquaresX),
        rm::sim::snapToBuildGrid(click[1], generator->footprintSquaresZ)};
    // The rule itself, on both parities.
    CHECK(rm::sim::snapToBuildGrid(rm::sim::fxFromFloat(341.3f), 2) == rm::sim::Fx::fromInt(344));
    CHECK(rm::sim::snapToBuildGrid(rm::sim::fxFromFloat(299.7f), 2) == rm::sim::Fx::fromInt(296));
    CHECK(rm::sim::snapToBuildGrid(rm::sim::fxFromFloat(341.3f), 1) == rm::sim::Fx::fromInt(340));
    CHECK(rm::sim::snapToBuildGrid(rm::sim::fxFromFloat(299.7f), 3) == rm::sim::Fx::fromInt(300));
    CHECK(rm::sim::snapToBuildGrid(rm::sim::fxFromFloat(-3.0f), 2) == rm::sim::Fx::fromInt(0));
    CHECK(rm::sim::snapToBuildGrid(rm::sim::fxFromFloat(-5.0f), 2) == rm::sim::Fx::fromInt(-8));

    const auto run = [&](rm::sim::PlacementMode mode) {
        Scenario job;
        job.scene.placementMode = mode;
        const auto builder = job.spawn(*engineer, 300, 300);
        const auto type = job.registerType(*generator);
        job.scene.economies[0].stored = {rm::sim::Mag::fromInt(650), rm::sim::Mag::fromInt(5000)};
        auto runner = job.runner();
        REQUIRE(rm::app::issueBuild(job.scene, builder, 0, 0, type, click[0], click[1]));
        for (int tick = 0; tick < 10; ++tick) (void)rm::app::advanceMatch(runner, tick, 0);
        REQUIRE(job.scene.building.size() == 1);
        return std::array{job.scene.building.front().position[0],
                          job.scene.building.front().position[2]};
    };
    SECTION("grid") {
        const auto site = run(rm::sim::PlacementMode::Grid);
        CHECK(site[0] == expectGrid[0]);
        CHECK(site[1] == expectGrid[1]);
        CHECK(site[0] != click[0]);
    }
    SECTION("free") {
        const auto site = run(rm::sim::PlacementMode::Free);
        CHECK(site[0] == click[0]);
        CHECK(site[1] == click[1]);
    }
    SECTION("the ghost helper agrees with the sim") {
        Scenario job;
        (void)job.spawn(*engineer, 300, 300);
        const auto type = job.registerType(*generator);
        const auto ghost = rm::app::snapBuildSite(job.scene, type, {341.3f, 299.7f});
        CHECK(rm::sim::fxFromFloat(ghost[0]) == expectGrid[0]);
        CHECK(rm::sim::fxFromFloat(ghost[1]) == expectGrid[1]);
        job.scene.placementMode = rm::sim::PlacementMode::Free;
        const auto freeGhost = rm::app::snapBuildSite(job.scene, type, {341.3f, 299.7f});
        CHECK(freeGhost[0] == 341.3f);
    }
}

TEST_CASE("a build site taken during the approach stops the engineer or joins a colleague",
          "[corpus][build-queue]") {
    // The reported bug: an extractor ordered on a far deposit, the engineer walks there and
    // stands idle. The site check runs every beat of the approach; when the site is taken the
    // order was dropped without stopping the walk. Now an enemy on the spot stops the engineer
    // where it is, and an allied colleague already building the same thing is joined.
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    const auto engineer = rm::unitbp::loadFile(root / "UEL0105/UEL0105_unit.bp");
    const auto extractor = rm::unitbp::loadFile(root / "UEB1103/UEB1103_unit.bp");
    REQUIRE(engineer);
    REQUIRE(extractor);
    Scenario job;
    job.scene.resourceDeposits.push_back({rm::unitdef::BuildRestriction::MassDeposit,
                                          rm::sim::Fx::fromInt(420), rm::sim::Fx::fromInt(300)});
    const auto builder = job.spawn(*engineer, 300, 300);
    const auto type = job.registerType(*extractor);
    job.scene.economies[0].stored = {rm::sim::Mag::fromInt(650), rm::sim::Mag::fromInt(5000)};
    auto runner = job.runner();
    const auto x = [&](rm::sim::UnitId id) {
        return rm::sim::fxToFloat(job.scene.store.transforms()[id.index].x);
    };

    SECTION("an enemy standing on the deposit refuses the order and stops the engineer") {
        REQUIRE(rm::app::issueBuild(job.scene, builder, 0, 0, type, rm::sim::Fx::fromInt(420),
                                    rm::sim::Fx::fromInt(300)));
        for (int tick = 0; tick < 5; ++tick) (void)rm::app::advanceMatch(runner, tick, 0);
        REQUIRE(job.scene.store.motion()[builder.index].moving);
        (void)job.spawn(*engineer, 420, 300, 1);
        for (int tick = 5; tick < 200; ++tick) (void)rm::app::advanceMatch(runner, tick, 0);
        CHECK(job.scene.building.empty());
        CHECK(job.scene.store.orders()[builder.index].empty());
        CHECK_FALSE(job.scene.store.motion()[builder.index].moving);
        CHECK(x(builder) < 400.0f);  // stopped where it was refused, not parked on the deposit
    }

    SECTION("an allied colleague already building it is joined until the work completes") {
        REQUIRE(rm::app::issueBuild(job.scene, builder, 0, 0, type, rm::sim::Fx::fromInt(420),
                                    rm::sim::Fx::fromInt(300)));
        const auto colleague = job.spawn(*engineer, 426, 300, 0);
        REQUIRE(rm::app::issueBuild(job.scene, colleague, 0, 0, type, rm::sim::Fx::fromInt(420),
                                    rm::sim::Fx::fromInt(300)));
        // Dispatch creates the construction: the colleague is in reach, the builder routes.
        (void)rm::app::advanceMatch(runner, 0, 0);
        REQUIRE(job.scene.building.size() == 1);
        bool lentRate = false;
        int finishedAt = -1;
        for (int tick = 1; tick < 3000 && finishedAt < 0; ++tick) {
            (void)rm::app::advanceMatch(runner, tick, 0);
            if (job.scene.building.front().assistPerTick > rm::sim::Mag{}) lentRate = true;
            if (job.scene.building.front().finished()) finishedAt = tick;
        }
        REQUIRE(finishedAt > 0);
        CHECK(lentRate);
        CHECK(job.scene.building.size() == 1);  // one extractor, not two
        (void)rm::app::advanceMatch(runner, finishedAt + 1, 0);
        CHECK(job.scene.store.orders()[builder.index].empty());  // the order completed with it
    }
}

TEST_CASE("Cybran aircraft finish with stealth off until the player powers it",
          "[corpus][unit-script][aircraft-stealth]") {
    const auto archive = rm::test::retailInstall() / "gamedata/units.scd";
    if (!std::filesystem::exists(archive)) SKIP("retail units.scd required");
    for (const std::string id : {"URA0303", "URA0304"}) {
        DYNAMIC_SECTION(id) {
            Scenario job;
            REQUIRE(job.content.mountArchive(archive));
            const auto load = [&](const std::string& name) {
                const auto path = "/units/" + name + "/" + name + "_unit.bp";
                const auto bytes = job.content.read(path);
                REQUIRE(bytes);
                auto def = rm::unitbp::load(
                    {reinterpret_cast<const char*>(bytes->data()), bytes->size()}, path);
                REQUIRE(def);
                return std::move(*def);
            };
            const auto aircraft = load(id);
            auto& scene = job.scene;
            scene.armies[0].faction = *rm::data::factionOf(aircraft);
            scene.intel.configure(2, rm::sim::Fx::fromInt(1024), rm::sim::Fx::fromInt(1024),
                                  rm::sim::VisionStyle::ForgedAlliance);
            rm::unitdef::UnitDef radar;
            radar.name = "radar";
            radar.health = rm::sim::Mag::fromInt(100);
            radar.radarRadiusElmos = 800;
            job.spawn(radar, 850, 300, 1);
            const auto plane = job.spawn(aircraft, 200, 300);
            auto runner = job.runner();
            scene.economies[0].stored = rm::app::kStartingStorage;
            const auto contact = [&] {
                return rm::sim::contactKindForUnit(1, plane.index, scene.store,
                                                   scene.catalog, scene.armies, scene.intel);
            };
            const auto toggle = [&](rm::TickIndex tick) {
                REQUIRE(rm::app::submitCommand(scene, rm::sim::CommandIssue{
                    .tick = tick, .source = 0, .player = 0,
                    .kind = rm::sim::CommandKind::ToggleScriptBit, .units = {plane},
                    .scriptBit = 5}));
            };
            SECTION("a factory product is already switched off on its completion tick") {
                const auto factory = job.spawn(load("URB0302"), 200, 600);
                REQUIRE(rm::app::issueBuild(scene, factory, 0, 0, scene.store.typeAt(plane.index),
                                            {}, {}));
                rm::sim::UnitId product{};
                const auto deadline = rm::app::gAppTickRate.ticks(rm::sim::Seconds{180});
                for (int tick = 0; tick < static_cast<int>(deadline); ++tick) {
                    scene.economies[0].stored = rm::app::kStartingStorage;
                    (void)rm::app::advanceMatch(runner, tick, 0);
                    for (const auto& event : scene.events.all())
                        if (event.kind == rm::sim::EventKind::UnitFinished) product = event.unit;
                    if (scene.store.alive(product)) break;
                }
                REQUIRE(scene.store.alive(product));
                CHECK(scene.store.scriptBitDisabled(product, 5));
                CHECK_FALSE(scene.store.maintenanceActive(product));
            }
            SECTION("a first-tick order overrides the build default") {
                toggle(0);
                (void)rm::app::advanceMatch(runner, 0, 0);
                CHECK_FALSE(contact());
                CHECK(scene.store.maintenanceActive(plane));
            }
            SECTION("power, save, and recycle the slot") {
                (void)rm::app::advanceMatch(runner, 0, 0);
                REQUIRE(contact() == rm::sim::ContactKind::Radar);
                CHECK_FALSE(scene.store.maintenanceActive(plane));
                CHECK(scene.economies[0].stored.energy == rm::app::kStartingStorage.energy);
                toggle(1);
                (void)rm::app::advanceMatch(runner, 1, 0);
                REQUIRE_FALSE(contact());
                CHECK(scene.store.maintenanceActive(plane));
                CHECK(scene.economies[0].stored.energy < rm::app::kStartingStorage.energy);

                const auto saved = rm::sim::SaveState::decode(rm::sim::SaveState::encode({
                    .tick = 2, .units = scene.store.snapshot()}));
                REQUIRE(saved);
                scene.store = rm::sim::UnitStore{saved->units};
                auto continued = job.runner();
                (void)rm::app::advanceMatch(continued, 2, 0);
                CHECK_FALSE(contact());
                CHECK(scene.store.maintenanceActive(plane));

                scene.store.destroy(plane);
                const auto next = job.spawn(aircraft, 200, 300);
                REQUIRE(next.index == plane.index);
                REQUIRE(next.generation != plane.generation);
                (void)rm::app::advanceMatch(continued, 3, 0);
                CHECK(contact() == rm::sim::ContactKind::Radar);
                CHECK_FALSE(scene.store.maintenanceActive(next));
            }
        }
    }
}

TEST_CASE("retail device scripts destroy only their own generation", "[corpus][unit-script]") {
    const auto archive = rm::test::retailInstall() / "gamedata/units.scd";
    if (!std::filesystem::exists(archive)) SKIP("retail units.scd required");
    // Authored WaitSeconds arguments: UEB5208.WaitingToDie and URB5206.TrackingState.Main.
    for (const auto& [id, seconds] : {std::pair{"UEB5208", 120}, std::pair{"URB5206", 300}}) {
        DYNAMIC_SECTION(id) {
            Scenario job;
            REQUIRE(job.content.mountArchive(archive));
            const auto bp = rm::unitbp::loadFile(corpusRoot() / id / (std::string{id} + "_unit.bp"));
            REQUIRE(bp);
            const auto device = job.spawn(*bp, 300, 300);
            auto runner = job.runner();
            const auto step = [&](int tick) {
                return rm::app::advanceMatch(runner, tick, 0);
            };
            const int duration = seconds * static_cast<int>(rm::app::gAppTickRate.ticksPerSecond());
            (void)step(0);
            SECTION("the shipped wait ends with Destroy, not a scored kill") {
                for (int tick = 1; tick < duration - 1; ++tick) (void)step(tick);
                REQUIRE(job.scene.store.alive(device));
                CHECK(step(duration - 1).died.empty());
                CHECK_FALSE(job.scene.store.alive(device));
            }
            SECTION("replacement starts a fresh timer") {
                job.scene.store.destroy(device);
                const auto next = job.spawn(*bp, 300, 300);
                REQUIRE(next.index == device.index);
                REQUIRE(next.generation != device.generation);
                for (int tick = 1; tick < duration; ++tick) (void)step(tick);
                REQUIRE(job.scene.store.alive(next));
                (void)step(duration);
                CHECK_FALSE(job.scene.store.alive(next));
            }
        }
    }
}

TEST_CASE("an extractor upgrade does not occupy its army's commander", "[corpus][opening]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    Scenario job;
    const auto acu = rm::unitbp::loadFile(root / "UEL0001/UEL0001_unit.bp");
    const auto mex = rm::unitbp::loadFile(root / "UEB1103/UEB1103_unit.bp");
    const auto upgrade = rm::unitbp::loadFile(root / "UEB1202/UEB1202_unit.bp");
    const auto power = rm::unitbp::loadFile(root / "UEB1101/UEB1101_unit.bp");
    REQUIRE(acu);
    REQUIRE(mex);
    REQUIRE(upgrade);
    REQUIRE(power);
    job.scene.roster = rm::data::Roster::build({&*power, 1}, {&power->name, 1});
    job.scene.armies[0].faction = *rm::data::factionOf(*acu);
    const auto commander = job.spawn(*acu, 200, 200);
    const auto extractor = job.spawn(*mex, 300, 300);
    const auto next = job.registerType(*upgrade);
    auto runner = job.runner();
    REQUIRE(rm::app::issueBuild(job.scene, extractor, 0, 0, next, {}, {}));
    (void)rm::app::advanceMatch(runner, 0, 0);
    REQUIRE(job.scene.building.size() == 1);
    REQUIRE(job.scene.building.front().upgradeOf == extractor);

    const std::array<rm::mapinfo::StartPosition, 1> starts{};
    const rm::ai::World world{job.scene, job.content, job.field, starts, {}, {}};
    rm::ai::ScriptedOpponent opponent;
    opponent.playFor(0);
    opponent.observe(world, {});
    opponent.advance(1);
    REQUIRE(opponent.drain().size() == 1);
    CHECK(opponent.drain().front().builder == commander);
    CHECK(opponent.drain().front().blueprint == "/units/UEB1101/UEB1101_unit.bp");
}

TEST_CASE("an extractor can queue its next tier while upgrading", "[corpus][upgrade-chain][headless-ui]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    std::vector<rm::unitdef::UnitDef> defs;
    std::vector<std::string> ids{"UEB1103", "UEB1202", "UEB1302"};
    for (const auto& id : ids) {
        auto def = rm::unitbp::loadFile(root / id / (id + "_unit.bp"));
        REQUIRE(def);
        defs.push_back(*def);
    }
    Scenario job;
    job.scene.roster = rm::data::Roster::build(defs, ids);
    const auto t1 = job.spawn(defs[0], 200, 200);
    const auto t2Type = job.registerType(defs[1]);
    const auto t3Type = job.registerType(defs[2]);
    auto runner = job.runner();
    std::vector<rm::sim::UnitId> selection{t1};
    const auto step = [&](int tick) {
        job.scene.economies[0].stored = rm::app::kStartingStorage;
        (void)rm::app::advanceMatch(runner, tick, 0);
        rm::app::followUpgradeSelection(job.scene, selection);
    };
    const auto clickUpgrade = [&](int tick, std::string_view expected, float width) {
        std::vector<rm::ui::BuildOption> options;
        rm::app::BuildSelection who;
        rm::app::gatherBuildOptions(job.scene, selection.front(), rm::ui::neutralTheme(), options, who);
        REQUIRE(options.size() == 1);
        CHECK(options.front().id == expected);
        const auto frame = rm::ui::frameLayout(rm::ui::UiViewport::full(width, 800));
        const auto panel = rm::ui::buildPanelLayout(frame, options.size());
        REQUIRE(panel.shown == 1);
        const auto origin = rm::ui::buildCellOrigin(panel, 0);
        const auto hit = rm::ui::buildOptionAt(panel, options.size(),
            origin[0] + panel.cellWidth / 2, origin[1] + panel.cellHeight / 2);
        REQUIRE(hit);
        // Same action handler as the real mouse callback; no Shift for either click.
        REQUIRE(rm::app::submitBuildOption(job.scene, job.content, who.builder, 0,
            static_cast<rm::TickIndex>(tick), options[*hit], false));
    };
    clickUpgrade(0, "UEB1202", 1280);
    step(0);
    REQUIRE(job.scene.building.size() == 1);
    SECTION("the tray offers T3 during T2 construction") {
        std::vector<rm::ui::BuildOption> options;
        rm::app::BuildSelection who;
        rm::app::gatherBuildOptions(job.scene, t1, rm::ui::neutralTheme(), options, who);
        REQUIRE(options.size() == 1);
        CHECK(options.front().id == "UEB1302");
        CHECK(options.front().queuedUpgrade);
        CHECK(rm::ui::buildOptionCard(options.front(), rm::ui::GameProfile::Fa).rows.front().value
              == "queued after current upgrade");
    }
    SECTION("the queued command survives replacement and builds T3") {
        const auto remaining = job.scene.building.front().buildTimeRemaining;
        clickUpgrade(1, "UEB1302", 800);
        step(1);
        REQUIRE(job.scene.building.size() == 1);
        CHECK(job.scene.building.front().buildTimeRemaining < remaining);
        REQUIRE(job.scene.store.orders()[t1.index].entries().size() == 2);
        const auto queuedId = job.scene.store.orders()[t1.index].entries().back().payload().id;
        bool cancel = false, cancelActive = false, cancelPending = false;
        SECTION("cancelling T2 also removes its dependent T3") { cancelActive = true; }
        SECTION("the queue panel cancels pending T3 without restarting T2") { cancelPending = true; }
        SECTION("Stop cancels the current and queued upgrades") { cancel = true; }
        SECTION("complete both upgrades across saved command-queue restoration") {}
        if (cancelActive) {
            const auto view = rm::app::gatherProduction(job.scene, t1);
            REQUIRE(view);
            REQUIRE(view->queue.size() == 2);
            const auto frame = rm::ui::frameLayout(rm::ui::UiViewport::full(800, 800));
            const auto button = rm::ui::productionCancelRect(rm::ui::productionPanelRect(frame), 0);
            REQUIRE(rm::app::submitProductionControl(job.scene, t1, 0, 2, frame,
                button.x + 1, button.y + 1));
            step(2);
            CHECK(job.scene.store.alive(t1));
            CHECK(job.scene.building.empty());
            CHECK(job.scene.store.orders()[t1.index].empty());
            CHECK_FALSE(job.scene.store.commandIdLive(queuedId));
            CHECK_FALSE(rm::app::gatherProduction(job.scene, t1));
            return;
        }
        if (cancelPending) {
            const auto view = rm::app::gatherProduction(job.scene, t1);
            REQUIRE(view);
            REQUIRE(view->queue.size() == 2);
            CHECK(view->queue[0].name.starts_with("T2 "));
            CHECK(view->queue[1].name.starts_with("T3 "));
            CHECK(view->building);
            const auto frame = rm::ui::frameLayout(rm::ui::UiViewport::full(1280, 800));
            const auto rect = rm::ui::productionPanelRect(frame);
            const auto repeat = rm::ui::productionRepeatRect(rect);
            CHECK_FALSE(rm::ui::productionCommandAt(rect, *view, repeat.x + 1, repeat.y + 1));
            const auto button = rm::ui::productionCancelRect(rect, 1);
            REQUIRE(rm::app::submitProductionControl(job.scene, t1, 1, 2, frame,
                button.x + 1, button.y + 1));
            step(2);
            CHECK(job.scene.store.orders()[t1.index].size() == 2); // Enemy cannot cancel.
            const auto before = job.scene.building.front().buildTimeRemaining;
            REQUIRE(rm::app::submitProductionControl(job.scene, t1, 0, 3, frame,
                button.x + 1, button.y + 1));
            step(3);
            CHECK(job.scene.store.orders()[t1.index].size() == 1);
            CHECK_FALSE(job.scene.store.commandIdLive(queuedId));
            CHECK(job.scene.building.front().buildTimeRemaining < before);
            int tick = 4;
            while (job.scene.store.alive(t1) && tick < 3000) step(tick++);
            REQUIRE_FALSE(job.scene.store.alive(t1));
            CHECK(job.scene.store.typeAt(selection.front().index) == t2Type);
            CHECK(job.scene.store.orders()[selection.front().index].empty());
            return;
        }
        if (cancel) {
            REQUIRE(rm::app::issueMove(job.scene, t1, 0, 2, {}, {}, false, rm::sim::CommandKind::Stop));
            for (int tick = 2; tick < 100; ++tick) step(tick);
            CHECK(job.scene.store.alive(t1));
            CHECK(job.scene.building.empty());
            CHECK(job.scene.store.orders()[t1.index].empty());
            CHECK_FALSE(job.scene.store.commandIdLive(queuedId));
            return;
        }
        const auto saved = rm::sim::SaveState::decode(rm::sim::SaveState::encode({
            .units = job.scene.store.snapshot()}));
        REQUIRE(saved);
        job.scene.store = rm::sim::UnitStore{saved->units};
        int tick = 2;
        while (job.scene.store.alive(t1) && tick < 3000) step(tick++);
        REQUIRE_FALSE(job.scene.store.alive(t1));
        rm::sim::UnitId t2{};
        for (rm::UnitIndex slot = 0; slot < job.scene.store.slotCount(); ++slot) {
            if (job.scene.store.slotAlive(slot) && job.scene.store.typeAt(slot) == t2Type)
                t2 = job.scene.store.idAt(slot);
        }
        REQUIRE(job.scene.store.alive(t2));
        CHECK(selection == std::vector{t2});
        const auto& queue = job.scene.store.orders()[t2.index];
        REQUIRE(queue.size() == 1);
        CHECK(queue.entries().front().unit() == t2);
        CHECK(queue.entries().front().payload().id == queuedId);
        CHECK(queue.entries().front().payload().units == std::vector{t2});
        while (job.scene.store.alive(t2) && tick < 10000) step(tick++);
        CHECK_FALSE(job.scene.store.alive(t2));
        REQUIRE(job.scene.store.liveCount() == 1);
        bool finalTier = false;
        for (rm::UnitIndex slot = 0; slot < job.scene.store.slotCount(); ++slot)
            if (job.scene.store.slotAlive(slot)) finalTier = job.scene.store.typeAt(slot) == t3Type;
        CHECK(finalTier);
        REQUIRE(selection.size() == 1);
        CHECK(job.scene.store.alive(selection.front()));
        CHECK(job.scene.store.typeAt(selection.front().index) == t3Type);
        CHECK_FALSE(job.scene.store.commandIdLive(queuedId));
    }
}

TEST_CASE("auto-expand sends an idle engineer to the nearest free deposit on its own side",
          "[corpus][auto-expand]") {
    // ADR-109. Two armies seated at x=200 and x=1000 on a 1024-elmo field; the engineer at
    // x=300 sees three deposits. The Mass spot at 340 is nearest; the Hydrocarbon spot at
    // (300, 360) is next; the Mass spot at 700 is nearer to the enemy's start than to ours.
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    const auto engineer = rm::unitbp::loadFile(root / "UEL0105/UEL0105_unit.bp");
    const auto extractor = rm::unitbp::loadFile(root / "UEB1103/UEB1103_unit.bp");
    const auto hydro = rm::unitbp::loadFile(root / "UEB1102/UEB1102_unit.bp");
    REQUIRE(engineer);
    REQUIRE(extractor);
    REQUIRE(hydro);

    Scenario job;
    const std::vector<rm::scenario::Marker> markers{
        {.name = "Mass 1", .type = "Mass", .position = {340.0f, 0.0f, 300.0f}},
        {.name = "Hydro 1", .type = "Hydrocarbon", .position = {300.0f, 0.0f, 360.0f}},
        {.name = "Mass 2", .type = "Mass", .position = {700.0f, 0.0f, 300.0f}},
        {.name = "ARMY_1", .type = "Blank Marker", .position = {200.0f, 0.0f, 300.0f}},
    };
    const std::vector<rm::mapinfo::StartPosition> starts{{.team = 0, .x = 200.0f, .z = 300.0f},
                                                         {.team = 1, .x = 1000.0f, .z = 300.0f}};
    for (const rm::scenario::Marker& marker : markers) {
        const auto kind = rm::app::depositKind(marker);
        if (kind == rm::unitdef::BuildRestriction::None) continue;
        job.scene.resourceDeposits.push_back({kind, rm::sim::fxFromFloat(marker.position[0]),
                                              rm::sim::fxFromFloat(marker.position[2])});
    }
    // The roster is what auto-expand picks blueprints from; registering the structures up
    // front is what lets an empty VFS resolve them (the path is already known to the scene).
    const std::vector<rm::unitdef::UnitDef> corpus{*engineer, *extractor, *hydro};
    const std::vector<std::string> ids{"UEL0105", "UEB1103", "UEB1102"};
    job.scene.roster = rm::data::Roster::build(corpus, ids);
    const auto mexType = job.registerType(*extractor);
    const auto hydroType = job.registerType(*hydro);
    const auto builder = job.spawn(*engineer, 300, 300);
    job.scene.economies[0].stored = {rm::sim::Mag::fromInt(2000), rm::sim::Mag::fromInt(5000)};
    auto runner = job.runner();
    runner.markers = markers;
    runner.starts = starts;

    const auto headOf = [&](rm::sim::UnitId id) {
        return job.scene.store.orders()[id.index].active();
    };
    const auto siteOf = [&](const rm::sim::QueuedCommand& order) {
        return std::array<float, 2>{rm::sim::fxToFloat(order.targetX()),
                                    rm::sim::fxToFloat(order.targetZ())};
    };

    SECTION("nothing happens until the order is put on, and it toggles off again") {
        (void)rm::app::advanceMatch(runner, 0, 0);
        CHECK(headOf(builder) == nullptr);
        const std::array<rm::sim::UnitId, 1> one{builder};
        CHECK(rm::app::toggleAutoExpand(runner, one));
        CHECK(rm::app::autoExpanding(runner, builder));
        CHECK_FALSE(rm::app::toggleAutoExpand(runner, one));
        CHECK_FALSE(rm::app::autoExpanding(runner, builder));
    }

    SECTION("the nearest own-side deposit first, then the hydro, then the enemy's side") {
        const std::array<rm::sim::UnitId, 1> one{builder};
        REQUIRE(rm::app::toggleAutoExpand(runner, one));
        (void)rm::app::advanceMatch(runner, 0, 0);
        const rm::sim::QueuedCommand* first = headOf(builder);
        REQUIRE(first != nullptr);
        CHECK(first->kind() == rm::sim::CommandKind::Build);
        CHECK(first->buildType() == mexType);
        CHECK(siteOf(*first) == std::array<float, 2>{340.0f, 300.0f});

        // The engineer's own pending order claims that deposit: a second idle engineer put on
        // the same standing order the same tick takes the hydro spot with the hydro plant.
        const auto second = job.spawn(*engineer, 300, 310);
        const std::array<rm::sim::UnitId, 1> other{second};
        REQUIRE(rm::app::toggleAutoExpand(runner, other));
        (void)rm::app::advanceMatch(runner, 1, 0);
        const rm::sim::QueuedCommand* hydroOrder = headOf(second);
        REQUIRE(hydroOrder != nullptr);
        CHECK(hydroOrder->buildType() == hydroType);
        CHECK(siteOf(*hydroOrder) == std::array<float, 2>{300.0f, 360.0f});

        // With every own-side deposit spoken for, the enemy-side one is all that is left.
        const auto third = job.spawn(*engineer, 300, 320);
        const std::array<rm::sim::UnitId, 1> last{third};
        REQUIRE(rm::app::toggleAutoExpand(runner, last));
        (void)rm::app::advanceMatch(runner, 2, 0);
        const rm::sim::QueuedCommand* farOrder = headOf(third);
        REQUIRE(farOrder != nullptr);
        CHECK(siteOf(*farOrder) == std::array<float, 2>{700.0f, 300.0f});
    }

    SECTION("a standing extractor claims its deposit, whoever owns it") {
        (void)job.spawn(*extractor, 340, 300, 1);  // the enemy got there first
        const auto from = rm::sim::positionOf(job.scene.store.transforms()[builder.index]);
        const rm::scenario::Marker* pick =
            rm::app::pickExpansionDeposit(job.scene, markers, starts, 0, from);
        REQUIRE(pick != nullptr);
        CHECK(pick->name == "Hydro 1");
    }

    SECTION("a site the sim refuses at dispatch is not asked for again") {
        // A wall of enemy tanks on the nearest deposit: the intake accepts the order (the
        // deposit is real and free of structures), dispatch finds the footprint blocked and
        // drops it. The pass must move on to the hydro spot rather than re-order every tick.
        const auto tank = rm::unitbp::loadFile(root / "UEL0201/UEL0201_unit.bp");
        REQUIRE(tank);
        for (float dz : {-6.0f, 0.0f, 6.0f}) (void)job.spawn(*tank, 340, 300 + dz, 1);
        const std::array<rm::sim::UnitId, 1> one{builder};
        REQUIRE(rm::app::toggleAutoExpand(runner, one));
        for (int tick = 0; tick < 5; ++tick) (void)rm::app::advanceMatch(runner, tick, 0);
        const rm::sim::QueuedCommand* head = headOf(builder);
        REQUIRE(head != nullptr);
        CHECK(head->buildType() == hydroType);
        REQUIRE(runner.autoExpanders.front().refused.size() == 1);

        // The refusal is a grace period, not a verdict: once it lapses and the tanks are gone,
        // a fresh idle engineer is offered the deposit again.
        const rm::TickIndex lapse = runner.autoExpanders.front().refused.front().until;
        for (rm::UnitIndex slot = 0; slot < job.scene.store.transforms().size(); ++slot) {
            if (job.scene.store.slotAlive(slot) && job.scene.armyOf(slot) == 1) {
                job.scene.store.kill(job.scene.store.idAt(slot));
            }
        }
        const auto later = job.spawn(*engineer, 300, 290);
        const std::array<rm::sim::UnitId, 1> next{later};
        REQUIRE(rm::app::toggleAutoExpand(runner, next));
        runner.autoExpanders.back().refused = runner.autoExpanders.front().refused;
        (void)rm::app::advanceMatch(runner, static_cast<int>(lapse), 0);
        REQUIRE(headOf(later) != nullptr);
        CHECK(headOf(later)->buildType() == mexType);
        CHECK(siteOf(*headOf(later)) == std::array<float, 2>{340.0f, 300.0f});
        CHECK(runner.autoExpanders.back().refused.empty());
    }

    SECTION("the standing order resumes after a manual order and stops when the map is full") {
        const std::array<rm::sim::UnitId, 1> one{builder};
        REQUIRE(rm::app::toggleAutoExpand(runner, one));
        // A manual move takes precedence: the pass leaves a busy engineer alone.
        REQUIRE(rm::app::issueMove(job.scene, one, 0, 0, rm::sim::Fx::fromInt(300),
                                   rm::sim::Fx::fromInt(280), false));
        (void)rm::app::advanceMatch(runner, 0, 0);
        REQUIRE(headOf(builder) != nullptr);
        CHECK(headOf(builder)->kind() == rm::sim::CommandKind::Move);
        for (int tick = 1; tick < 400 && headOf(builder) != nullptr
                                     && headOf(builder)->kind() == rm::sim::CommandKind::Move;
             ++tick) {
            (void)rm::app::advanceMatch(runner, tick, 0);
        }
        // Idle again: the next pass hands out the nearest deposit without another click.
        for (int tick = 400; tick < 420 && headOf(builder) == nullptr; ++tick) {
            (void)rm::app::advanceMatch(runner, tick, 0);
        }
        REQUIRE(headOf(builder) != nullptr);
        CHECK(headOf(builder)->kind() == rm::sim::CommandKind::Build);

        // Every deposit taken: the standing order has nothing to say and issues nothing.
        for (std::size_t spot = 0; spot < 3; ++spot) {
            const rm::scenario::Marker& marker = markers[spot];
            (void)job.spawn(marker.isType("Mass") ? *extractor : *hydro, marker.position[0],
                            marker.position[2], 0);
        }
        const auto idle = job.spawn(*engineer, 300, 330);
        const std::array<rm::sim::UnitId, 1> spare{idle};
        REQUIRE(rm::app::toggleAutoExpand(runner, spare));
        for (int tick = 420; tick < 460; ++tick) (void)rm::app::advanceMatch(runner, tick, 0);
        CHECK(headOf(idle) == nullptr);
    }
}

// The review of 64167db/9a9f2d0 named three gaps in the auto-expand and station coverage
// (item 61524). These close them: the END-TO-END chain (a finished mex handing the engineer
// its next deposit), the DETERMINISM half (two runs of a match with an assisting station hash
// identically), and the REPLAY half (a log that contains auto-expand builds reproduces the
// match without the standing order existing). The Kennel scenario beside them is item 61432:
// the same station behaviour against the RETAIL blueprint rather than a synthetic one.

TEST_CASE("AUTO MEX rack clicks chain three completed deposits and toggle off",
          "[corpus][auto-expand][headless-ui]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    const auto engineer = rm::unitbp::loadFile(root / "UEL0105/UEL0105_unit.bp");
    const auto extractor = rm::unitbp::loadFile(root / "UEB1103/UEB1103_unit.bp");
    const auto hydro = rm::unitbp::loadFile(root / "UEB1102/UEB1102_unit.bp");
    REQUIRE(engineer);
    REQUIRE(extractor);
    REQUIRE(hydro);

    Scenario job;
    const std::vector<rm::scenario::Marker> markers{
        {.name = "Mass 1", .type = "Mass", .position = {340.0f, 0.0f, 300.0f}},
        {.name = "Hydro 1", .type = "Hydrocarbon", .position = {300.0f, 0.0f, 360.0f}},
        {.name = "Mass 2", .type = "Mass", .position = {420.0f, 0.0f, 400.0f}},
        {.name = "ARMY_1", .type = "Blank Marker", .position = {200.0f, 0.0f, 300.0f}},
    };
    const std::vector<rm::mapinfo::StartPosition> starts{{.team = 0, .x = 200.0f, .z = 300.0f},
                                                          {.team = 1, .x = 1000.0f, .z = 300.0f}};
    for (const rm::scenario::Marker& marker : markers) {
        const auto kind = rm::app::depositKind(marker);
        if (kind == rm::unitdef::BuildRestriction::None) continue;
        job.scene.resourceDeposits.push_back({kind, rm::sim::fxFromFloat(marker.position[0]),
                                              rm::sim::fxFromFloat(marker.position[2])});
    }
    const std::vector<rm::unitdef::UnitDef> corpus{*engineer, *extractor, *hydro};
    const std::vector<std::string> ids{"UEL0105", "UEB1103", "UEB1102"};
    job.scene.roster = rm::data::Roster::build(corpus, ids);
    const auto mexType = job.registerType(*extractor);
    const auto hydroType = job.registerType(*hydro);
    const auto builder = job.spawn(*engineer, 300, 300);
    job.scene.economies[0].stored = {rm::sim::Mag::fromInt(2000), rm::sim::Mag::fromInt(5000)};
    auto runner = job.runner();
    runner.markers = markers;
    runner.starts = starts;

    const auto headOf = [&](rm::sim::UnitId id) {
        return job.scene.store.orders()[id.index].active();
    };
    const auto standingAt = [&](float x, float z) {
        for (rm::UnitIndex slot = 0; slot < job.scene.store.transforms().size(); ++slot) {
            if (!job.scene.store.slotAlive(slot) || job.scene.armyOf(slot) != 0) continue;
            const auto& where = job.scene.store.transforms()[slot];
            if (rm::sim::fxToFloat(where.x) == x && rm::sim::fxToFloat(where.z) == z) return true;
        }
        return false;
    };

    const std::array<rm::sim::UnitId, 1> one{builder};
    const auto click = [&](float width) {
        const auto frame = rm::ui::frameLayout(rm::ui::UiViewport::full(width, 900));
        const auto rack = rm::ui::commandRackLayout(frame, true);
        const auto origin = rm::ui::commandCellOrigin(rack,
            rm::ui::rackSlotFor(rm::ui::RackAction::AutoExpand));
        return rm::app::submitAutoExpandControl(runner, one, frame,
            origin[0] + rack.cellWidth / 2, origin[1] + rack.cellHeight / 2);
    };
    const auto frame = rm::ui::frameLayout(rm::ui::UiViewport::full(1280, 900));
    CHECK_FALSE(rm::app::submitAutoExpandControl(runner, one, frame, -1, -1).has_value());
    const auto rack = rm::ui::commandRackLayout(frame, true);
    const auto origin = rm::ui::commandCellOrigin(rack,
        rm::ui::rackSlotFor(rm::ui::RackAction::AutoExpand));
    CHECK_FALSE(rm::app::submitAutoExpandControl(runner, {}, frame,
        origin[0] + rack.cellWidth / 2, origin[1] + rack.cellHeight / 2).has_value());
    CHECK_FALSE(rm::app::autoExpanding(runner, builder));
    for (float width : {1280.0f, 1600.0f, 2240.0f}) {
        REQUIRE(click(width) == std::optional{true});
        REQUIRE(rm::app::autoExpanding(runner, builder));
        REQUIRE(click(width) == std::optional{false});
        REQUIRE_FALSE(rm::app::autoExpanding(runner, builder));
    }
    REQUIRE(click(1280) == std::optional{true});

    // Phase 1: the first deposit is ordered and BUILT — walked to, paid for, finished, and
    // standing on the map as a unit. Not merely ordered: the gap this closes is everything
    // between "ordered" and "standing", because only a finished construction empties the
    // engineer's queue again while the standing extractor claims the site for good.
    int tick = 0;
    bool mexOrdered = false;
    for (; tick < 4000 && !standingAt(340.0f, 300.0f); ++tick) {
        (void)rm::app::advanceMatch(runner, tick, 0);
        if (!mexOrdered && headOf(builder) != nullptr
            && headOf(builder)->kind() == rm::sim::CommandKind::Build) {
            REQUIRE(headOf(builder)->buildType() == mexType);
            mexOrdered = true;
        }
    }
    REQUIRE(mexOrdered);
    REQUIRE(standingAt(340.0f, 300.0f));

    // Phase 2: idle again with the standing order still on and nobody clicking anything, the
    // engineer must be handed the hydro deposit. The pass throttles an engineer it has just
    // looked at to once a second, so give it that long.
    const rm::sim::QueuedCommand* next = nullptr;
    for (int wait = 0; wait < 30 && next == nullptr; ++wait, ++tick) {
        (void)rm::app::advanceMatch(runner, tick, 0);
        next = headOf(builder);
    }
    REQUIRE(next != nullptr);
    CHECK(next->kind() == rm::sim::CommandKind::Build);
    CHECK(next->buildType() == hydroType);
    CHECK(std::array{rm::sim::fxToFloat(next->targetX()), rm::sim::fxToFloat(next->targetZ())}
          == std::array<float, 2>{300.0f, 360.0f});
    const int deadline = tick + static_cast<int>(rm::app::gAppTickRate.ticks(rm::sim::Seconds{600}));
    while (tick < deadline && !standingAt(420, 400)) {
        job.scene.economies[0].stored = rm::app::kStartingStorage;
        (void)rm::app::advanceMatch(runner, tick++, 0);
    }
    REQUIRE(standingAt(340, 300));
    REQUIRE(standingAt(300, 360));
    REQUIRE(standingAt(420, 400));
    CHECK(click(1280) == std::optional{false});
    CHECK_FALSE(rm::app::autoExpanding(runner, builder));
    const auto logSize = job.scene.commands.size();
    for (int wait = 0; wait < 30; ++wait)
        (void)rm::app::advanceMatch(runner, tick++, 0);
    CHECK(job.scene.commands.size() == logSize);
}

TEST_CASE("the AUTO MEX hotkey toggles through the same availability gate",
          "[auto-expand][headless-ui]") {
    // Synthetic field engineer: no corpus needed, the gate only reads builder
    // mobility and rack availability. Mirrors the rack-click contract exactly.
    Scenario job;
    rm::unitdef::UnitDef engineer;
    engineer.name = "test_engineer";
    engineer.buildRate = 10.0f;
    engineer.speedElmosPerSecond = 20.0f;
    engineer.health = rm::sim::Mag::fromInt(100);
    const auto builder = job.spawn(engineer, 300, 300);
    auto runner = job.runner();
    const std::array<rm::sim::UnitId, 1> one{builder};

    REQUIRE(rm::app::submitAutoExpandKey(runner, one) == std::optional{true});
    CHECK(rm::app::autoExpanding(runner, builder));
    REQUIRE(rm::app::submitAutoExpandKey(runner, one) == std::optional{false});
    CHECK_FALSE(rm::app::autoExpanding(runner, builder));
    CHECK_FALSE(rm::app::submitAutoExpandKey(runner, {}).has_value());

    // An immobile structure is no field engineer: the key stays silent like the cell.
    rm::unitdef::UnitDef structure;
    structure.name = "test_structure";
    structure.health = rm::sim::Mag::fromInt(100);
    const auto house = job.spawn(structure, 400, 400);
    const std::array<rm::sim::UnitId, 1> inert{house};
    CHECK_FALSE(rm::app::submitAutoExpandKey(runner, inert).has_value());
}

TEST_CASE("array submit snaps, dedupes and refuses per site", "[build][array][headless-ui]") {
    // Synthetic builder and product on a flat field in Free mode, so sites stay
    // exactly where the drag put them: three open sites queue three builds, a
    // deposit-bound product on bare ground refuses them all, and a doubled site
    // builds once. The release path calls exactly this. Geometry keeps every site
    // inside the 40-elmo build reach and clear of every radius.
    Scenario job;
    job.scene.placementMode = rm::sim::PlacementMode::Free;
    rm::unitdef::UnitDef engineer;
    engineer.name = "test_engineer";
    engineer.buildRate = 10.0f;
    engineer.speedElmosPerSecond = 20.0f;
    engineer.health = rm::sim::Mag::fromInt(100);
    engineer.motion = rm::unitdef::MotionType::Land;
    engineer.buildableCategory = {{{"TESTBUILDABLE"}}};
    const auto builder = job.spawn(engineer, 322, 282);
    rm::unitdef::UnitDef pgen;
    pgen.name = "test_pgen";
    pgen.health = rm::sim::Mag::fromInt(100);
    pgen.collisionRadiusElmos = 4.0f;
    pgen.motion = rm::unitdef::MotionType::None;
    pgen.categories = {"TESTBUILDABLE"};
    const auto pgenType = job.registerType(pgen);
    rm::unitdef::UnitDef mex = pgen;
    mex.name = "test_mex";
    mex.buildRestriction = rm::unitdef::BuildRestriction::MassDeposit;
    const auto mexType = job.registerType(mex);

    const auto sites = rm::ui::arrayBuildCells({300.0f, 300.0f}, {324.0f, 300.0f}, 12.0f);
    REQUIRE(sites.size() == 3);
    const auto placed =
        rm::app::submitArrayBuilds(job.scene, job.field, job.passability, builder, pgenType,
                                   sites, 0, static_cast<rm::TickIndex>(0));
    CHECK(job.scene.commandInput.size() == 3);
    CHECK(placed.refused == 0);
    CHECK(placed.placed == 3);

    const auto refused =
        rm::app::submitArrayBuilds(job.scene, job.field, job.passability, builder, mexType,
                                   sites, 0, static_cast<rm::TickIndex>(0));
    CHECK(refused.placed == 0);
    CHECK(refused.refused == 3);

    const std::vector<std::array<float, 2>> doubled{{344.0f, 300.0f}, {344.0f, 300.0f}};
    const auto deduped =
        rm::app::submitArrayBuilds(job.scene, job.field, job.passability, builder, pgenType,
                                   doubled, 0, static_cast<rm::TickIndex>(0));
    CHECK(deduped.placed == 1);
    CHECK(deduped.refused == 0);
}

TEST_CASE("array previews pack building footprints and widen with spacing", "[build][array]") {
    Scenario job;
    rm::unitdef::UnitDef tower;
    tower.name = "preview_tower";
    tower.footprintSquaresX = 2;
    tower.footprintSquaresZ = 4;
    tower.collisionRadiusElmos = 4;
    const auto type = job.registerType(tower);
    std::vector<std::array<float, 2>> sites;
    rm::app::arrayBuildSitesInto(job.scene, type, {300, 300}, {428, 300}, 1, sites);
    REQUIRE(sites.size() > 2);
    CHECK(sites[1][0] - sites[0][0] == 16.0f);
    const auto packedCount = sites.size();
    rm::app::arrayBuildSitesInto(job.scene, type, {300, 300}, {428, 300}, 2, sites);
    CHECK(sites.size() < packedCount);
    CHECK(sites[1][0] - sites[0][0] == 32.0f);
    rm::app::arrayBuildSitesInto(job.scene, type, {300, 300}, {300, 428}, 1, sites);
    CHECK(sites[1][1] - sites[0][1] == 32.0f);
    rm::app::arrayBuildSitesInto(job.scene, type, {300, 300}, {428, 428}, 1, sites);
    for (std::size_t i = 1; i < sites.size(); ++i) {
        CHECK((std::abs(sites[i][0] - sites[i - 1][0]) >= 16
            || std::abs(sites[i][1] - sites[i - 1][1]) >= 32));
    }
}

TEST_CASE("array packing does not add a collision-radius tile to a one-square footprint",
          "[build][array]") {
    Scenario job;
    rm::unitdef::UnitDef tower;
    tower.name = "wide_collision_tower";
    tower.footprintSquaresX = 1;
    tower.footprintSquaresZ = 1;
    tower.collisionRadiusElmos = 6.0f; // larger than half the eight-elmo footprint
    const auto type = job.registerType(tower);
    std::vector<std::array<float, 2>> sites;
    rm::app::arrayBuildSitesInto(job.scene, type, {300, 300}, {340, 300}, 1, sites);
    REQUIRE(sites.size() >= 3);
    CHECK(sites[1][0] - sites[0][0] == 8.0f);
}

TEST_CASE("a retail Kennel lends its authored rate only to nearby allied construction",
          "[corpus][station]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    const auto kennel = rm::unitbp::loadFile(root / "XEB0104/XEB0104_unit.bp");
    const auto engineer = rm::unitbp::loadFile(root / "UEL0105/UEL0105_unit.bp");
    const auto generator = rm::unitbp::loadFile(root / "UEB1101/UEB1101_unit.bp");
    REQUIRE(kennel);
    REQUIRE(engineer);
    REQUIRE(generator);
    Scenario job;
    const auto builder = job.spawn(*engineer, 300, 300);
    const auto product = job.registerType(*generator);
    float stationX = 340;
    int stationArmy = 0;
    bool helps = true;
    SECTION("idle allied station lends twenty build units per second") {}
    SECTION("distant station contributes nothing") { stationX = 800; helps = false; }
    SECTION("enemy station contributes nothing") { stationArmy = 1; helps = false; }
    const auto station = job.spawn(*kennel, stationX, 340, stationArmy);
    auto runner = job.runner();
    REQUIRE(rm::app::issueBuild(job.scene, builder, 0, 0, product,
        rm::sim::Fx::fromInt(340), rm::sim::Fx::fromInt(300)));
    int tick = 0;
    for (; tick < 300 && job.scene.building.empty(); ++tick) {
        job.scene.economies[0].stored = rm::app::kStartingStorage;
        (void)rm::app::advanceMatch(runner, tick, 0);
    }
    REQUIRE(job.scene.building.size() == 1);
    const auto& rates = job.scene.catalog.rates(job.scene.store.typeAt(station.index));
    CHECK(rates.buildPerTick == rm::app::gAppTickRate.magPerTick(20.0f));
    // Assistance runs at dispatch, before this beat's newly founded row can receive it.
    job.scene.economies[0].stored = rm::app::kStartingStorage;
    const auto before = job.scene.building.front().buildTimeRemaining;
    (void)rm::app::advanceMatch(runner, tick, 0);
    const auto& work = job.scene.building.front();
    CHECK(work.assistPerTick == (helps ? rates.buildPerTick : rm::sim::Mag{}));
    CHECK(before - work.buildTimeRemaining == work.buildPerTick + work.assistPerTick);
    CHECK(job.scene.store.orders()[station.index].empty());
}

TEST_CASE("a match with an engineering station standing over live work hashes identically"
          " across two runs",
          "[corpus][station][determinism]") {
    // Item 61524's second gap. The station scan runs inside the sim's assist pass, so its
    // choices are live state; two fresh runs of the same scenario must agree or the standing
    // order's replay promise is false wherever a station is standing. The live work is driven
    // by auto-expand — the known-good Build path in this harness — with the Kennel standing
    // between the two deposits so every construction the engineer founds passes its scan.
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    const auto kennel = rm::unitbp::loadFile(root / "XEB0104/XEB0104_unit.bp");
    const auto engineer = rm::unitbp::loadFile(root / "UEL0105/UEL0105_unit.bp");
    const auto extractor = rm::unitbp::loadFile(root / "UEB1103/UEB1103_unit.bp");
    const auto hydro = rm::unitbp::loadFile(root / "UEB1102/UEB1102_unit.bp");
    REQUIRE(kennel);
    REQUIRE(engineer);
    REQUIRE(extractor);
    REQUIRE(hydro);

    const std::vector<rm::scenario::Marker> markers{
        {.name = "Mass 1", .type = "Mass", .position = {340.0f, 0.0f, 300.0f}},
        {.name = "Hydro 1", .type = "Hydrocarbon", .position = {300.0f, 0.0f, 360.0f}},
        {.name = "ARMY_1", .type = "Blank Marker", .position = {200.0f, 0.0f, 300.0f}},
    };
    const std::vector<rm::mapinfo::StartPosition> starts{{.team = 0, .x = 200.0f, .z = 300.0f},
                                                          {.team = 1, .x = 1000.0f, .z = 300.0f}};

    const auto play = [&](rm::StateHash* final) {
        Scenario job;
        for (const rm::scenario::Marker& marker : markers) {
            const auto kind = rm::app::depositKind(marker);
            if (kind == rm::unitdef::BuildRestriction::None) continue;
            job.scene.resourceDeposits.push_back(
                {kind, rm::sim::fxFromFloat(marker.position[0]),
                 rm::sim::fxFromFloat(marker.position[2])});
        }
        const std::vector<rm::unitdef::UnitDef> corpus{*engineer, *extractor, *hydro};
        const std::vector<std::string> ids{"UEL0105", "UEB1103", "UEB1102"};
        job.scene.roster = rm::data::Roster::build(corpus, ids);
        (void)job.registerType(*extractor);
        (void)job.registerType(*hydro);
        (void)job.spawn(*kennel, 320, 330);  // between the deposits, alive and scanning
        const auto builder = job.spawn(*engineer, 300, 300);
        job.scene.economies[0].stored = {rm::sim::Mag::fromInt(2000), rm::sim::Mag::fromInt(5000)};
        auto runner = job.runner();
        runner.markers = markers;
        runner.starts = starts;
        const std::array<rm::sim::UnitId, 1> one{builder};
        REQUIRE(rm::app::toggleAutoExpand(runner, one));
        std::size_t builds = 0;
        for (int tick = 0; tick < 400; ++tick) {
            (void)rm::app::advanceMatch(runner, tick, 0);
            builds = job.scene.building.size();
        }
        REQUIRE(builds >= 1);  // live work existed for the station's scan to see
        *final = rm::sim::hashMatch(job.scene.store, runner.match);
    };

    rm::StateHash first{};
    rm::StateHash second{};
    play(&first);
    play(&second);
    CHECK(first == second);
}

TEST_CASE("a command log holding auto-expand builds replays to the same match",
          "[corpus][auto-expand][replay]") {
    // Item 61524's third gap. ADR-109's promise is that a replay needs no knowledge of the
    // standing order: every build the pass issues is an ordinary logged Build. Run the live
    // match with auto-expand on, then replay its log into a fresh scenario with the flag
    // never set, and demand the same state hash.
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    const auto engineer = rm::unitbp::loadFile(root / "UEL0105/UEL0105_unit.bp");
    const auto extractor = rm::unitbp::loadFile(root / "UEB1103/UEB1103_unit.bp");
    const auto hydro = rm::unitbp::loadFile(root / "UEB1102/UEB1102_unit.bp");
    REQUIRE(engineer);
    REQUIRE(extractor);
    REQUIRE(hydro);

    const std::vector<rm::scenario::Marker> markers{
        {.name = "Mass 1", .type = "Mass", .position = {340.0f, 0.0f, 300.0f}},
        {.name = "Hydro 1", .type = "Hydrocarbon", .position = {300.0f, 0.0f, 360.0f}},
        {.name = "ARMY_1", .type = "Blank Marker", .position = {200.0f, 0.0f, 300.0f}},
    };
    const std::vector<rm::mapinfo::StartPosition> starts{{.team = 0, .x = 200.0f, .z = 300.0f},
                                                          {.team = 1, .x = 1000.0f, .z = 300.0f}};
    const auto seat = [&](Scenario& job) {
        for (const rm::scenario::Marker& marker : markers) {
            const auto kind = rm::app::depositKind(marker);
            if (kind == rm::unitdef::BuildRestriction::None) continue;
            job.scene.resourceDeposits.push_back(
                {kind, rm::sim::fxFromFloat(marker.position[0]),
                 rm::sim::fxFromFloat(marker.position[2])});
        }
        const std::vector<rm::unitdef::UnitDef> corpus{*engineer, *extractor, *hydro};
        const std::vector<std::string> ids{"UEL0105", "UEB1103", "UEB1102"};
        job.scene.roster = rm::data::Roster::build(corpus, ids);
        (void)job.registerType(*extractor);
        (void)job.registerType(*hydro);
        const auto builder = job.spawn(*engineer, 300, 300);
        job.scene.economies[0].stored = {rm::sim::Mag::fromInt(2000), rm::sim::Mag::fromInt(5000)};
        return builder;
    };

    constexpr int kTicks = 900;  // long enough for the mex to finish and the hydro to be ordered
    Scenario live;
    const auto builder = seat(live);
    auto liveRunner = live.runner();
    liveRunner.markers = markers;
    liveRunner.starts = starts;
    const std::array<rm::sim::UnitId, 1> one{builder};
    REQUIRE(rm::app::toggleAutoExpand(liveRunner, one));
    std::size_t loggedBuilds = 0;
    for (int tick = 0; tick < kTicks; ++tick) {
        (void)rm::app::advanceMatch(liveRunner, tick, 0);
        loggedBuilds = static_cast<std::size_t>(std::count_if(
            live.scene.commands.all().begin(), live.scene.commands.all().end(),
            [](const rm::sim::CommandIssue& issue) {
                return issue.kind == rm::sim::CommandKind::Build;
            }));
    }
    REQUIRE(loggedBuilds >= 2);  // the mex AND the chained hydro, or the run proves nothing

    const auto path = std::filesystem::temp_directory_path() / "rm-auto-expand-replay.commands";
    REQUIRE(rm::sim::writeCommandLog(live.scene.commands, path.string(),
                                     [&live](std::uint32_t type) {
                                         return std::string{live.scene.pathOf(
                                             static_cast<rm::UnitTypeIndex>(type))};
                                     }));
    std::vector<std::string> buildPaths;
    const auto replayLog = rm::sim::readCommandLog(path.string(), &buildPaths);
    REQUIRE(replayLog.has_value());

    Scenario replay;
    (void)seat(replay);
    auto replayRunner = replay.runner();
    replayRunner.markers = markers;
    replayRunner.starts = starts;
    replayRunner.replay = &*replayLog;
    replayRunner.replayPaths = &buildPaths;
    for (int tick = 0; tick < kTicks; ++tick) {
        (void)rm::app::advanceMatch(replayRunner, tick, 0);
    }
    CHECK(rm::sim::hashMatch(replay.scene.store, replayRunner.match)
          == rm::sim::hashMatch(live.scene.store, liveRunner.match));
    std::filesystem::remove(path);
}

TEST_CASE("production queued on a factory under construction starts when it completes",
          "[corpus][factory-queue]") {
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("no retail unit corpus");
    const auto engineer = rm::unitbp::loadFile(root / "UEL0105/UEL0105_unit.bp");
    const auto factory = rm::unitbp::loadFile(root / "UEB0101/UEB0101_unit.bp");
    const auto tank = rm::unitbp::loadFile(root / "UEL0201/UEL0201_unit.bp");
    REQUIRE(engineer);
    REQUIRE(factory);
    REQUIRE(tank);

    const auto seat = [&](Scenario& job) {
        const auto factoryType = job.registerType(*factory);
        const auto tankType = job.registerType(*tank);
        const auto builder = job.spawn(*engineer, 300, 300);
        job.scene.economies[0].stored = {rm::sim::Mag::fromInt(2000), rm::sim::Mag::fromInt(5000)};
        return std::pair{builder, std::pair{factoryType, tankType}};
    };

    // The factory rises a short walk from the engineer (a site overlapping its own builder's
    // footprint is refused), and the tank is queued on the engineer WHILE the factory is
    // still under construction — the retail gesture.
    constexpr int kTicks = 6000;  // factory completion plus the tank's own build
    Scenario live;
    const auto [builder, types] = seat(live);
    auto liveRunner = live.runner();
    bool queuedWhileRising = false;
    bool factoryStood = false;
    bool tankStood = false;
    bool handoverSeen = false;
    rm::sim::UnitId risen{};
    int ranUntil = 0;
    for (int tick = 0; tick < kTicks; ++tick) {
        if (tick == 1) {
            REQUIRE(rm::app::issueBuild(live.scene, builder, 0, 1, types.first,
                                        rm::sim::Fx::fromInt(320), rm::sim::Fx::fromInt(300),
                                        false));
        }
        const bool rising = std::ranges::any_of(live.scene.building, [&](const auto& work) {
            return work.builder == builder && !work.finished()
                && work.blueprintIndex == types.first;
        });
        if (tick > 1 && rising && !queuedWhileRising) {
            queuedWhileRising = true;
            REQUIRE(rm::app::issueBuild(live.scene, builder, 0, static_cast<rm::TickIndex>(tick),
                                        types.second,
                                        rm::sim::Fx::fromInt(300), rm::sim::Fx::fromInt(300),
                                        true));
        }
        (void)rm::app::advanceMatch(liveRunner, tick, 0);
        ranUntil = tick + 1;
        for (rm::UnitIndex slot = 0; slot < live.scene.store.slotCount(); ++slot) {
            if (!live.scene.store.slotAlive(slot)) continue;
            if (live.scene.store.typeAt(slot) == types.first) {
                factoryStood = true;
                risen = live.scene.store.idAt(slot);
            } else if (live.scene.store.typeAt(slot) == types.second) {
                tankStood = true;
            }
        }
        // THE HAND-OVER, asserted at the moment it is observable: the tank order must be on
        // the risen factory's queue (and gone from the engineer's) before production runs and
        // consumes it.
        if (factoryStood && !handoverSeen
            && !live.scene.store.orders()[risen.index].entries().empty()) {
            handoverSeen = true;
            const auto& entry = live.scene.store.orders()[risen.index].entries().front();
            CHECK(entry.kind() == rm::sim::CommandKind::Build);
            CHECK(entry.buildType() == types.second);
            CHECK(std::ranges::none_of(live.scene.store.orders()[builder.index].entries(),
                                       [](const auto& queued) {
                                           return queued.kind() == rm::sim::CommandKind::Build;
                                       }));
        }
        if (tankStood) break;
    }
    REQUIRE(queuedWhileRising);
    REQUIRE(factoryStood);
    REQUIRE(handoverSeen);
    // And production ran: the tank itself stands before the budget runs out.
    CHECK(tankStood);

    // The whole story — parked order, same-beat retention, hand-over, production — must
    // replay from the command log alone and hash identically.
    Scenario replay;
    (void)seat(replay);
    auto replayRunner = replay.runner();
    replayRunner.replay = &live.scene.commands;
    for (int tick = 0; tick < ranUntil; ++tick) {
        (void)rm::app::advanceMatch(replayRunner, tick, 0);
    }
    CHECK(rm::sim::hashMatch(replay.scene.store, replayRunner.match)
          == rm::sim::hashMatch(live.scene.store, liveRunner.match));
}

TEST_CASE("a retail power generator row packs one footprint apart by default and the sim founds every site",
          "[corpus][build][array]") {
    // UEB1101 has a one-square footprint inside a two-square skirt. Packing by skirt left
    // one empty square between generators; the default — an untouched wheel, scale 1 —
    // must put them side by side, and the sim must accept every neighbour when the order
    // is founded, not only in the preview. The widest wheel spread is the absolute
    // ceiling: forty squares for a one-square structure.
    const auto root = corpusRoot();
    if (!std::filesystem::is_directory(root)) SKIP("retail corpus unavailable");
    const auto engineer = rm::unitbp::loadFile(root / "UEL0105/UEL0105_unit.bp");
    const auto generator = rm::unitbp::loadFile(root / "UEB1101/UEB1101_unit.bp");
    REQUIRE(engineer);
    REQUIRE(generator);
    Scenario job;
    const auto builder = job.spawn(*engineer, 300, 280);
    const auto type = job.registerType(*generator);
    const float square = rm::sim::fxToFloat(rm::sim::kBuildGridElmos);

    std::vector<std::array<float, 2>> sites;
    const float touching =
        rm::app::arrayBuildSitesInto(job.scene, type, {300, 300}, {330, 300}, 1.0f, sites);
    CHECK(touching == square);
    REQUIRE(sites.size() == 5);
    for (std::size_t i = 1; i < sites.size(); ++i) {
        CHECK(sites[i][0] - sites[i - 1][0] == square);
        CHECK(sites[i][1] == sites[0][1]);
    }

    std::vector<std::array<float, 2>> spread;
    rm::app::arrayBuildSitesInto(job.scene, type, {300, 300}, {1000, 300}, 1000.0f, spread);
    REQUIRE(spread.size() >= 3);
    CHECK(spread[1][0] - spread[0][0] == rm::ui::kArraySpacingMaxElmos);

    const auto result = rm::app::submitArrayBuilds(job.scene, job.field, job.passability,
                                                   builder, type, sites, 0,
                                                   static_cast<rm::TickIndex>(0));
    CHECK(result.placed == sites.size());
    CHECK(result.refused == 0);

    auto runner = job.runner();
    for (int tick = 0; tick < 6000 && job.scene.building.size() < sites.size(); ++tick) {
        job.scene.economies[0].stored = rm::app::kStartingStorage;
        (void)rm::app::advanceMatch(runner, tick, 0);
    }
    REQUIRE(job.scene.building.size() == sites.size());
    for (std::size_t i = 0; i < sites.size(); ++i) {
        CHECK(rm::sim::fxToFloat(job.scene.building[i].position[0]) == sites[i][0]);
        CHECK(rm::sim::fxToFloat(job.scene.building[i].position[2]) == sites[i][1]);
    }
}

TEST_CASE("idle selection finds only the player's idle units of the asked kind",
          "[selection][idle]") {
    Scenario job;
    rm::unitdef::UnitDef engineer;
    engineer.name = "test_engineer";
    engineer.buildRate = 10.0f;
    engineer.speedElmosPerSecond = 20.0f;
    engineer.health = rm::sim::Mag::fromInt(100);
    rm::unitdef::UnitDef tank;
    tank.name = "test_tank";
    tank.speedElmosPerSecond = 30.0f;
    tank.health = rm::sim::Mag::fromInt(100);
    rm::unitdef::Weapon gun;
    gun.maxRange = rm::sim::fxFromFloat(240.0f);
    gun.rateOfFire = 1.0f;
    gun.damage = rm::sim::Mag::fromInt(50);
    tank.weapons = {gun};

    const auto idleEngineer = job.spawn(engineer, 300, 300);
    const auto busyEngineer = job.spawn(engineer, 320, 300);
    const auto idleTank = job.spawn(tank, 400, 300);
    const auto enemyTank = job.spawn(tank, 500, 300, /*army=*/1);
    (void)enemyTank;

    // One engineer walks, so "idle" is a fact about the order queue and not about the type.
    auto runner = job.runner();
    int tick = 0;
    REQUIRE(rm::app::issueMove(job.scene, busyEngineer, 0, static_cast<rm::TickIndex>(tick),
                               rm::sim::fxFromFloat(600.0f), rm::sim::fxFromFloat(300.0f)));
    (void)rm::app::advanceMatch(runner, tick++, 0);

    CHECK(rm::app::idleMobileCombatUnits(job.scene) == std::vector<rm::sim::UnitId>{idleTank});

    // And when the walking engineer... is an engineer, so it never joins THIS set — but the
    // walking TANK pattern is what matters: a unit with an order is not idle. Give the busy
    // engineer's walk a combat twin.
    const auto busyTank = job.spawn(tank, 420, 300);
    REQUIRE(rm::app::issueMove(job.scene, busyTank, 0, static_cast<rm::TickIndex>(tick),
                               rm::sim::fxFromFloat(600.0f), rm::sim::fxFromFloat(300.0f)));
    // The order is SUBMITTED, but the queue's head only goes active on a dispatch beat —
    // give it a handful of ticks rather than assuming the count.
    for (int wait = 0; wait < 30
         && job.scene.store.orders()[busyTank.index].active() == nullptr; ++wait) {
        (void)rm::app::advanceMatch(runner, tick++, 0);
    }
    REQUIRE(job.scene.store.orders()[busyTank.index].active() != nullptr);
    CHECK(rm::app::idleMobileCombatUnits(job.scene) == std::vector<rm::sim::UnitId>{idleTank});

    // The engineer query, same walk: only the idle engineer answers, and the walking one
    // joins it when its order completes.
    CHECK(rm::app::idleFieldEngineers(job.scene) == std::vector<rm::sim::UnitId>{idleEngineer});
    const int deadline = tick + 6000;
    while (tick < deadline && job.scene.store.orders()[busyEngineer.index].active() != nullptr) {
        (void)rm::app::advanceMatch(runner, tick++, 0);
    }
    CHECK(rm::app::idleFieldEngineers(job.scene)
          == std::vector<rm::sim::UnitId>{idleEngineer, busyEngineer});
}

TEST_CASE("the match runner takes its victory mode from the map's scenario options",
          "[victory][scenario]") {
    // The app-level path the dashboard asked for: `ScenarioInfo.Options.Victory`
    // reaches `Match::victoryMode` through `makeMatchRunner`, mapped by
    // `victory.lua`'s own keys — 'domination' is Supremacy, and a file that
    // declares nothing keeps the lobby default rather than retail's never-ends
    // else (which is what an absent key means only when a lobby wrote the table).
    Scenario job;

    rm::scenario::ScenarioOptions supremacy;
    supremacy.values.emplace("Victory", "domination");
    const auto runner = rm::app::makeMatchRunner(job.scene, job.field, job.passability,
                                                 job.content, {}, {}, std::nullopt, supremacy);
    CHECK(runner.match.victoryMode == rm::sim::VictoryMode::Supremacy);

    rm::scenario::ScenarioOptions eradication;
    eradication.values.emplace("Victory", "eradication");
    const auto runner2 = rm::app::makeMatchRunner(job.scene, job.field, job.passability,
                                                  job.content, {}, {}, std::nullopt, eradication);
    CHECK(runner2.match.victoryMode == rm::sim::VictoryMode::Annihilation);

    const auto runner3 = rm::app::makeMatchRunner(job.scene, job.field, job.passability,
                                                  job.content, {}, {}, std::nullopt, {});
    CHECK(runner3.match.victoryMode == rm::sim::VictoryMode::Assassination);
}
