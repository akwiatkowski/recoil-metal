#pragma once

#include "app/ScriptHost.hpp"
#include "core/sim/UnitStore.hpp"

#include <map>
#include <memory>

namespace rm::app {

struct UnitScene;

// Only the two stock device classes deriving directly from Unit are hosted.
// Other units retain their native implementation; do not run both paths.
class UnitScripts {
public:
    void advance(UnitScene& scene, const vfs::Vfs& content, TickIndex tick);

private:
    struct Instance {
        sim::UnitId id;
        int ref;
    };
    void start(sim::UnitStore& store, sim::UnitId id, const std::string& path);
    void retire(const sim::UnitStore& store);

    std::size_t checkedTypes_ = 0;
    std::map<UnitTypeIndex, std::string> modules_;
    std::unique_ptr<ScriptHost> host_;
    std::map<UnitIndex, Instance> instances_;
};

} // namespace rm::app
