#pragma once

// A Lua 5.4 implementation of `rm::sim::ScriptTaskHost` (`C-228`, `C-318`).
//
// WHAT THIS IS FOR. The sim's `ScriptTaskHost` port is the seam at which a real Lua runtime
// (rather than the `RecordingTasks` test stub or `EnhancementTasks` built-ins) drives a
// task's lifecycle: `OnPreCreate` / `OnCreate` once on creation, `TaskTick(result)` once per
// scheduler beat, and `OnDestroy` once when the queue retires the order. Every shop task the
// engine ships is one Lua file with those three (now four) globals; this host lets a test
// execute one such file through the port and observe its lifecycle.
//
// WHY `registerTask` TAKES THE SCRIPT'S SOURCE. `C-268` says mods cannot shadow, but the
// sim's script tasks are loaded by module path — not by class name — so a test fixture
// mounts a scratch directory into a `vfs::Vfs` and points the host at it the same way
// `loadWeaponVisuals` does. `register` short-circuits that for tiny fixtures and lets a
// test inline the source it would otherwise write to disk.
//
// BOUND TO ONE VM AND ONE CONTENT TREE. The bootstrap, the loaded modules, and the
// instantiated class tables all live inside one `lua_State`. Two hosts = two VMs; the
//registry in one VM does not bleed into the other.
//
// Gameplay coroutines share this VM's class tables and imports, not the FAF AI sandbox.

#include "core/sim/ScriptTask.hpp"
#include "core/vfs/Vfs.hpp"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct lua_State;

namespace rm::app {

/// One task's Lua source registered with the host.
///
/// A registered source takes the fast path; the `modulePath` form lets the same task name
/// resolve a VFS module when the task is actually shipped through a blueprint path.
struct ScriptTaskRegistration {
    /// The module path the Lua `import` would use (`/lua/...`) when the source is registered
    /// out of a VFS, empty when `source` is inlined.
    std::string modulePath;
    /// The Lua source. Loaded inside an environment named `modulePath` (or `taskName` when
    /// `modulePath` is empty); `TypeClass = Class(...) { ... }` is the binding the host reads
    /// on first dispatch.
    std::string source;
};

/// A `ScriptTaskHost` driven by a Lua 5.4 VM (`C-228`) and a `vfs::Vfs` content tree.
///
/// Tasks are dispatched by NAME; the host keeps a small registry that maps a task name
/// either to an inlined Lua source or to a module path it `import`s from `content` on first
/// use. The chosen source declares a class assigned to `TypeClass`; the host instantiates
/// one table per `(unit, task)` invocation and threads the four hooks — `OnPreCreate`,
/// `OnCreate`, `TaskTick(result)`, `OnDestroy` — through its methods.
///
/// The host's lifetime is bound to the lifetime of `content`: the bootstrap holds onto a
/// pointer rather than copying the VFS, so the VFS must outlive every script task the host
/// dispatches.
class ScriptHost final : public rm::sim::ScriptTaskHost {
public:
    explicit ScriptHost(const rm::vfs::Vfs& content);
    ~ScriptHost() override;

    ScriptHost(const ScriptHost&) = delete;
    ScriptHost& operator=(const ScriptHost&) = delete;

    /// Borrowed for installing gameplay bindings and dispatching their callbacks.
    [[nodiscard]] lua_State* lua() const noexcept { return lua_; }

    /// Run one 10 Hz simulation beat, including threads forked or signalled mid-pass.
    void pump(std::uint64_t tick);

    /// Cancel threads forked with the given Lua table as owner. Preserves the VM stack.
    void killThreads(int ownerIndex);

    /// Registers a task by `taskName` → `reg`. The task is dispatched the same way it would
    /// be in retail: a class table `TypeClass` declared by the source, instantiated once per
    /// dispatch, fed the four hook calls.
    void registerTask(std::string_view taskName, ScriptTaskRegistration reg);

    /// Publishes the match's mod list into the host VM (`C-313`): orders `mods`
    /// by `before`/`after` uid constraints (uid-alphabetical otherwise) and
    /// installs the resulting table as both `_G.__active_mods` and
    /// `_G.gameInfo.GameMods`, mirroring retail's native build from
    /// `gameInfo.GameMods` (`0x0052fece`). Mounting stays with the caller: the
    /// host borrows `content_` read-only, so each mod's `mountMod` (which
    /// registers its hookdir for the `C-311` concat) must happen on the VFS
    /// before dispatch. Each entry carries uid, name, location (the VFS mount
    /// point), ui_only, and hookdir, matching `mods.lua`'s `LoadModInfo`.
    void setActiveMods(std::vector<rm::vfs::ActiveMod> mods);

    /// Publishes the funded-economy surface the shipped `Enhancing` beat reads
    /// (`C-436`, `EnhanceTask.lua:44-84`): `unit:GetResourceConsumed()` returns
    /// `consumed` (0 = starved, the `obtained > 0` funded guard), and
    /// `unit.WorkItemBuildTime` is the seconds of work `OnWorkBegin` derived
    /// (`GetBuildRate()` stays 1.0 work-unit per beat). Keyed by unit; unset
    /// units read zero funding with no build time, exactly the current stall.
    void publishTaskFunding(rm::sim::UnitId unit, double buildTimeSeconds,
                            double consumed);
    /// Reads back the unit table's `WorkProgress` fraction (`SetWorkProgress`
    /// mirror) for tests; -1 when the unit has no table yet.
    [[nodiscard]] double taskWorkProgress(rm::sim::UnitId unit) const;
    /// Reads back a Lua global number for tests (-1 when absent or
    /// non-numeric); used to observe completion-time values the shipped
    /// `OnDestroy` zeroes afterwards.
    [[nodiscard]] double taskGlobalNumber(const char* name) const;


    /// Module, lifecycle and coroutine failures, in dispatch order.
    [[nodiscard]] const std::vector<std::string>& errors() const noexcept;

    // --- The ScriptTaskHost lifecycle (`C-228`, `C-318`) -----------------
    void onPreCreate(rm::sim::UnitId unit, std::string_view task,
                     std::span<const std::uint8_t> commandData,
                     rm::sim::ScriptTaskState& state) noexcept override;
    void onCreate(rm::sim::UnitId unit, std::string_view task,
                  std::span<const std::uint8_t> commandData,
                  rm::sim::ScriptTaskState& state) override;
    [[nodiscard]] std::int32_t taskTick(rm::sim::UnitId unit, std::string_view task,
                                        std::span<const std::uint8_t> commandData,
                                        rm::sim::ScriptTaskState& state) override;
    void onDestroy(rm::sim::UnitId unit, std::string_view task,
                   std::span<const std::uint8_t> commandData,
                   rm::sim::ScriptTaskState& state) override;

private:
    struct Instance {
        std::uint32_t self = 0;
    };
    // `C-228` task natives (`0x0062a1b0`… `0x0062a040`, `C-436`): `GetUnit`
    // hands the instance its owning unit table, `SetAIResult` records the
    // 0..3 result the dispatcher's `aiResult` state carries, and the `Enhance`
    // family carries the `EnhanceTask.lua:11-80` `Stopping`/`Enhancing` beats.
    // All file-local in the .cpp; the entry points below wire them per dispatch.
    void pushTaskNatives(rm::sim::UnitId unit, const std::string& taskKey,
                         rm::sim::ScriptTaskState* state);
    void clearTaskNatives();
    void bindTaskNatives(rm::sim::UnitId unit, const std::string& taskKey,
                         rm::sim::ScriptTaskState* state);

    [[nodiscard]] Instance ensureInstance(rm::sim::UnitId unit, std::string_view task,
                                          rm::sim::ScriptTaskState& state,
                                          std::span<const std::uint8_t> commandData);

    const rm::vfs::Vfs& content_;
    lua_State* lua_;  // owned through `impl_->state`; bare pointer for hot-path lookup
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rm::app
