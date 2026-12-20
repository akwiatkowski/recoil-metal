#pragma once

#include "app/ScriptHost.hpp"
#include "core/sim/UnitStore.hpp"

#include <map>
#include <memory>

namespace rm::app {

struct UnitScene;

// Only stock classes with supported lifecycle hooks are hosted. Weapons,
// intel and upkeep remain native; Lua writes the same state as player orders.
class UnitScripts {
public:
    void beginTick(UnitScene& scene, const vfs::Vfs& content, TickIndex tick);
    void advance(const sim::UnitStore& store, TickIndex tick);
    void onBuilt(UnitScene& scene, const vfs::Vfs& content, sim::UnitId id);

private:
    struct Instance {
        sim::UnitId id;
        int ref;
    };
    void registerTypes(const UnitScene& scene, const vfs::Vfs& content);
    void start(UnitScene& scene, sim::UnitId id, const std::string& path, bool built);
    void retire(const sim::UnitStore& store);

    bool firstTick_ = true;
    std::size_t checkedTypes_ = 0;
    std::map<UnitTypeIndex, std::string> modules_;
    std::unique_ptr<ScriptHost> host_;
    std::map<UnitIndex, Instance> instances_;
};

} // namespace rm::app
