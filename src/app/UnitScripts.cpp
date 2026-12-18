#include "app/UnitScripts.hpp"
#include "app/Scene.hpp"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <stdexcept>

namespace rm::app {
namespace {

// The native Unit base owns identity and destruction. The shipped scripts,
// not the host, decide when to destroy: UEB5208.WaitingToDie forks a thread,
// URB5206.TrackingState enters a state. Both use the same C-307 clock.
constexpr const char* kDeviceBase = R"lua(
local Unit = {}
function Unit:OnCreate()
    self.Army = self:GetArmy()
    self.Dead = false
end
function Unit:OnDestroy()
    self.Dead = true
end
function Unit:IsDead() return self.Dead or not self:Alive() end
function Unit:ForkThread(fn, ...) return ForkThread(fn, self, ...) end
__rm_bindUnitBase(Unit)
function __rm_createDevice(path, alive, destroy, army)
    local class = assert(import(path).TypeClass, path)
    local self = setmetatable({Alive=alive, Destroy=destroy, GetArmy=function() return army end},
                              {__index=class})
    if self.OnPreCreate then self:OnPreCreate() end
    self:OnCreate()
    if self:Alive() and self.OnStopBeingBuilt then self:OnStopBeingBuilt() end
    return self
end
)lua";

void check(lua_State* lua, int status) {
    if (status == LUA_OK) return;
    const char* message = lua_tostring(lua, -1);
    throw std::runtime_error(message ? message : "unit script failed");
}

// Capture the generation as well as the slot. A sleeping script must not be
// able to destroy the next occupant, even during another unit's callback.
int deviceAction(lua_State* lua) {
    auto& store = *static_cast<sim::UnitStore*>(lua_touserdata(lua, lua_upvalueindex(1)));
    const sim::UnitId id{static_cast<UnitIndex>(lua_tointeger(lua, lua_upvalueindex(2))),
                         static_cast<Generation>(lua_tointeger(lua, lua_upvalueindex(3)))};
    const bool alive = store.resolve(id).state == sim::UnitStore::HandleState::Alive;
    if (lua_toboolean(lua, lua_upvalueindex(4))) {
        if (alive) store.destroy(id);
        return 0;
    }
    lua_pushboolean(lua, alive);
    return 1;
}

} // namespace

void UnitScripts::start(sim::UnitStore& store, sim::UnitId id, const std::string& path) {
    auto* lua = host_->lua();
    lua_getglobal(lua, "__rm_createDevice");
    lua_pushstring(lua, path.c_str());
    for (bool destroy : {false, true}) {
        lua_pushlightuserdata(lua, &store);
        lua_pushinteger(lua, id.index);
        lua_pushinteger(lua, id.generation);
        lua_pushboolean(lua, destroy);
        lua_pushcclosure(lua, deviceAction, 4);
    }
    lua_pushinteger(lua, store.motion()[id.index].armyIndex);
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

void UnitScripts::advance(UnitScene& scene, const vfs::Vfs& content, TickIndex tick) {
    // Catalog entries are append-only. Ordinary matches never allocate a VM
    // or walk slots for scripting unless they contain a supported device.
    while (checkedTypes_ < scene.catalog.size()) {
        const auto type = static_cast<UnitTypeIndex>(checkedTypes_++);
        const auto* def = scene.catalog.def(type);
        if (!def || (def->name != "UEB5208" && def->name != "URB5206")) continue;
        // Model-only previews can register unit definitions without a Lua corpus.
        const auto path = "/units/" + def->name + "/" + def->name + "_script.lua";
        if (content.contains(path)) modules_.emplace(type, path);
    }
    if (modules_.empty()) return;
    if (!host_) {
        host_ = std::make_unique<ScriptHost>(content);
        if (!host_->errors().empty()) throw std::runtime_error(host_->errors().front());
        auto* lua = host_->lua();
        check(lua, luaL_dostring(lua, kDeviceBase));
    }
    auto& store = scene.store;
    retire(store);
    for (UnitIndex slot = 0; slot < store.slotCount(); ++slot) {
        const auto module = modules_.find(store.typeAt(slot));
        if (module != modules_.end() && store.slotAlive(slot) && !instances_.contains(slot)) {
            start(store, store.idAt(slot), module->second);
        }
    }
    host_->pump(tick);
    if (!host_->errors().empty()) throw std::runtime_error(host_->errors().front());
    retire(store);
}

} // namespace rm::app
