#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scripting/abi.h"
#include "jage/sim/sim.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The engine side of the language surfaces (manual chapter 22).
namespace jage::scripting {

[[nodiscard]] const JageApi& api() noexcept;
// Fills table entries in: the engine services of chapter 22 (bindings) install their functions this way at static initialisation.
void provide(void (*fill)(JageApi& table));
// The rows no linked subsystem provided: each still answers with the absent-service stub (manual 22, "Who fills a row").
[[nodiscard]] std::vector<std::string_view> unprovided_rows();
// Called by world_destroy before a world goes (the services drop what they keep per world); static initialisation only.
// Application.Quit of a script: true once one asked (the services library answers; a build without it never quits).
[[nodiscard]] bool quit_requested() noexcept;
void set_quit_source(bool (*source)() noexcept) noexcept;
// The end of a run without a player's host (`jage script run` and `script test`): the services drop what its game left, a decided end included.
void end_run();
void set_run_end(void (*hook)()) noexcept;
void on_world_released(void (*hook)(JageWorld* world));
// A native library of the game through platform::Library, by name (platform::shared_library_name) or path, loaded once per file and kept
// until the process ends (manual 22, "Native libraries"): its handle from 1, 0 with the reason in error.
[[nodiscard]] std::uint64_t open_native_library(std::string_view name, std::string& error);
// The rule a built player sets (build::Content::finish_game): a name of `files` (file name, what to open) opens that; names_only refuses
// paths and every other name, as a shipped (not development) build does. The default rule has no files and allows paths.
struct NativeLibraryRule {
    bool names_only = false;
    std::vector<std::pair<std::string, std::string>> files;
};
void set_native_library_rule(NativeLibraryRule rule);
// The game's project packages as packages_closure answers them: "<name> <version> <prefix>\n" per package in closure order.
void set_package_closure(std::string lines);
[[nodiscard]] std::string package_closure();
[[nodiscard]] void* native_library_symbol(std::uint64_t library, std::string_view name);
// One naming rule for native libraries (manual 22, "Native libraries"), shared by the build's checks, the start's list and the resolver.
// The extension a native library's file name ends in: ".dylib", ".dll" in any case, ".so" or ".so.N" (N digits and dots); empty: none.
[[nodiscard]] std::string_view native_library_extension(std::string_view name);
// The name a P/Invoke and a listed file share: without the extension and a lib prefix, in lower case where the file system folds case (Windows, macOS).
[[nodiscard]] std::string native_import_stem(std::string_view name);
// Two file names of one library on this platform: equal, or equal up to case where the file system folds case.
[[nodiscard]] bool same_library_file(std::string_view a, std::string_view b);
// The system's handle of a library the rule lists, for a P/Invoke name in any spelling; null for any other name.
[[nodiscard]] void* native_library_listed(std::string_view name);
// A prefab asset's handle (an entity id with index kPrefabIndex): the entity functions resolve it to the world's template of that
// prefab, which the resolver the scene service installs loads on first use (static initialisation only).
constexpr std::uint32_t kPrefabIndex = 0xFFFFFFFFu;
void set_prefab_resolver(ecs::Entity (*resolver)(JageWorld* world, std::uint32_t handle));
// Binds a project folder to the services (scenes, assets, fonts) for a command that runs scripts without a host, `jage script test
// --project`: the services library installs it; a build without it has none.
void set_project_binder(void (*binder)(std::string_view folder));
[[nodiscard]] bool bind_project(std::string_view folder);
// Called at the end of every host frame (end_frame): replication steps its networked worlds there; static initialisation only.
void on_frame_end(void (*hook)());
// A host that steps frames at a fixed rate (jage play --fixed-hz) sets its frame clock in nanoseconds: networked worlds run on it
// instead of the platform clock, so a run replays the same on every machine; negative (the default): the platform clock.
void set_host_clock(std::int64_t ns) noexcept;
[[nodiscard]] std::int64_t host_clock() noexcept;
// A repeatable load ends at the call or the next frame. The player clears this for --async-loads even at a fixed rate.
void set_fixed_clock(bool on) noexcept;
[[nodiscard]] bool fixed_clock() noexcept;
// The hash of the ABI lists (functions, parameters, structs); the generated C# surface carries it too.
[[nodiscard]] std::uint64_t abi_layout() noexcept;

// The ABI described for the generators: C types as spelled in abi.h.
struct AbiParam {
    std::string type;
    std::string name;
};
struct AbiFunction {
    std::string_view ret, name, doc;
    std::vector<AbiParam> params;
};
struct AbiStruct {
    std::string_view name;
    std::vector<AbiParam> fields;
    std::uint32_t size = 0;
};
[[nodiscard]] std::span<const AbiFunction> abi_functions();
// The rows that answer -1 or 0xFFFFFFFF, their documented none-value, in a build without their service.
[[nodiscard]] std::span<const std::string_view> absent_value_rows() noexcept;
[[nodiscard]] std::span<const AbiStruct> abi_structs();

[[nodiscard]] inline JageWorld* handle(ecs::World& w JAGE_LIFETIMEBOUND) noexcept { return reinterpret_cast<JageWorld*>(&w); }
[[nodiscard]] inline ecs::World& world_of(JageWorld* w JAGE_LIFETIMEBOUND) noexcept { return *reinterpret_cast<ecs::World*>(w); }
// Live CommandBuffer for a JageCommands* handle, or null with a scripting Error naming `entry`.
[[nodiscard]] ecs::CommandBuffer* live_commands(JageCommands* commands, std::string_view entry);
// Current slot table size and live query count of the query handle registry (tests and diagnostics).
[[nodiscard]] std::size_t query_registry_slots() noexcept;
[[nodiscard]] std::size_t query_registry_live() noexcept;
// A presentation-only read's refusal: the asked world steps or the calling thread is inside any step; one Error per world, or per
// reader for one that asks about no world (`what` names the reader: World.IsVisualReady, Assets.IsBound, ...).
[[nodiscard]] bool presentation_refused(JageWorld* w, std::string_view what);
[[nodiscard]] bool visual_ready_refused(JageWorld* w);
// Runs `hook` after a unit's code left (an unload, or the first half of a reload).
void on_code_left(void (*hook)());
void code_left();

// A simulation as scripts see it: an engine-owned sim bound for scripts, or one from sim_create.
[[nodiscard]] JageSim* bind(sim::Simulation& s);
void unbind(JageSim* s) noexcept;
[[nodiscard]] sim::Simulation& simulation(JageSim* s) noexcept;

// Script units (a C++ module, a C# assembly) own the systems and migration steps registered while their scope is open.
class UnitScope {
public:
    UnitScope(std::uint32_t unit, std::string_view name, std::uint64_t migration_owner = 0) noexcept;
    ~UnitScope();
    UnitScope(const UnitScope&) = delete;
    UnitScope& operator=(const UnitScope&) = delete;
private:
    std::uint32_t saved_;
    std::string_view saved_name_;
    std::uint64_t saved_owner_;
};
std::size_t remove_unit_systems(JageSim* s, std::uint32_t unit);
// Returns a fresh migration owner id for a UnitScope.
[[nodiscard]] std::uint64_t next_migration_owner() noexcept;
// Frees ABI migration step trampolines and inspector methods of `owner` once schema::remove_migrations(owner) has drained and succeeded;
// false when an inspector call of the owner still ran at the bound, so its code has to stay resident.
bool release_migration_steps(std::uint64_t owner);
// Marks `owner`'s ScriptMigrationStep records abandoned so they can be reclaimed once schema replaces all of them.
void mark_migration_steps_abandoned(std::uint64_t owner);
// Number of live ScriptMigrationStep trampoline records held by the scripting ABI.
[[nodiscard]] std::size_t script_migration_steps_count() noexcept;
struct LeavingCode;  // host.hpp: with `beside` the unit's collectible context goes there and is collected later
// Retires a schema owner's migrations, trampolines and optional CLR unit, abandoning with an Error diagnostic when held.
bool retire_schema_code(std::uint64_t owner, std::string_view name, std::string_view where, std::int32_t& clr, bool& collected, int max_tries = 10, LeavingCode* beside = nullptr);

// Inspector buttons and method conditions (manual 14, "Inspector attributes"): a loaded unit's, or engine-linked C++'s with owner 0.
using InspectorFn = std::int32_t (*)(void* value);
inline constexpr std::int32_t kInspectorMethodMissing = -2;  // no loaded code registered the method
inline constexpr std::int32_t kInspectorMethodRefused = -4;  // the caller's MCP server was started with --no-code
inline constexpr int kInspectorReleaseBoundMs = 100;          // how long a release waits for calls in flight
void register_inspector_method(std::string_view type, std::string_view method, InspectorFn fn, std::uint64_t owner);
[[nodiscard]] bool has_inspector_method(std::string_view type, std::string_view method);
// Moves on with every registration and release: answers cached under an older generation are stale.
[[nodiscard]] std::uint64_t inspector_methods_generation() noexcept;
// The method's answer on a value of its type, -1 when it threw; runs under no lock, counted as in flight.
std::int32_t call_inspector_method(std::string_view type, std::string_view method, void* value);
// Removes the owner's methods and waits at most kInspectorReleaseBoundMs for their calls in flight; false (with an Error naming them) after that.
bool release_inspector_methods(std::uint64_t owner);

struct SystemReport {
    std::string_view name;
    std::uint32_t unit = 0;
    std::uint32_t id = 0;
    std::int64_t frame_bytes = 0;  // managed bytes since the last end_frame
    std::int64_t total_bytes = 0;
    std::uint64_t calls = 0;
};
[[nodiscard]] std::vector<SystemReport> system_reports(JageSim* s);
// The start of a frame, before simulation: sends JAGE_CONTROL_FRAME_START when end_frame requested it or platform::device_epoch() moved.
void begin_frame();
[[nodiscard]] std::uint64_t frame_start_dispatches() noexcept;
// The end of a frame: per-system managed bytes and the runtime's GC report become profiler counters, the frame-end hooks
// run, then the managed frame end with the host frame's dt in seconds, then sim::compose_frame on the simulation's world.
void end_frame(JageSim* s, float dt);
// Only sim::compose_frame, for a driver that runs the managed frame end itself (sim_frame_composed, the C# test runner).
void frame_composed(JageSim* s);

// a layout change migrates the tracked worlds and needs a RelayoutScope; the batch applies whole or not at all
bool register_types(std::span<const JageTypeDesc> descs, std::string& error);
// The outcome code of the last register_types on this thread: a host reload reads it after the unit's entry.
enum class BatchStatus : std::uint8_t { None, Applied, RefusedByDrain, Refused };
[[nodiscard]] BatchStatus last_batch_status() noexcept;
void reset_batch_status() noexcept;
void track_world(ecs::World& w);
void untrack_world(ecs::World& w);
[[nodiscard]] bool script_type(std::uint64_t hash);  // a module or an assembly declared it, not the engine
class RelayoutScope {
public:
    RelayoutScope() noexcept;
    ~RelayoutScope();
    RelayoutScope(const RelayoutScope&) = delete;
    RelayoutScope& operator=(const RelayoutScope&) = delete;
};
std::uint32_t buffer_data(void* component, std::uint64_t type, std::uint32_t field, void** data);
void* buffer_resize(void* component JAGE_LIFETIMEBOUND, std::uint64_t type, std::uint32_t field, std::uint32_t count);
[[nodiscard]] const std::uint64_t* script_buffer_version(JageBuffer* buffer);
void resize_script_buffer(JageBuffer& b, std::uint32_t count);

// Game code that threw into the engine since the last reset (a system the runtime stopped, a handler): the run is not clean (manual 22).
struct ScriptFaults {
    std::uint64_t count = 0;
    std::vector<std::string> first;  // the first few, one line each
};
[[nodiscard]] ScriptFaults script_faults();
void reset_script_faults();
// True on a thread while script_fault_emit sends a fault's own Error through the diagnostics: its line is the fault's (manual 22, "Faults").
[[nodiscard]] bool emitting_fault() noexcept;

// The managed runtime: its control hook (JAGE_CONTROL_*) and the GC report totals since the last reset.
[[nodiscard]] bool managed_attached() noexcept;
std::int64_t managed_control(std::uint32_t op, std::int64_t arg = 0);
struct GcTotals {
    std::uint64_t frames = 0;
    std::uint64_t gen0 = 0, gen1 = 0, gen2 = 0;
    std::int64_t max_pause_ns = 0, total_pause_ns = 0;
    std::int64_t allocated_bytes = 0;
    std::int64_t heap_first = -1, heap_last = 0, heap_max = 0;
    std::uint64_t pauses_over_1ms = 0;
};
[[nodiscard]] GcTotals gc_totals() noexcept;
void reset_gc_totals() noexcept;

// The interned name table the ABI's profiler and diagnostics calls use (names live for the process).
[[nodiscard]] std::uint32_t name_id(std::string_view text);
[[nodiscard]] std::string_view name_text(std::uint32_t id) noexcept;

}  // namespace jage::scripting

JAGE_FP_STRICT_END
