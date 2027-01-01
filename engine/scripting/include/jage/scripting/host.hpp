#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/library.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Script units, the CoreCLR runtime and GC profiles (manual chapter 22).
namespace jage::scripting {

[[nodiscard]] bool framework_enabled(const std::string& root);

// GC configuration per platform profile.
struct GcProfile {
    std::string_view name;
    std::string_view doc;
    bool server = false;
    bool concurrent = true;
    std::uint64_t gen0_bytes = 0;        // the smallest gen0 budget (DOTNET_GCgen0size), 0: the runtime's
    std::uint32_t conserve_memory = 0;   // 0 to 9
    std::uint64_t heap_hard_limit = 0;   // 0: none
    std::uint64_t region_bytes = 0;      // 0: the runtime's 4 MB
    bool datas = false;                  // dynamic adaptation (server: heaps grow up to the process's cores)
    bool sustained_low_latency = true;   // during play
    std::uint64_t no_gc_region_bytes = 0;  // the budget loads run inside a no-GC region with, 0: none
};
[[nodiscard]] std::span<const GcProfile> gc_profiles() noexcept;
[[nodiscard]] const GcProfile* find_gc_profile(std::string_view name) noexcept;
// What is wrong with a port's profile of that name in its platform data; empty when it is well formed or absent.
[[nodiscard]] std::string gc_profile_error(std::string_view name);
// Why find_gc_profile returned no profile: the malformed field, else "no GC profile <name>".
[[nodiscard]] std::string gc_profile_missing(std::string_view name);
// The profile of this build: server for the server profile, editor for the editor, desktop otherwise.
[[nodiscard]] const GcProfile& default_gc_profile() noexcept;
// runtimeconfig properties (System.GC.*), process environment (DOTNET_GC*), NativeAOT MSBuild items.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> gc_runtime_properties(const GcProfile& p);
[[nodiscard]] std::vector<std::pair<std::string, std::string>> gc_environment(const GcProfile& p);
// Applies gc_environment(p) before jobs start; after start, never mutates the environment and warns if any knob differs.
bool apply_gc_environment(const GcProfile& p, bool warn_if_started = true);
[[nodiscard]] std::string gc_msbuild(const GcProfile& p);

struct ClrStatus {
    bool started = false;
    std::string dotnet_root;
    std::string runtime_assembly;  // Jage.Runtime.dll
    std::string gc_profile;
    bool diagnostics = false;  // the runtime's debugger, profiler attach and diagnostic port
};
// Starts the runtime once with the GC profile; later calls return the first result.
bool clr_start(const GcProfile& gc, std::string& error);
// The runtime's diagnostics for the next clr_start (manual 22, "Diagnostics"); unset, the profile's default decides.
void set_clr_diagnostics(bool on) noexcept;
[[nodiscard]] bool clr_diagnostics() noexcept;
// A profile's default: off in the server and host profiles, on in every other.
[[nodiscard]] bool clr_diagnostics_default(std::string_view profile) noexcept;
// Applies DOTNET_EnableDiagnostics=0 when diagnostics are off; refuses if the job system already started.
[[nodiscard]] bool prepare_clr_diagnostics(std::string& error);
[[nodiscard]] ClrStatus clr_status();
[[nodiscard]] std::string find_dotnet_root();
// In-process Jage.Runtime.dll override read before JAGE_RUNTIME_ASSEMBLY without mutating the process environment.
void set_runtime_assembly(std::string_view path);
[[nodiscard]] std::string find_runtime_assembly();
[[nodiscard]] bool clr_available() noexcept;  // built with CoreCLR hosting
// Before a std::_Exit: removes this process's debugger pipes and diagnostics socket from the temp folder. Never from a signal handler.
void clr_forget_runtime_files() noexcept;
// Bytes of the script ABI's memory_alloc not yet given back with memory_free (manual 22, "Engine memory").
[[nodiscard]] std::uint64_t script_memory_live_bytes() noexcept;

// The engine's C# toolchain as this binary finds it, in an install and in a build tree alike (manual 22, "Toolchain").
struct Toolchain {
    std::string root;          // the folder above the executable's that holds csharp/bin: the install prefix or the build tree
    std::string csharp;        // csharp/bin: Jage.Runtime, Jage.Testing, the analysers, Jage.Game.targets, Directory.Build.props
    std::string nuget_config;  // csharp/NuGet.config: the local feed and no other source
    std::string dotnet_home;   // the .NET SDK
    std::string dotnet;        // its executable
    std::string sdk_version;   // the SDK's: the pinned one, or a later patch of its feature band that this machine has
    std::string pinned_sdk, runtime_version, rid;  // pinned when the engine was built
    bool machine_sdk = false;  // an SDK of this machine, not the engine's own
};
// The C# folder alone, without the .NET SDK: what the project files of an IDE and the hashes of a build read.
bool find_csharp(Toolchain& out, std::string& error);
// False with the reason when the engine has no C#, no SDK folder, or neither its own .NET SDK nor one of this machine it compiles with.
bool find_toolchain(Toolchain& out, std::string& error);
// The same for a caller about to run dotnet: an engine without its .NET SDK fetches that part first (manual 01, "Engine parts").
bool need_toolchain(Toolchain& out, std::string& error);
// The .NET SDK of `roots` an engine pinned to `sdk` and `runtime` compiles with: the same feature band, no older patch, the reference pack and a
// runtime no older than the pinned one; the newest of them, the first folder at equal versions.
struct MachineSdk {
    std::string home, version, runtime;
};
[[nodiscard]] bool find_machine_sdk(std::span<const std::string> roots, std::string_view sdk, std::string_view runtime, MachineSdk& out);
// Whether this engine was built with C# (JAGE_CSHARP): without it find_toolchain always refuses.
[[nodiscard]] bool built_with_csharp() noexcept;
// The variables every dotnet call of the engine sets: no telemetry, no first-run output, nothing written into the user's environment.
[[nodiscard]] std::span<const std::pair<const char*, const char*>> dotnet_environment() noexcept;
// The temp folder of one dotnet call: the child's TMPDIR, TEMP and TMP, removed when the call ends (manual 01, "Temp folders").
class DotnetCallTemp {
public:
    DotnetCallTemp();
    // TMPDIR, TEMP and TMP on this call's folder, and NUGET_SCRATCH on the folder every call shares
    void add_to(std::vector<std::pair<std::string, std::string>>& environment) const;
    [[nodiscard]] const std::string& path() const noexcept JAGE_LIFETIMEBOUND { return dir_.path(); }
private:
    platform::ScopedTempDir dir_;
};
// NuGet's scratch, which holds its cross-process locks: one folder of the user cache for every dotnet call of every engine
[[nodiscard]] std::string nuget_scratch_directory();

// A project's C# (manual 39): the code folder's project compiled against the engine's SDK folder into the project's cache.
struct CodeBuild {
    std::string project;  // the JAGE project folder
    std::string csproj;   // instead of a project: one project file on the JAGE surface, compiled as it stands
    bool tests = false;   // the tests folder's assembly as well
    std::string package;  // instead of the tests folder's: this package's tests project (jage script test --package, manual 45)
    bool editor = false;  // the editor folder's assembly too, after the game's and with its client role (manual 14, "Editor code"); nothing without that folder
    bool development = true;
    bool debug = false;   // Debug code beside the Release output: not optimised, its symbols inside, the sources by their own paths (manual 22, "Debug code")
    bool force = false;   // compile even when no input changed
    bool server = false;  // the dedicated server's role: JageTargetRole server, which defines JAGE_SERVER (manual 22)
    std::string target_os;  // macos, windows or linux: JageTargetOs; empty: this host's
    std::function<void(std::string_view)> step;  // called on the building thread with what runs now, in words for the person who waits
};
// What a build spent before it knew whether to compile. A file unchanged since a check read it is not read again.
struct CodeCheck {
    double walk_s = 0, contents_s = 0, lists_s = 0, lock_s = 0;  // finding the inputs, their digests, the last compile's lists, another build
    std::uint64_t files = 0, read = 0;                           // digests asked for, and files read for them
};
// The OS a compile names as JageTargetOs: macos, windows or linux; any other value is refused with an error naming the three.
bool check_target_os(std::string_view os, std::string& error);
// The value of --code: release or debug; any other word is refused with an error naming the two.
bool read_code_choice(std::string_view word, bool& debug, std::string& error);
// This host's target OS: macos, windows or linux.
[[nodiscard]] std::string host_target_os();
struct CodeResult {
    std::string assembly;       // the game's assembly
    std::string test_assembly;  // with tests: the test assembly, the game's beside it
    std::string editor_assembly;  // with editor: the editor folder's assembly, the game's beside it
    std::string editor_error;     // with editor: why that folder did not compile; the game's own assembly is there all the same
    bool built = false;         // the compiler ran; false: every input was as the last build left it
    double seconds = 0;
    CodeCheck check;
    std::string log;            // the compiler's output of a build that ran
    std::vector<std::string> notes;  // what a build that ran says without a warning: the counts of JAGE0016 (manual 22)
    std::string inputs;         // the stamp over every input of the build (64 hex); empty: a closure it could not follow
    std::string content;        // the assembly's bytes as 16 hex digits of xxh64
    std::string sources;        // sources_hash of the project: what its compiler was given; empty: untrusted, for `sources_why`
    std::string sources_why;
    std::string server_sources;  // the server's own hash when role references make it send the client's hash
};
// 16 hex digits of xxh64 over an assembly's bytes; "missing" when it does not read.
[[nodiscard]] std::string assembly_content_hash(std::string_view path);
// The inputs hash the build that wrote an assembly left beside it (<assembly>.inputs): 64 hex digits, "untrusted" for a build whose
// inputs could not all be followed, "unknown" for an assembly no stamped build wrote.
[[nodiscard]] std::string assembly_inputs(std::string_view path);
// The sources hash beside an assembly, in the same three forms; "untrusted" and "unknown" name no code and never compare equal, not even to themselves.
[[nodiscard]] std::string assembly_sources(std::string_view path);
// Why the sources hash beside an assembly is untrusted, as its build said; empty for any other value.
[[nodiscard]] std::string assembly_sources_why(std::string_view path);
// Whether an assembly is Debug code, as the build that wrote it says beside it.
[[nodiscard]] bool assembly_is_debug(std::string_view path);
// The game's code as 64 hex digits: what the compiler of its client build was given, which it builds when not current (manual 39, "The
// sources hash"); a project that names its assemblies: its closure and those assemblies. False with `why` when untrusted.
[[nodiscard]] bool sources_hash(std::string_view project, std::string& hash, std::string& why);
// The stamped build's project-file reader without a build: each input's name below the root ('../' above it), and the stamp's own
// inputs hash a client build of this host records (empty when untrusted) with its reason to compile every time (manual 39, "Tests").
struct ProjectInputs {
    std::vector<std::string> names;
    std::string value;
    std::string why;
};
[[nodiscard]] bool project_inputs(std::string_view project, ProjectInputs& out, std::string& error);
// The sources hash of the compile lists in `lists_dir` (a stamped build leaves its own in <project>/cache/code/compile), without a build.
[[nodiscard]] bool sources_of_lists(std::string_view project, std::string_view lists_dir, std::string& hash, std::string& why);

// The game code this process runs, the `code` part of the protocol version (manual 27, "Protocol version"): a sources hash's first
// 16 hex digits, 0 for none, an untrusted or an unknown one. One value per process, set before the first game unit loads.
enum class CodeKind : std::uint8_t { None = 0, Hash = 1, Untrusted = 2, Unknown = 3 };
struct RunningCode {
    std::uint64_t value = 0;
    CodeKind kind = CodeKind::None;
    std::string detail;  // the assembly an unknown value came from, the reason of an untrusted one
    std::string origin;  // the assembly file that set it; empty when a manifest or the host did
    bool debug = false;  // Debug code, as the build of `origin` says
    std::array<std::uint64_t, 2> other{};  // the values of the project's builds of the other of Debug and Release beside `origin`: a client's and a server's, 0 for none
};
// Sets it from a sources value (64 hex digits, "untrusted", "unknown"; empty: no C#); false when one was set before, which stays.
bool set_running_code(std::string_view sources, std::string_view detail, std::string_view origin = {});
// A reload of the assembly `origin` that set the value: the value follows the reloaded code; false (unchanged) when another source set it.
bool reload_running_code(std::string_view origin, std::string_view sources, std::string_view detail);
[[nodiscard]] RunningCode running_code();
[[nodiscard]] std::uint64_t running_code_value() noexcept;
// Forgets it, so the next set takes: the start of a run that plays in process (the player, the editor's play mode, a test).
void clear_running_code() noexcept;
// The value of a sources text: the first 16 of its 64 hex digits, 0 for any other text.
[[nodiscard]] std::uint64_t code_of_sources(std::string_view sources) noexcept;
// A text as the name of an assembly and a namespace: its letters, digits, underscores and dots, no part starting with a digit; Game when none is left.
[[nodiscard]] std::string code_name(std::string_view text);
// Whether the project's code folder (source/) holds C#, and whether its tests folder (tests/) does.
[[nodiscard]] bool project_has_code(std::string_view project);
[[nodiscard]] bool project_code_mentions_start_gate(std::string_view project);
[[nodiscard]] bool project_has_tests(std::string_view project);
[[nodiscard]] bool project_has_editor_code(std::string_view project);
// write_code_files, and what a project with C# lacks, from its name: Directory.Build.props, the project files of source, tests and editor,
// and the solution of code_solution.
bool write_project_files(std::string_view project, std::string& error);
// The files libraries register for code editors (core::code_files), written below the project's cache/code where their text differs.
bool write_code_files(std::string_view project, std::string& error);
// What code editors need for one kind of a project's files (manual 14, "Code editors").
struct IdeSupport {
    std::vector<std::string> extensions;  // recommended in .vscode/extensions.json
    core::json::Object settings;          // of .vscode/settings.json: an object adds the members and a list the entries that are not there, any other value where none stands
    bool renew = false;                   // they name this engine's folders, so an object's member and a plain value replace the one that stands there
    std::vector<std::pair<std::string, bool (*)(const core::json::Value&)>> outdated;  // of a list in `settings`: which entries were written here before, so one the list lacks now goes
    core::json::Array tasks;              // of .vscode/tasks.json: one with the label of a task that stands there renews the members it has
    std::vector<std::pair<std::string, std::string>> folders;  // links below cache/code, name and the engine's folder, so that a setting names no path of a machine
};
// Makes the links of `kinds` and points each at this engine's folder.
bool link_engine_folders(std::string_view project, std::span<const IdeSupport> kinds, std::string& error);
// VS Code's and Cursor's workspace files for the project, with those links: what `kinds` ask for and, for a project with C# or when `csharp_opened`, the C#
// extensions and this engine's .NET SDK for them. What a person wrote is kept; a file with comments stays as it is, and `error` holds the settings it needs.
bool write_ide_settings(std::string_view project, std::string& error, std::span<const IdeSupport> kinds = {}, bool csharp_opened = false);
// Writes those files where they lack and compiles Release, or Debug with CodeBuild::debug, with the engine's SDK.
bool build_project_code(const CodeBuild& build, CodeResult& result, std::string& error);
// The assembly a run of the project loads when it names none: empty and true without code, false when the code does not compile.
bool project_code_assembly(std::string_view project, std::string& assembly, std::string& error, bool server = false, std::string_view target_os = {}, bool development = true, bool debug = false);
// Whether project.json names the game's assemblies itself (player.assemblies): a run loads them as they are and compiles none.
[[nodiscard]] bool project_names_assemblies(std::string_view project);
// The already-built client assembly of `project` in cache/code/csharp/out, or of its Debug code in out-debug, if it exists on disk; empty without writing or compiling.
[[nodiscard]] std::string find_built_project_assembly(std::string_view project, bool debug = false);
// The editor folder's built assembly; empty when there is none or it was compiled against another build of the game than the one in the output.
[[nodiscard]] std::string find_built_editor_assembly(std::string_view project, bool debug = false);
// The solution write_project_files made for a code editor: a game with tests or editor code. Empty when the project needs none.
[[nodiscard]] std::string code_solution(std::string_view project);

// A game's or package's [Tool] method (manual 22, "Tools").
struct ToolInfo {
    std::string name;         // the menu path the attribute gives
    std::string method;       // Namespace.Type.Method
    std::string assembly;     // the assembly's name
    std::string description;
    bool arguments = false;   // takes the run's arguments as string[]
};
struct ToolRequest {
    std::string project;              // the project folder: its code compiles unless `assembly` names one; the caller binds it
    std::string assembly;             // a compiled game assembly instead of the project's code
    std::string name;                 // the tool to run by its name or method; empty: list only
    std::vector<std::string> args;    // what the tool's string[] receives
    bool capture = false;             // the tool's console output into ToolResult::output instead of this process's stdout
};
struct ToolResult {
    int exit_code = 2;                // the tool's int, 0 for void, 1 when it threw, 2 when no tool ran
    std::string error;                // why no tool ran, or the exception the tool threw
    std::string output;               // with capture: what the tool wrote to the console
    std::vector<ToolInfo> tools;      // sorted by name
    std::vector<std::string> problems;  // [Tool] methods that cannot run and names two methods share
    std::string bank{};  // water.bank parameters of a successful editor tool
};
// Compiles the project's code, starts the runtime, lists the [Tool] methods of the game and the libraries beside it and runs one;
// false with `error` when the runtime or the code is not there, a tool's own failure is the result's exit code and error.
bool run_tools(const ToolRequest& request, ToolResult& result, std::string& error);

// Calls the [UnmanagedCallersOnly] `static int Method(byte*, int)` of `type_name` ("Namespace.Type, Assembly") with the argument's bytes;
// the assembly loads into the default context once per path, and the runtime must be started (clr_start).
bool clr_call(std::string_view assembly, std::string_view type_name, std::string_view method, std::string_view argument, std::int32_t& result, std::string& error);
// Whether a managed unit context handle is still alive: 1, 0 when collected, -1 for an unknown handle or no runtime.
[[nodiscard]] std::int32_t clr_context_alive(std::int32_t handle);

// The folder this process copies a C++ module into before it loads it: "modules" below platform::process_temp_directory().
[[nodiscard]] std::string module_copy_directory();

enum class UnitKind : std::uint8_t { Module, Assembly, Static };

struct UnitInfo {
    std::uint32_t id = 0;
    UnitKind kind = UnitKind::Module;
    std::string name;
    std::string path;               // the source file the unit loads from (empty for static units)
    std::uint64_t loads = 0;        // 1 after the first load, +1 per reload
    std::int64_t stamp_ns = 0;      // the file's modification time at the last load
    std::uint64_t stamp_size = 0;
    std::int64_t last_reload_ns = 0;
    bool last_unload_collected = true;  // an assembly's collectible context was collected at the last reload or unload
};

// A compiled C# assembly loaded into a collectible context for its schema types, inspector methods and migrations without entering IGame.
struct SchemaUnit {
    std::string path;
    std::int64_t stamp_ns = 0;
    std::uint64_t stamp_size = 0;
    std::uint64_t steps_owner = 0;
    std::int32_t clr = 0;
    bool collected = true;
};
// Loads an assembly's generated schema definitions into the registry for Edit Mode; starts CoreCLR when needed.
bool load_assembly_schemas(std::string_view path, SchemaUnit& out, std::string& error, const GcProfile* gc = nullptr);

// Code that left its host while its contexts are still in memory (manual 22, "Reload and unload"): collect_code on any thread but the one
// that plays, then end_code on that one, which logs a context something holds.
struct LeavingCode {
    struct Context { std::string name; std::int32_t clr = 0; bool schemas = false; };
    std::vector<Context> contexts;
    std::function<void(std::int32_t, bool)> schema_collected;
};
void collect_code(const LeavingCode& code);
void end_code(LeavingCode& code);
void hold_code_collection(bool on) noexcept;  // tests: collect_code waits while it is on
[[nodiscard]] bool debugger_attached();  // one of managed code, to this process
// What left while one was attached stays loaded, since its breakpoints stand in that code (manual 22, "Debug code: engine reference").
[[nodiscard]] std::size_t kept_code() noexcept;  // contexts
[[nodiscard]] LeavingCode let_kept_code_go();    // once none is attached any more, for collect_code and end_code
// Any thread: starts CoreCLR when needed, reads and loads the assembly, so load_assembly_schemas on the owner thread has only the registration left.
bool prepare_assembly_schemas(std::string_view path, std::string& error, const GcProfile* gc = nullptr);
void forget_prepared_schemas();  // those no load took
// Removes migrations and inspector methods of `unit` and unloads its collectible context; with `beside` that context goes there.
void unload_assembly_schemas(SchemaUnit& unit, LeavingCode* beside = nullptr);

// What ScriptHost::load_assembly does besides the game's own entry, one step after the other. Read and Compile run on any thread (Read starts
// CoreCLR when needed), EnterModules, the game's module initialisers, on the thread that plays. False when a step did not: load_assembly says why.
enum class AssemblyStep : std::int32_t {
    Read = 0, EnterModules = 1, Compile = 2,
    Types = 4,  // on any thread and by itself: reads the assembly for the next load_assembly_schemas of it; nothing of it runs
    CompileBeside = 5,  // on any thread: returns at once, the methods compile on threads of their own beside the load and play; false before EnterModules of a game with initialisers
};
bool prepare_assembly(std::string_view path, AssemblyStep step, const GcProfile* gc = nullptr);
void hold_assembly_preparation(bool on) noexcept;  // tests: prepare_assembly waits while it is on
void forget_prepared_assemblies();  // ends one that runs, drops those no load took
// Checks ECMA-335 metadata for a generated Jage.Generated.StartGateEntry without starting CoreCLR.
[[nodiscard]] bool assembly_has_start_gate(std::span<const std::uint8_t> bytes);
[[nodiscard]] bool assembly_file_has_start_gate(std::string_view path);
// Runs an assembly start gate before the window; keeps its context prepared so load_assembly reuses static state.
bool run_assembly_start_gate(std::string_view path, bool& ran, std::string& error, const GcProfile* gc = nullptr);
void discard_assembly_start_gate(std::string_view path);
// Opens a NativeAOT game library once (reused by load_library) and runs jage_game_start_gate if exported.
bool run_library_start_gate(std::string_view path, bool& ran, std::string& error, const GcProfile* gc = nullptr);
// Opens a C++ gameplay module once (reused by load_module) and runs jage_module_start_gate if exported.
bool run_module_start_gate(std::string_view path, bool& ran, std::string& error);
void discard_module_start_gate(std::string_view path);

class ScriptHost {
public:
    ScriptHost(ecs::World& world, sim::Simulation& sim);
    ~ScriptHost();
    ScriptHost(const ScriptHost&) = delete;
    ScriptHost& operator=(const ScriptHost&) = delete;

    // A C++ gameplay module (shared library exporting jage_module_entry); loads a private copy so a rebuild can replace the file.
    bool load_module(std::string_view path, std::string& error);
    void set_prepare_jit(bool enabled) noexcept { prepare_jit_ = enabled; }
    // A C# game assembly built against Jage.Runtime; starts the runtime with `gc` when it is not running yet.
    bool load_assembly(std::string_view path, std::string& error, const GcProfile* gc = nullptr);
    // A unit linked into the binary: a static C++ module or a NativeAOT game's jage_game_entry.
    bool load_static(std::string_view name, JageModuleEntryFn entry, JageModuleExitFn exit, std::string& error);
    // A client build's NativeAOT game library (jage_game_entry, jage_game_exit); it stays loaded for the process, as NativeAOT cannot unload.
    bool load_library(std::string_view path, std::string& error);
    // Unloads and loads the unit again from its file; the world and its entities stay. A reload the schema refuses (a
    // reader held a changed definition back) keeps the old code running and is retried after 1 s, doubling to 32 s.
    bool reload(std::uint32_t unit, std::string& error);  // false for an assembly while a debugger is attached: the poll after the detach reloads it
    // The next reload of the unit runs at once, without waiting out a refused reload's back-off.
    void retry_reload_now(std::uint32_t unit) noexcept;
    bool unload(std::uint32_t unit, std::string& error);
    // The assemblies that unload from now on, those of the destructor included, leave their contexts to `code`; null: they unload whole.
    void leave_code_to(LeavingCode* code) noexcept { leaving_ = code; }
    // Reloads every unit whose file changed since its load; the count reloaded.
    std::size_t poll(std::string* error = nullptr);
    void begin_frame();
    // the host frame's dt in seconds: 1/hz under a fixed rate, else the frame's wall time
    void end_frame(float dt);

    [[nodiscard]] std::span<const UnitInfo> units() const noexcept JAGE_LIFETIMEBOUND { return infos_; }
    [[nodiscard]] const UnitInfo* unit(std::uint32_t id) const noexcept JAGE_LIFETIMEBOUND;
    // Whether an assembly unit's collectible context is alive; the host holds it from its load until it leaves.
    [[nodiscard]] bool context_alive(std::uint32_t unit) const;
    // The managed context handle of an assembly unit (0 for any other kind or unknown unit); clr_context_alive checks it after shutdown.
    [[nodiscard]] std::int32_t clr_handle(std::uint32_t unit) const noexcept;
    // The key the unit's migration steps are registered under (schema::register_migration_step); 0 for no such unit.
    [[nodiscard]] std::uint64_t migration_owner(std::uint32_t unit) const noexcept;
    [[nodiscard]] JageSim* sim() const noexcept { return sim_; }
    [[nodiscard]] ecs::World& world() const noexcept { return world_; }

private:
    struct Unit;
    bool enter(Unit& u, bool reload, std::string& error);
    void leave(Unit& u);
    void leave_keeping(Unit& u);
    bool refuse_reload(Unit& u, std::int64_t ns, std::uint64_t size, const std::string& why, bool reentered, std::string& error);
    ecs::World& world_;
    JageSim* sim_;
    std::vector<std::unique_ptr<Unit>> units_;
    std::vector<UnitInfo> infos_;
    std::uint32_t next_id_ = 1;
    LeavingCode* leaving_ = nullptr;
    bool prepare_jit_ = false;
};

// One headless run of a unit on a fresh world (`jage script run`, the probes, the tests).
struct RunOptions {
    std::string module;
    std::string assembly;
    std::string static_name;        // a unit linked into the binary: its entry and exit
    JageModuleEntryFn static_entry = nullptr;
    JageModuleExitFn static_exit = nullptr;
    std::uint64_t steps = 600;
    std::uint32_t hz = 60;
    std::uint64_t reload_at = 0;    // reloads the unit before this step, 0: never
    std::string reload_from;        // copied over the unit's file before that reload
    const GcProfile* gc = nullptr;
    std::uint64_t warmup = 60;      // steps before the steady-state allocation count starts
    unsigned restart_workers_after_warmup = 0;  // when non-zero, restarts the job pool with a pool of N workers (N - 1 fresh OS threads beside worker 0) right after warmup
    bool realtime = false;          // paced to the base rate in real time instead of unbounded
};
struct RunResult {
    bool ok = false;
    std::string error;
    std::uint64_t hash = 0;
    std::uint64_t entities = 0;
    std::uint64_t steps = 0;
    std::int64_t reload_ns = 0;
    bool reload_collected = true;
    std::int64_t steady_managed_bytes = 0;
    std::int64_t heap_start = -1, heap_mid = -1, heap_end = -1;  // managed heap after full collections: warmup end, half-way, end
    std::int64_t gc_server = -1, gc_limit = -1;  // what the managed runtime reports it runs with  // managed heap after a full collection at the warmup's end and after the run
    std::int64_t wall_ns = 0;
    std::uint64_t script_memory_held = 0, script_memory_left = 0;  // engine memory of scripts at the run's end and after its game left
    std::vector<SystemReport> systems;
    GcTotals gc;
};
[[nodiscard]] RunResult run_game(const RunOptions& o);
[[nodiscard]] std::string run_json(const RunResult& r);
// JAGE_SCRIPTING_DIR, then "<exe dir>/../scripting", then "<exe dir>/scripting".
[[nodiscard]] std::string find_script_file(std::string_view file);

}  // namespace jage::scripting

JAGE_FP_STRICT_END
