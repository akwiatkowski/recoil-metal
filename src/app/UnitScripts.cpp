#include "app/UnitScripts.hpp"
#include "app/Scene.hpp"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <stdexcept>
#include <string_view>

namespace rm::app {
namespace {

constexpr const char* kUnitBase = R"lua(
local Unit = {}
function Unit:Alive() return self.native('Alive') end
function Unit:Destroy() self.native('Destroy') end
function Unit:OnCreate()
    self.Army = self:GetArmy()
    self.Dead = false
end
function Unit:OnDestroy()
    self.Dead = true
end
function Unit:IsDead() return self.Dead or not self:Alive() end
function Unit:ForkThread(fn, ...) return ForkThread(fn, self, ...) end
function Unit:SetMaintenanceConsumptionInactive() self.native('Maintenance', false) end
function Unit:SetMaintenanceConsumptionActive() self.native('Maintenance', true) end
function Unit:SetScriptBit(cap, disabled)
    assert(cap == 'RULEUTC_StealthToggle', 'unsupported unit script bit: '..cap)
    self.native('Stealth', disabled)
    if disabled then self:SetMaintenanceConsumptionInactive()
    else self:SetMaintenanceConsumptionActive() end
end
function Unit:RequestRefreshUI() self.native('RefreshUI') end
__rm_bindNativeModule('/lua/sim/unit.lua', {Unit=Unit})

-- Both Cybran aircraft declare only unmodified projectile weapons. Leave
-- those entirely to native combat; never silently drop a Lua override.
local projectile = {nativeProjectile=true}
__rm_bindNativeModule('/lua/cybranweapons.lua', {
    CAAMissileNaniteWeapon=projectile, CIFBombNeutronWeapon=projectile,
    CAAAutocannon=projectile,
})
local CAirUnit = Class(Unit) {
    OnStopBeingBuilt = function(self)
        for label, weapon in pairs(self.Weapons) do
            assert(weapon.nativeProjectile and not next(weapon),
                   'unsupported weapon override: '..label)
        end
        self.native('SetupIntel')
    end,
}
__rm_bindNativeModule('/lua/cybranunits.lua', {CAirUnit=CAirUnit})

function __rm_createUnit(path, native, army, built)
    local class = assert(import(path).TypeClass, path)
    local self = setmetatable({native=native, GetArmy=function() return army end}, {__index=class})
    if self.OnPreCreate then self:OnPreCreate() end
    self:OnCreate()
    if built and self:Alive() and self.OnStopBeingBuilt then self:OnStopBeingBuilt() end
    return self
end
)lua";

void check(lua_State* lua, int status) {
    if (status == LUA_OK) return;
    const char* message = lua_tostring(lua, -1);
    throw std::runtime_error(message ? message : "unit script failed");
}

bool stealthAircraft(std::string_view name) {
    return name == "URA0303" || name == "URA0304";
}

// A sleeping script must not affect the next occupant of its slot.
int unitAction(lua_State* lua) {
    auto& scene = *static_cast<UnitScene*>(lua_touserdata(lua, lua_upvalueindex(1)));
    auto& store = scene.store;
    const sim::UnitId id{static_cast<UnitIndex>(lua_tointeger(lua, lua_upvalueindex(2))),
                         static_cast<Generation>(lua_tointeger(lua, lua_upvalueindex(3)))};
    const std::string_view action = luaL_checkstring(lua, 1);
    const bool alive = store.resolve(id).state == sim::UnitStore::HandleState::Alive;
    if (action == "Alive") {
        lua_pushboolean(lua, alive);
        return 1;
    }
    if (!alive) return 0;
    if (action == "Destroy") {
        store.destroy(id);
    } else if (action == "SetupIntel") {
        // Unit.OnStopBeingBuilt enables the aircraft's authored intel before
        // the derived class applies its initial stealth toggle.
        const auto& def = *scene.catalog.def(store.typeAt(id.index));
        (void)store.setIntelEnabled(id, sim::IntelType::Vision, true);
        if (def.radarRadiusElmos > 0) (void)store.setIntelEnabled(id, sim::IntelType::Radar, true);
        if (def.radarStealth) (void)store.setIntelEnabled(id, sim::IntelType::RadarStealth, true);
    } else if (action == "Maintenance") {
        (void)store.setMaintenanceActive(id, lua_toboolean(lua, 2));
    } else if (action == "Stealth") {
        (void)store.setScriptBitDisabled(id, 5, lua_toboolean(lua, 2));
    } else if (action == "RefreshUI") {
        // The command rack reads the live mask; only viewer contacts are cached.
        scene.contactRevision.reset();
    } else {
        return luaL_error(lua, "unknown unit action: %s", action.data());
    }
    return 0;
}

} // namespace

void UnitScripts::start(UnitScene& scene, sim::UnitId id, const std::string& path, bool built) {
    auto* lua = host_->lua();
    lua_getglobal(lua, "__rm_createUnit");
    lua_pushstring(lua, path.c_str());
    lua_pushlightuserdata(lua, &scene);
    lua_pushinteger(lua, id.index);
    lua_pushinteger(lua, id.generation);
    lua_pushcclosure(lua, unitAction, 3);
    lua_pushinteger(lua, scene.store.motion()[id.index].armyIndex);
    lua_pushboolean(lua, built);
    check(lua, lua_pcall(lua, 4, 1, 0));
    instances_.emplace(id.index, Instance{id, luaL_ref(lua, LUA_REGISTRYINDEX)});
}

void UnitScripts::retire(const sim::UnitStore& store) {
    auto* lua = host_->lua();
    for (auto it = instances_.begin(); it != instances_.end();) {
        const auto& instance = it->second;
        if (store.resolve(instance.id).state == sim::UnitStore::HandleState::Alive) {
            ++it;
            continue;
        }
        lua_rawgeti(lua, LUA_REGISTRYINDEX, instance.ref);
        lua_getfield(lua, -1, "OnDestroy");
        lua_pushvalue(lua, -2);
        check(lua, lua_pcall(lua, 1, 0, 0));
        host_->killThreads(-1);
        lua_pop(lua, 1);
        luaL_unref(lua, LUA_REGISTRYINDEX, instance.ref);
        it = instances_.erase(it);
    }
}

void UnitScripts::registerTypes(const UnitScene& scene, const vfs::Vfs& content) {
    // Catalog entries are append-only. Matches with no supported class
    // never allocate a VM or walk slots for scripting.
    while (checkedTypes_ < scene.catalog.size()) {
        const auto type = static_cast<UnitTypeIndex>(checkedTypes_++);
        const auto* def = scene.catalog.def(type);
        if (!def || (def->name != "UEB5208" && def->name != "URB5206"
                     && !stealthAircraft(def->name))) continue;
        // Model-only previews can register unit definitions without a Lua corpus.
        const auto path = "/units/" + def->name + "/" + def->name + "_script.lua";
        if (content.contains(path)) modules_.emplace(type, path);
    }
    if (modules_.empty()) return;
    if (!host_) {
        host_ = std::make_unique<ScriptHost>(content);
        if (!host_->errors().empty()) throw std::runtime_error(host_->errors().front());
        auto* lua = host_->lua();
        check(lua, luaL_dostring(lua, kUnitBase));
    }
}

void UnitScripts::beginTick(UnitScene& scene, const vfs::Vfs& content, TickIndex tick) {
    // A resumed match already carries each aircraft's script bits and upkeep.
    // Reconnect its Lua identity without reapplying the build defaults.
    const bool resuming = firstTick_ && tick != 0;
    firstTick_ = false;
    registerTypes(scene, content);
    if (!host_) return;
    auto& store = scene.store;
    retire(store);
    for (UnitIndex slot = 0; slot < store.slotCount(); ++slot) {
        const auto module = modules_.find(store.typeAt(slot));
        if (module != modules_.end() && store.slotAlive(slot) && !instances_.contains(slot)) {
            start(scene, store.idAt(slot), module->second, !resuming);
        }
    }
}

void UnitScripts::onBuilt(UnitScene& scene, const vfs::Vfs& content, sim::UnitId id) {
    // Apply the one-shot aircraft hook before UnitFinished and PostSpawn.
    // Timed devices still fork on their first simulation beat.
    const auto type = scene.store.typeAt(id.index);
    if (!stealthAircraft(scene.catalog.def(type)->name)) return;
    registerTypes(scene, content);
    const auto module = modules_.find(type);
    if (module == modules_.end()) return;
    if (instances_.contains(id.index)) retire(scene.store);
    start(scene, id, module->second, true);
}

void UnitScripts::advance(const sim::UnitStore& store, TickIndex tick) {
    if (!host_) return;
    host_->pump(tick);
    if (!host_->errors().empty()) throw std::runtime_error(host_->errors().front());
    retire(store);
}

} // namespace rm::app
