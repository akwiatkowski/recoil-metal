#include "core/scene/WeaponVisuals.hpp"
#include "core/scene/GroundDecals.hpp"
#include "app/FafAi.hpp"
#include "core/blueprint/BlueprintMesh.hpp"
#include "core/unit/UnitBlueprint.hpp"
#include "core/lua/LuaTable.hpp"

extern "C" {
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
}
#include <memory>
#include <set>

namespace rm {
namespace {
struct VisualHost { const vfs::Vfs& content; int fuel = 0; };

int readSource(lua_State* state) {
    auto* host = static_cast<VisualHost*>(lua_touserdata(state, lua_upvalueindex(1)));
    const char* path = lua_tostring(state, 1);
    if (!path) { lua_pushnil(state); return 1; }
    const auto bytes = host->content.read(path);
    if (!bytes) { lua_pushnil(state); return 1; }
    const auto source = ai::rewriteLegacyLua({reinterpret_cast<const char*>(bytes->data()), bytes->size()});
    lua_pushlstring(state, source.data(), source.size());
    return 1;
}
void budget(lua_State* state, lua_Debug*) {
    auto* host = *static_cast<VisualHost**>(lua_getextraspace(state));
    if (--host->fuel <= 0) luaL_error(state, "visual script instruction budget exhausted");
}

// Only declarations run. Native simulation base classes have no visual data; constructing
// an instance or invoking an engine API here is an error, never a simulated success.
constexpr const char* bootstrap = R"lua(
function Class(...)
    local bases = {...}
    return function(fields)
        return setmetatable(fields, {
            __index = function(_, key)
                for _, base in ipairs(bases) do
                    local value = base[key]
                    if value ~= nil then return value end
                end
            end,
            __call = function() error('visual loader cannot instantiate simulation classes') end,
        })
    end
end
State = Class
function TableCat(...)
    local out = {}
    for _, t in ipairs({...}) do for _, value in ipairs(t) do out[#out+1] = value end end
    return out
end
function __rm_iter(value, ...)
    if type(value) == 'table' then return next, value, nil end
    return value, ...
end
function Vector(x,y,z) return {x,y,z} end
unpack = table.unpack
table.getn = function(t) return #t end
math.mod = math.fmod
string.gfind = string.gmatch
moho = setmetatable({}, {__index=function(t,k)
    local methods = {}; rawset(t,k,methods); return methods
end})
local native = {
    ['/lua/sim/entity.lua']=true, ['/lua/sim/weapon.lua']=true,
    ['/lua/sim/unit.lua']=true,
    ['/lua/defaultunits.lua']=true, ['/lua/terranunits.lua']=true,
    ['/lua/aeonunits.lua']=true, ['/lua/cybranunits.lua']=true,
    ['/lua/seraphimunits.lua']=true,
}
local modules = {}
local nullShells = {}
local directTrails = {}
local projectiles = {}
local function importModule(path)
    path = string.lower(path)
    if path:sub(1,1) ~= '/' then path = '/lua/' .. path end
    if modules[path] then return modules[path] end
    if native[path] then
        local shell = setmetatable({}, {__index=function(t,k)
            local base = Class(){}; rawset(t,k,base); return base
        end})
        modules[path] = shell
        return shell
    end
    local source = __readVisualSource(path)
    if not source then error('missing visual module: '..path) end
    local env = setmetatable({}, {__index=_G})
    modules[path] = env
    env.import = importModule
    local chunk, why = load(source, '@'..path, 't', env)
    if not chunk then modules[path]=nil; error(why) end
    local ok, why = pcall(chunk)
    if not ok then modules[path]=nil; error(why) end
    -- Some faction modules keep NullShell local, so the exported parent can
    -- be nil. Only an explicit empty NullShell declaration means no tracer.
    local class = env.TypeClass
    if type(class) == 'table' and not next(class) then
        local name = source:match('\n%s*([%w_]+)%s*=%s*Class%s*%(%s*NullShell%s*%)%s*{%s*}')
        if name and env[name] == class then nullShells[class] = true end
    end
    -- A projectile may attach a template directly rather than declare PolyTrail.
    -- Read literal CreateTrail(self, bone, army, import(...).field) calls without
    -- executing OnCreate, which can also start threads or spawn other projectiles.
    if type(class) == 'table' and rawget(class, 'OnCreate') then
        local call = '\n%s*CreateTrail%s*%(%s*self%s*,[^,\n]+,[^,\n]+,%s*'
        local template = [[import%s*%(%s*['"]([^'"]+)['"]%s*%)%.([%w_]+)%s*%)]]
        for module, field in source:gmatch(call..template) do
            local trail = importModule(module)[field]
            if not trail then error('missing trail template: '..module..'.'..field) end
            directTrails[class] = directTrails[class] or {}
            table.insert(directTrails[class], trail)
        end
    end
    return env
end
import = importModule
function visualEmitters(path, label, effect, className, projectileId)
    local module = import(path)
    local class = module[className]
    if not class then error('no '..className..' in '..path) end
    local out = {}
    local scale = 1
    local function add(value)
        if type(value)=='string' and value ~= '' then out[#out+1]=value
        elseif type(value)=='table' then for _, v in ipairs(value) do add(v) end end
    end
    local function strips(projectile)
        add(projectile.BeamName); add(projectile.PolyTrail); add(projectile.PolyTrails)
        add(directTrails[projectile])
    end
    if label then
        local weapon = class.Weapons and class.Weapons[label]
        -- Preserve the empty list (no generic flash), but distinguish a
        -- missing class from a real weapon with an empty effect list.
        if not weapon then return out, nil end
        local beam = weapon.BeamType
        -- BeamLifetime controls instant delivery in the sim. A projectile
        -- weapon can still supply the strip, attached particles and impacts.
        local projectile = not beam and projectileId and projectiles[projectileId]
        if effect then
            local source = (effect == 'FxMuzzleFlash' or effect == 'FxChargeMuzzleFlash'
                            or effect == 'FxChargeEffects') and weapon or beam or projectile
            if source then
                add(source[effect])
                local suffix = effect:match('^FxImpact(.+)$')
                scale = suffix and source['Fx'..suffix..'HitScale'] or (effect == 'FxChargeMuzzleFlash' and source.FxChargeMuzzleFlashScale) or source.FxMuzzleFlashScale or 1
            end
        elseif beam then add(beam.FxBeam)
        elseif projectile then strips(projectile) end
    elseif effect then
        add(class[effect])
        local suffix = effect:match('^FxImpact(.+)$')
        if suffix then scale = class['Fx'..suffix..'HitScale'] or 1 end
    else
        projectiles[projectileId] = class
        strips(class)
        add(class.FxTrails)
        if #out == 0 then add(class.InitialEffects) end
        return out, scale, nullShells[class]
    end
    return out, scale
end
function terrainImpactEntries()
    local out = {}
    for _, terrain in ipairs(import('/lua/TerrainTypes.lua').TerrainTypes) do
        local impacts = terrain.FXImpact and terrain.FXImpact.Terrain or {}
        for kind, emitters in pairs(impacts) do
            out[#out+1] = {terrain.TypeCode, kind, emitters}
        end
    end
    return out
end
)lua";
}

WeaponVisuals loadWeaponVisuals(const vfs::Vfs& content) {
    WeaponVisuals result;
    std::unique_ptr<lua_State, decltype(&lua_close)> state(luaL_newstate(), lua_close);
    if (!state) { result.unavailable.push_back("cannot create visual Lua state"); return result; }
    auto* lua = state.get();
    VisualHost host{content};
    *static_cast<VisualHost**>(lua_getextraspace(lua)) = &host;
    luaL_requiref(lua, "_G", luaopen_base, 1); lua_pop(lua, 1);
    luaL_requiref(lua, LUA_TABLIBNAME, luaopen_table, 1); lua_pop(lua, 1);
    luaL_requiref(lua, LUA_STRLIBNAME, luaopen_string, 1); lua_pop(lua, 1);
    luaL_requiref(lua, LUA_MATHLIBNAME, luaopen_math, 1); lua_pop(lua, 1);
    for (const auto* name : {"dofile", "loadfile", "collectgarbage"}) {
        lua_pushnil(lua); lua_setglobal(lua, name);
    }
    lua_pushlightuserdata(lua, &host);
    lua_pushcclosure(lua, readSource, 1); lua_setglobal(lua, "__readVisualSource");
    if (luaL_dostring(lua, bootstrap) != LUA_OK) {
        result.unavailable.emplace_back(lua_tostring(lua,-1)); return result;
    }
    std::map<std::string, std::set<std::string, std::less<>>> failedClasses;
    const auto resolve = [&](const std::string& path, const std::string& key, const char* label,
                             const char* effect = nullptr, const char* className = "TypeClass",
                             const char* projectileId = nullptr) {
        if (const auto failed = failedClasses.find(path);
            failed != failedClasses.end() && failed->second.contains(className)) return;
        host.fuel = 20000; // Twenty million VM instructions per query, including imports.
        lua_sethook(lua, budget, LUA_MASKCOUNT, 1000);
        lua_getglobal(lua, "visualEmitters");
        lua_pushstring(lua, path.c_str());
        if (label) lua_pushstring(lua, label); else lua_pushnil(lua);
        if (effect) lua_pushstring(lua, effect); else lua_pushnil(lua);
        lua_pushstring(lua, className);
        lua_pushstring(lua, projectileId);
        if (lua_pcall(lua, 5, 3, 0) != LUA_OK) {
            failedClasses[path].insert(className);
            // Content may raise a non-string error value; luaL_tolstring pushes a printable copy.
            result.unavailable.push_back(key + ": " + luaL_tolstring(lua,-1,nullptr));
            lua_pop(lua,2); return;
        }
        std::vector<std::string> emitters;
        const bool nullShell = lua_toboolean(lua, -1);
        lua_pop(lua,1);
        const bool resolved = !lua_isnil(lua, -1);
        const float scale = static_cast<float>(lua_tonumber(lua,-1));
        lua_pop(lua,1);
        const auto size = lua_rawlen(lua,-1);
        for (std::size_t i=1; i<=size; ++i) {
            lua_rawgeti(lua,-1,static_cast<lua_Integer>(i));
            if (lua_isstring(lua,-1)) emitters.emplace_back(lua_tostring(lua,-1));
            lua_pop(lua,1);
        }
        lua_pop(lua,1);
        loadWeaponMaterials(result, content, key, emitters);
        const auto normalized = foldedVisualKey(key);
        if (resolved) result.scales[normalized] = scale;
        // Empty definitions suppress generic effects; failed loads never do.
        if ((effect || nullShell) && emitters.empty()) result.definitions.try_emplace(normalized);
    };
    // Blueprints own scripts, not vice versa. A stale standalone script in
    // /projectiles is not the binding for a child effect in /effects/entities.
    const auto loadProjectile = [&](const std::string& key, bool effectEntity) {
        const auto bytes = content.read(key);
        if (!bytes) {
            result.unavailable.push_back(key + ": missing projectile blueprint");
            return;
        }
        const auto bp = lua::parseTable(
            {reinterpret_cast<const char*>(bytes->data()), bytes->size()});
        if (!bp) {
            result.unavailable.push_back(key + ": unsupported projectile blueprint");
            return;
        }
        const auto binding = blueprint::scriptBindingFor(key, bp->stringAt("ScriptModule").value_or(""),
            bp->stringAt("ScriptClass").value_or(""), "/lua/sim/projectile.lua", "Projectile");
        const auto normalized = foldedVisualKey(key);
        resolve(binding.module, key, nullptr, nullptr, binding.className.c_str(), normalized.c_str());
        // Child effect entities provide moving emitters, not weapon-impact events.
        if (effectEntity) return;
        if (const auto* impact = bp->path("Display", "ImpactEffects")) {
            if (const auto kind = impact->stringAt("Type")) {
                result.terrainImpact[normalized] = {
                    std::string{*kind}, static_cast<float>(impact->numberAt("Scale").value_or(1))};
            }
        }
        for (const auto* effect : {"FxImpactLand", "FxImpactWater", "FxImpactNone",
             "FxImpactUnderWater", "FxImpactProjectile", "FxImpactProjectileUnderWater",
             "FxImpactProp", "FxImpactShield", "FxImpactUnit", "FxImpactAirUnit"})
            resolve(binding.module, key + "#" + effect, nullptr, effect, binding.className.c_str());
    };
    for (const auto& key : content.list("/projectiles", "_proj.bp")) loadProjectile(key, false);
    for (const auto& key : content.list("/effects/entities", "_proj.bp")) loadProjectile(key, true);
    for (const auto& path : content.list("/units", "_unit.bp")) {
        const auto bytes = content.read(path);
        if (!bytes) continue;
        const auto def = unitbp::load({reinterpret_cast<const char*>(bytes->data()),bytes->size()}, path);
        if (!def) continue;
        for (const auto& weapon : def->weapons) {
            const auto script = path.substr(0,path.size()-8) + "_script.lua";
            const auto key = def->name + ":" + weapon.label;
            if (!weapon.projectileId.empty() && !content.contains(weapon.projectileId))
                result.unavailable.push_back(key + ": missing projectile blueprint " + weapon.projectileId);
            if (weapon.beam) {
                const auto projectile = foldedVisualKey(weapon.projectileId);
                resolve(script, key, weapon.label.c_str(), nullptr, "TypeClass", projectile.c_str());
                for (const auto* effect : {"FxImpactLand", "FxImpactWater", "FxImpactNone",
                     "FxImpactUnderWater", "FxImpactProjectile", "FxImpactProjectileUnderWater",
                     "FxImpactProp", "FxImpactShield", "FxImpactUnit", "FxImpactAirUnit"})
                    resolve(script, key + "#" + effect, weapon.label.c_str(), effect, "TypeClass", projectile.c_str());
                if (!projectile.empty())
                    resolve(script, key + "#FxTrails", weapon.label.c_str(), "FxTrails", "TypeClass", projectile.c_str());
                // `CollisionBeam.CreateBeamEffects` (`mohodata/lua/sim/CollisionBeam.lua:98-112`):
                // `FxBeamStartPoint` hangs at bone 0 (the muzzle), `FxBeamEndPoint`
                // at bone 1 (the strike), each scaled by its `...PointScale`
                // (e.g. `ZapperCollisionBeam` in `lua/lua/defaultcollisionbeams.lua:64-67`
                // ends on `cannon_muzzle_flash_01` plus `sparks_07`). Resolved
                // beside the impact lists through the same `try_emplace` path.
                for (const auto* effect : {"FxBeamStartPoint", "FxBeamEndPoint"})
                    resolve(script, key + "#" + effect, weapon.label.c_str(), effect);
            }
            resolve(script, key + "#FxMuzzleFlash", weapon.label.c_str(), "FxMuzzleFlash");
            // `PlayFxMuzzleChargeSequence` (`defaultweapons.lua`): the charge
            // flash is its own authored list (`FxChargeMuzzleFlash`), resolved
            // beside the fire flash. An explicitly empty list pins no flash
            // through the same `try_emplace` path as the fire effect.
            // `AAATemporalFizzWeapon.PlayFxRackSalvoChargeSequence` (`lua/lua/aeonweapons.lua:459-470`):
            // the rack-charge flash is its own authored list (`FxChargeEffects`), resolved beside the
            // fire and charge flashes. An explicitly empty list pins no flash the same way.
            resolve(script, key + "#FxChargeEffects", weapon.label.c_str(), "FxChargeEffects");
            resolve(script, key + "#FxChargeMuzzleFlash", weapon.label.c_str(), "FxChargeMuzzleFlash");
        }
    }
    // Projectile.lua:347-349 adds terrain-table FX after the projectile class's
    // FxImpact list, scaling only this extra channel by bp.Display.ImpactEffects.Scale.
    host.fuel = 20000;
    lua_getglobal(lua, "terrainImpactEntries");
    if (lua_pcall(lua, 0, 1, 0) != LUA_OK) {
        result.unavailable.push_back(std::string{"TerrainTypes.lua: "}
                                     + luaL_tolstring(lua, -1, nullptr));
        lua_pop(lua, 2);
        return result;
    }
    const std::size_t count = lua_rawlen(lua, -1);
    for (std::size_t i = 1; i <= count; ++i) {
        lua_rawgeti(lua, -1, static_cast<lua_Integer>(i));
        lua_rawgeti(lua, -1, 1);
        const int code = static_cast<int>(lua_tointeger(lua, -1));
        lua_pop(lua, 1);
        lua_rawgeti(lua, -1, 2);
        const char* kind = lua_tostring(lua, -1);
        const std::string key = kind != nullptr
            ? "terrain:" + std::string{kind} + ":" + std::to_string(code) : "";
        lua_pop(lua, 1);
        lua_rawgeti(lua, -1, 3);
        if (!key.empty() && code >= 0 && code <= 255) {
            std::vector<std::string> emitters;
            for (std::size_t j = 1, n = lua_rawlen(lua, -1); j <= n; ++j) {
                lua_rawgeti(lua, -1, static_cast<lua_Integer>(j));
                if (const char* path = lua_tostring(lua, -1)) emitters.emplace_back(path);
                lua_pop(lua, 1);
            }
            result.definitions.try_emplace(foldedVisualKey(key));
            loadWeaponMaterials(result, content, key, emitters);
        }
        lua_pop(lua, 2);  // emitter table, then terrain row
    }
    lua_pop(lua, 1);  // flattened table
    // Reuse the material upload and VFS override order. A missing albedo
    // keeps the untextured ground fan; it isn't a missing projectile emitter.
    for (const auto path : kScorchAlbedos) {
        if (result.definitions.contains(path)) continue;
        const auto bytes = content.read(path);
        if (!bytes) continue;
        auto texture = dds::load(*bytes);
        if (!texture || texture->faces != 1) continue;
        const auto id = static_cast<std::uint32_t>(result.materials.size());
        result.definitions[std::string(path)] = {id};
        result.materials.push_back(WeaponMaterial{.emitter = std::string(path),
                                                  .texture = std::move(*texture)});
    }
    return result;
}
} // namespace rm
