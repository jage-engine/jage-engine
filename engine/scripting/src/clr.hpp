#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/scripting/abi.h"

// The managed side of the script host (clr_host.cpp, manual chapter 22).
namespace jage::scripting {
// a confined call reads the parts of a .NET folder that hold no file of its user: ~/.dotnet keeps certificates too
void admit_dotnet_reads(const std::string& root);

// Loads a game assembly into a new collectible context; `handle` names the context for clr_unload.
bool clr_load(std::string_view path, JageSim* sim, std::uint32_t flags, std::int32_t& handle, std::string& error);
// What clr_load does besides the game's own entry, for the next clr_load of the same file (host.hpp, AssemblyStep).
bool clr_prepare_game(std::string_view path, std::int32_t step);
// Ends a clr_prepare_game that runs and lets go of what no clr_load took; nothing while no runtime runs, also while one starts.
void clr_forget_prepared_games();
// Releases the context's systems and unloads it; `collected` tells whether the GC freed the context.
bool clr_unload(std::int32_t handle, bool& collected, std::string& error);
// clr_unload and clr_unload_schemas in parts: Begin and End on the thread that plays, Collect, which waits, between them on any other.
// 1 when done, 0 from Collect and End while something still holds the context, -1 for an unknown handle or no runtime.
enum class ClrUnloadStep : std::int32_t { Begin = 0, Collect = 1, End = 2, Keep = 3, LetGo = 4 };  // Keep: a Begin whose code stays loaded until LetGo
std::int32_t clr_unload_in_steps(std::int32_t handle, bool schemas, ClrUnloadStep step);
// A reload's first half: the unit's systems and game state go; its context stays loaded until clr_unload.
bool clr_leave(std::int32_t handle);
// A refused reload: the context clr_leave kept runs its game entry again.
bool clr_reenter(std::int32_t handle, JageSim* sim, std::uint32_t flags);
// Whether the context of a loaded game is alive: 1, 0 when the collector took it, -1 for an unknown handle or no runtime.
std::int32_t clr_alive(std::int32_t handle);
// The game's own assemblies the context loaded from its directory so far (its dependencies, never Jage.Runtime).
void clr_dependencies(std::int32_t handle, std::vector<std::string>& out);
// Registers generated schema types, inspector methods and migrations from a compiled assembly without entering IGame.
bool clr_register_schemas(std::string_view path, std::int32_t& handle, std::string& error);
// The slow half of it on any thread: the assemblies read and loaded, for the next clr_register_schemas of the same file; an empty path lets go of what is left.
bool clr_prepare_schemas(std::string_view path, std::string& error);
// Unloads a collectible schema context created by clr_register_schemas.
bool clr_unload_schemas(std::int32_t handle, bool& collected, bool& runs, std::string& error);  // runs: a scene tool's run holds it until it ends

// Edit Mode (edit_mode.cpp); `table` holds the engine's functions the call may use, `text` takes what the managed side says.
std::int32_t clr_edit_check(std::string_view path, std::string& text);  // any thread: 0 no setup, 1 it may run, -1 with the reason
std::int32_t clr_edit_setup(std::int32_t schemas, const JageApi* table, JageWorld* world, std::string& text);
std::int32_t clr_edit_update(std::int32_t handle, std::int32_t index, const JageApi* table, JageWorld* world, const double* frame, const std::uint64_t* counts, std::string& text);
std::int32_t clr_edit_stop(std::int32_t handle, std::int32_t index, const JageApi* table, std::string& text);

// Scene tools (scene_tool.cpp); check and run on any thread. `input` is scene_tool.cpp's ToolCall.
std::int32_t clr_tool_check(std::string_view path, std::string& text);  // 0 no tool, 1 with the refused ones, a line each, -1 with the reason
std::int32_t clr_tool_open(std::int32_t schemas, std::string& text);
void clr_tool_close(std::int32_t schemas);
std::int32_t clr_tool_run(std::int32_t schemas, std::int32_t index, void* input, std::string& text);

// Runs an assembly start gate before the window; keeps its context prepared so clr_load reuses static state.
bool clr_run_start_gate(std::string_view path, bool& ran, std::string& error);
// Discards a context kept by clr_run_start_gate when startup ends before clr_load.
void clr_discard_start_gate(std::string_view path);

}  // namespace jage::scripting
