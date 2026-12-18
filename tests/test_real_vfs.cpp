// The VFS against the retail install's own archives, unextracted.
//
// This is the test the extraction step existed to avoid needing. It reads
// `units.scd` and `env.scd` where they lie — 1.06 GiB and 1.29 GiB — and asks for
// content by the paths the blueprints themselves use. If it passes, nothing in
// this repo needs a Python one-liner to see the game's content.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "app/SceneBuild.hpp"
#include "app/Cli.hpp"
#include "core/model/Scm.hpp"
#include "core/model/BuilderAim.hpp"
#include "core/unit/UnitBlueprint.hpp"
#include "core/vfs/Vfs.hpp"
#include "support/RetailInstall.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace {

/// The retail install's gamedata directory. An external drive, so absence is
/// ordinary and these SKIP rather than fail.
[[nodiscard]] std::filesystem::path gamedata() {
    return rm::test::retailInstall() / "gamedata";
}

} // namespace

TEST_CASE("the retail archives mount and answer by VFS path", "[corpus]") {
    const std::filesystem::path units = gamedata() / "units.scd";
    if (!std::filesystem::exists(units)) {
        SKIP("no retail install at " + gamedata().string());
    }

    rm::vfs::Vfs vfs;
    REQUIRE(vfs.mountArchive(units));

    // 6726 entries in the archive, 680 of which are DIRECTORIES and so not files:
    // one per unit and then some. The VFS keeps only the files, because a directory
    // is implied by the names of the things in it and mounting one as a readable
    // entry would hand a caller zero bytes that looked like content.
    CHECK(vfs.fileCount() == 6046);

    // The blueprint corpus, found by listing rather than by walking a disk.
    const auto blueprints = vfs.list("/units", "_unit.bp");
    CHECK(blueprints.size() == 568);

    // A specific unit, by the path its own content names it with — and note the
    // case, which is the point: the archive holds `UEL0201_LOD0.scm` in capitals
    // and this asks in lower.
    const auto blueprint = vfs.read("/units/UEL0201/UEL0201_unit.bp");
    REQUIRE(blueprint.has_value());
    CHECK(blueprint->size() > 1000);

    const auto mesh = vfs.read("/units/uel0201/uel0201_lod0.scm");
    REQUIRE(mesh.has_value());
    // "MODL", the .scm magic, so this is the real mesh rather than a name that
    // happened to resolve.
    REQUIRE(mesh->size() > 4);
    CHECK(static_cast<char>((*mesh)[0]) == 'M');
    CHECK(static_cast<char>((*mesh)[1]) == 'O');
    CHECK(static_cast<char>((*mesh)[2]) == 'D');
    CHECK(static_cast<char>((*mesh)[3]) == 'L');

    // The textures too, which is what makes a unit look like itself.
    CHECK(vfs.contains("/units/UEL0201/UEL0201_Albedo.dds"));
    CHECK(vfs.contains("/units/UEL0201/UEL0201_SpecTeam.dds"));

    // UAA0101 is one of the units that carries the optional third texture. Resolve it
    // through the same end-to-end path the app uses so a spelling-only loader change
    // cannot leave the shader permanently bound to its flat fallback.
    const auto normalMapped =
        rm::app::resolveUnitFromContent("/units/UAA0101/UAA0101_unit.bp", vfs);
    REQUIRE(normalMapped.has_value());
    CHECK(normalMapped->normalsPath == "/units/UAA0101/UAA0101_NormalsTS.dds");
}

TEST_CASE("mounting the whole gamedata directory gives one namespace", "[corpus]") {
    if (!std::filesystem::exists(gamedata())) {
        SKIP("no retail install at " + gamedata().string());
    }
    rm::vfs::Vfs vfs;
    std::size_t mounted = 0;
    // Retail's own order (`C-266`/`C-267`): ascending by filename, first mount
    // wins — `lua.scd` shadows `mohodata.scd`, and the count stays reproducible.
    std::vector<std::filesystem::path> archives;
    for (const auto& item : std::filesystem::directory_iterator{gamedata()}) {
        if (item.path().extension() == ".scd") {
            archives.push_back(item.path());
        }
    }
    for (const auto& archive : rm::app::orderArchivesForMount(std::move(archives))) {
        if (vfs.mountArchive(archive)) {
            ++mounted;
        }
    }

    CHECK(mounted == 17);

    // Content from four different archives, reached through one set of paths —
    // which is the thing an extracted directory can imitate and a modded install
    // cannot.
    CHECK(vfs.contains("/units/UEL0201/UEL0201_unit.bp"));         // units.scd
    CHECK(vfs.contains("/env/Evergreen/Props/Trees/Pine06_prop.bp"));  // env.scd
    CHECK(vfs.contains("/lua/sim/Unit.lua"));                      // lua.scd
    CHECK(vfs.contains("/effects/Emitters/beam_default_emit.bp"));  // effects.scd

    // C-267: these are all four case-folded file collisions in the 17 stock
    // archives. Each has different bytes in lua.scd and mohodata.scd.
    rm::vfs::Vfs luaOnly;
    REQUIRE(luaOnly.mountArchive(gamedata() / "lua.scd"));
    for (const char* path : {"/lua/sim/Unit.lua", "/lua/sim/Projectile.lua",
                             "/lua/sim/Prop.lua", "/lua/SimUtils.lua"}) {
        CAPTURE(path);
        const auto authoritative = luaOnly.read(path);
        REQUIRE(authoritative.has_value());
        CHECK(vfs.read(path) == authoritative);
    }

    // The prop blueprints the map reader already resolves, now without extracting
    // 135 MiB of layer textures to get at them. 334 under `/env`, which is where
    // the maps look — the corpus figure of 335 quoted elsewhere in this repo counts
    // across archives, and the two stragglers live outside `/env` entirely.
    CHECK(vfs.list("/env", "_prop.bp").size() == 334);
    CHECK(vfs.contains("/meshes/explosions/oblivion_explosion01_prop.bp"));
    CHECK(vfs.contains("/props/DefaultWreckage/DefaultWreckage_prop.bp"));

    // No `.scmap` in gamedata: maps live in their own directory beside the install,
    // not in the archives. The single exception is an AI test fixture, and finding
    // it is how that was established rather than assumed.
    const auto maps = vfs.list("/", ".scmap");
    CHECK(maps.size() == 1);
    CHECK(maps.front() == "/lua/AI/OpAI/OpAIMap.scmap");
}

TEST_CASE("mounted units distinguish meshless blueprints from missing prop meshes", "[corpus]") {
    if (!std::filesystem::exists(gamedata() / "units.scd")) {
        SKIP("no retail install at " + gamedata().string());
    }
    rm::vfs::Vfs vfs;
    REQUIRE(vfs.mountArchive(gamedata() / "units.scd"));

    for (const std::string id : {"UAB5204", "UEB5204", "URB5204"}) {
        CAPTURE(id);
        const auto slab = rm::app::resolveUnitFromContent("/units/" + id + "/" + id + "_unit.bp", vfs);
        REQUIRE(slab);
        CHECK_FALSE(slab->model);
        CHECK(slab->hasTarmac);
    }
    const auto tracker = rm::app::resolveUnitFromContent("/units/URB5206/URB5206_unit.bp", vfs);
    REQUIRE(tracker);
    CHECK_FALSE(tracker->model);
    CHECK(tracker->def.description == "Tracking Device");

    // The temple names a prop even though units.scd has an SCM beside its blueprint.
    CHECK_FALSE(rm::app::resolveUnitFromContent("/units/OPC2001/OPC2001_unit.bp", vfs));
    REQUIRE(vfs.mountArchive(gamedata() / "env.scd"));
    for (const std::string id : {"OPC1001", "OPC2001", "OPE6002", "OPE6004", "OPE6005"}) {
        CAPTURE(id);
        const auto unit = rm::app::resolveUnitFromContent("/units/" + id + "/" + id + "_unit.bp", vfs);
        REQUIRE(unit);
        REQUIRE(unit->model);
        CHECK_FALSE(unit->model->vertices.empty());
        CHECK(unit->albedoPath.starts_with("/Env/Structures/Props/"));
    }
}

TEST_CASE("a unit is read end to end out of the archives", "[corpus]") {
    const std::filesystem::path units = gamedata() / "units.scd";
    if (!std::filesystem::exists(units)) {
        SKIP("no retail install at " + gamedata().string());
    }

    rm::vfs::Vfs vfs;
    REQUIRE(vfs.mountArchive(units));

    // The whole chain the app needs, with nothing extracted: blueprint, then the
    // mesh it does not name, then the textures neither of them names.
    const auto source = vfs.read("/units/UEL0201/UEL0201_unit.bp");
    REQUIRE(source.has_value());

    const std::string text{reinterpret_cast<const char*>(source->data()), source->size()};
    const auto def = rm::unitbp::load(text, "/units/UEL0201/UEL0201_unit.bp");
    REQUIRE(def.has_value());
    CHECK(def->name == "UEL0201");
    CHECK(def->speedElmosPerSecond == Catch::Approx(27.2f));
    CHECK(def->meshToElmos == Catch::Approx(0.56f));

    const std::string mesh = rm::unitbp::resolveMeshInVfs(*def, "/units/UEL0201/UEL0201_unit.bp", vfs);
    REQUIRE_FALSE(mesh.empty());

    const auto meshBytes = vfs.read(mesh);
    REQUIRE(meshBytes.has_value());
    const auto model = rm::scm::load(*meshBytes);
    REQUIRE(model.has_value());
    CHECK(model->vertices.size() == 554);

    // Level 1 exists for this unit and is coarser, which is what LOD switching will
    // need. Level 5 does not, and comes back empty rather than falling back to a
    // level the blueprint never described.
    const std::string coarse =
        rm::unitbp::resolveMeshInVfs(*def, "/units/UEL0201/UEL0201_unit.bp", vfs, 1);
    REQUIRE_FALSE(coarse.empty());
    const auto coarseModel = rm::scm::load(*vfs.read(coarse));
    REQUIRE(coarseModel.has_value());
    CHECK(coarseModel->vertices.size() < model->vertices.size());

    CHECK(rm::unitbp::resolveMeshInVfs(*def, "/units/UEL0201/UEL0201_unit.bp", vfs, 5).empty());

    // And every blueprint in the archive parses from bytes, which is the claim that
    // makes the extraction step retirable.
    std::size_t read = 0;
    for (const std::string& path : vfs.list("/units", "_unit.bp")) {
        const auto bytes = vfs.read(path);
        REQUIRE(bytes.has_value());
        const std::string body{reinterpret_cast<const char*>(bytes->data()), bytes->size()};
        if (rm::unitbp::load(body, path)) {
            ++read;
        }
    }
    CHECK(read == 568);
}

TEST_CASE("a retail engineer resolves its authored builder arm onto its model", "[corpus]") {
    const std::filesystem::path units = gamedata() / "units.scd";
    if (!std::filesystem::exists(units)) {
        SKIP("no retail install at " + gamedata().string());
    }

    rm::vfs::Vfs vfs;
    REQUIRE(vfs.mountArchive(units));
    constexpr std::string_view kBlueprint = "/units/UEL0105/UEL0105_unit.bp";
    const auto source = vfs.read(kBlueprint);
    REQUIRE(source.has_value());
    const std::string text{reinterpret_cast<const char*>(source->data()), source->size()};
    const auto def = rm::unitbp::load(text, kBlueprint);
    REQUIRE(def.has_value());
    REQUIRE(def->builderArm.exists());
    CHECK(def->builderArm.yawBone.name == "Turret");
    CHECK(def->builderArm.pitchBone.name == "Turret_Barrel");
    CHECK(def->builderArm.aimBone.index == 0);

    const std::string mesh = rm::unitbp::resolveMeshInVfs(*def, kBlueprint, vfs);
    const auto meshBytes = vfs.read(mesh);
    REQUIRE(meshBytes.has_value());
    const auto model = rm::scm::load(*meshBytes);
    REQUIRE(model.has_value());
    const rm::BuilderAimRig rig =
        rm::resolveBuilderAim(*model, def->builderArm, def->buildEffectBones);
    REQUIRE(rig.exists());
    CHECK(rig.boneFlags.size() == model->bones.size());
    CHECK(std::ranges::count_if(rig.boneFlags, [](std::uint32_t flags) {
              return flags != 0U;
          }) > 0);
}

TEST_CASE("no shipped blueprint sets PersonalBubble or TransportShield", "[corpus]") {
    // The two shield-coverage flags are specified-from-name in `ShieldSpec` because
    // no retail source was found — not in any archive's Lua or blueprints. This
    // pins that reading across the whole unit corpus, so the first content that
    // sets either flag fails loudly instead of silently taking fallback behavior.
    const std::filesystem::path units = gamedata() / "units.scd";
    if (!std::filesystem::exists(units)) {
        SKIP("no retail install at " + gamedata().string());
    }

    rm::vfs::Vfs vfs;
    REQUIRE(vfs.mountArchive(units));
    const auto blueprints = vfs.list("/units", "_unit.bp");
    REQUIRE(blueprints.size() == 568);
    for (const std::string& path : blueprints) {
        const auto source = vfs.read(path);
        REQUIRE(source.has_value());
        const std::string text{reinterpret_cast<const char*>(source->data()), source->size()};
        CHECK(text.find("PersonalBubble") == std::string::npos);
        CHECK(text.find("TransportShield") == std::string::npos);
    }
}
