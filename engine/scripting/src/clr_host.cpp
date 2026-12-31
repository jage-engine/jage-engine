// CoreCLR hosting through hostfxr (manual chapter 22).
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "clr.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/version.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/time.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/managed_call.hpp"

#if JAGE_CLR_HOSTING
#include <coreclr_delegates.h>
#include <hostfxr.h>
#endif

namespace jage::scripting {
namespace {

using LoadFn = std::int32_t (*)(const std::uint8_t* path, std::int32_t length, JageSim* sim, std::uint32_t flags);
using PrepareGameFn = std::int32_t (*)(const std::uint8_t* path, std::int32_t length, std::int32_t step);
using UnloadFn = std::int32_t (*)(std::int32_t handle);
using UnloadInStepsFn = std::int32_t (*)(std::int32_t handle, std::int32_t schemas, std::int32_t step);
using AliveFn = std::int32_t (*)(std::int32_t handle);
using LeaveFn = std::int32_t (*)(std::int32_t handle);
using ReenterFn = std::int32_t (*)(std::int32_t handle, JageSim* sim, std::uint32_t flags);
using DependenciesFn = std::int32_t (*)(std::int32_t handle, std::uint8_t* out, std::int32_t capacity);
using AttachFn = std::int32_t (*)(const JageApi* api);
using RefusalFn = std::int32_t (*)(char* text, std::int32_t capacity);
using RegisterSchemasFn = std::int32_t (*)(const std::uint8_t* path, std::int32_t length, std::uint8_t* text, std::int32_t capacity, std::int32_t* written);
using UnloadSchemasFn = std::int32_t (*)(std::int32_t handle);
using EditCheckFn = std::int32_t (*)(const std::uint8_t* path, std::int32_t length, std::uint8_t* text, std::int32_t capacity, std::int32_t* written);
using EditSetupFn = std::int32_t (*)(std::int32_t schemas, const JageApi* table, JageWorld* world, std::uint8_t* text, std::int32_t capacity, std::int32_t* written);
using EditUpdateFn = std::int32_t (*)(std::int32_t handle, std::int32_t index, const JageApi* table, JageWorld* world, const double* frame, const std::uint64_t* counts, std::uint8_t* text, std::int32_t capacity, std::int32_t* written);
using ToolOpenFn = std::int32_t (*)(std::int32_t schemas, std::uint8_t* text, std::int32_t capacity, std::int32_t* written);
using ToolCloseFn = void (*)(std::int32_t schemas);
using ToolRunFn = std::int32_t (*)(std::int32_t schemas, std::int32_t index, void* input, std::uint8_t* text, std::int32_t capacity, std::int32_t* written);
using EditStopFn = std::int32_t (*)(std::int32_t handle, std::int32_t index, const JageApi* table, std::uint8_t* text, std::int32_t capacity, std::int32_t* written);
using RunStartGateFn = std::int32_t (*)(const std::uint8_t* path, std::int32_t length);
using DiscardStartGateFn = void (*)(const std::uint8_t* path, std::int32_t length);

// -1: the profile decides, 0 off, 1 on
std::atomic<int>& diagnostics_choice() noexcept {
    static std::atomic<int> v{-1};
    return v;
}
std::mutex& runtime_assembly_mutex() {
    static std::mutex m;
    return m;
}
std::string& runtime_assembly_override() {
    static std::string s;
    return s;
}

struct Clr {
    std::mutex mutex;
    bool tried = false;
    bool ok = false;
    std::string error;
    ClrStatus status;
    platform::Library fxr;
    LoadFn load = nullptr;
    PrepareGameFn prepare_game = nullptr;
    UnloadFn unload = nullptr;
    UnloadInStepsFn unload_in_steps = nullptr;
    AliveFn alive = nullptr;
    DependenciesFn dependencies = nullptr;
    LeaveFn leave = nullptr;
    ReenterFn reenter = nullptr;
    RegisterSchemasFn register_schemas = nullptr, prepare_schemas = nullptr;
    UnloadSchemasFn unload_schemas = nullptr;
    EditCheckFn edit_check = nullptr;
    EditSetupFn edit_setup = nullptr;
    EditUpdateFn edit_update = nullptr;
    EditStopFn edit_stop = nullptr;
    EditCheckFn tool_check = nullptr;
    ToolOpenFn tool_open = nullptr;
    ToolCloseFn tool_close = nullptr;
    ToolRunFn tool_run = nullptr;
    RunStartGateFn run_start_gate = nullptr;
    DiscardStartGateFn discard_start_gate = nullptr;
#if JAGE_CLR_HOSTING
    load_assembly_fn load_assembly = nullptr;
    get_function_pointer_fn get_function = nullptr;
    std::set<std::string> assemblies;  // loaded by clr_call
#endif
};
Clr& clr() {
    static Clr* c = new Clr();  // the runtime lives for the process
    return *c;
}
#if JAGE_CLR_HOSTING || !defined(_WIN32)
std::atomic<bool> g_started{false};  // read without the lock by an exit that skips the runtime's shutdown
#endif

#if JAGE_CLR_HOSTING
std::string first_line(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    const std::size_t nl = s.find('\n');
    return nl == std::string::npos ? s : s.substr(0, nl);
}

#if defined(_WIN32)
std::wstring native(std::string_view s) {
    std::wstring w;
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        char32_t cp = c;
        std::size_t n = 1;
        if (c >= 0xF0) { cp = c & 0x07u; n = 4; }
        else if (c >= 0xE0) { cp = c & 0x0Fu; n = 3; }
        else if (c >= 0xC0) { cp = c & 0x1Fu; n = 2; }
        for (std::size_t k = 1; k < n && i + k < s.size(); ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3Fu);
        i += n;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            w += static_cast<wchar_t>(0xD800 + (cp >> 10));
            w += static_cast<wchar_t>(0xDC00 + (cp & 0x3FF));
        } else {
            w += static_cast<wchar_t>(cp == U'/' ? U'\\' : cp);
        }
    }
    return w;
}
std::string narrow(const char_t* s) {
    std::string out;
    for (; s != nullptr && *s != 0; ++s) {
        char32_t cp = static_cast<char32_t>(*s);
        if (cp >= 0xD800 && cp < 0xDC00 && s[1] >= 0xDC00 && s[1] < 0xE000) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (static_cast<char32_t>(s[1]) - 0xDC00);
            ++s;
        }
        if (cp == U'\\') cp = U'/';
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else { out += static_cast<char>(0xF0 | (cp >> 18)); out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    }
    return out;
}
#else
std::string native(std::string_view s) { return std::string(s); }
std::string narrow(const char_t* s) { return s != nullptr ? std::string(s) : std::string(); }
#endif

void HOSTFXR_CALLTYPE error_writer(const char_t* message) { core::emit(core::Severity::Error, "clr", first_line(narrow(message))); }

bool start_locked(Clr& c, const GcProfile& gc, std::string& error) {
    JAGE_PROFILE_ZONE("clr-start", "scripting");
    std::string root = find_dotnet_root();
    // an engine without its part dotnet runs a game's C# on the SDK it compiles with
    if (Toolchain tc; !platform::is_directory(platform::join(root, "host/fxr")) && find_csharp(tc, error)) {
        if (!need_toolchain(tc, error)) return false;
        root = tc.dotnet_home;
    }
    error.clear();
    const std::string assembly = find_runtime_assembly();
    if (assembly.empty()) {
        error = "Jage.Runtime.dll not found (JAGE_RUNTIME_ASSEMBLY, <exe dir>/csharp, <exe dir>/../csharp/bin)";
        return false;
    }
    const std::string config = assembly.substr(0, assembly.size() - 4) + ".runtimeconfig.json";
    const auto root_n = native(root);
    // pick host/fxr/<newest>/<libhostfxr> directly on every platform so static nethost never enters our links
    std::string search_root = root;
    if (search_root.empty()) {
#if defined(_WIN32)
        std::string pf;
        if (platform::get_env("ProgramFiles", pf) && !pf.empty()) search_root = platform::join(pf, "dotnet");
#elif defined(__APPLE__)
        search_root = "/usr/local/share/dotnet";
#else
        search_root = "/usr/share/dotnet";
#endif
    }
    std::string fxr_path;
    const std::string fxr_lib = platform::shared_library_name("hostfxr");
    std::vector<platform::FileInfo> versions;
    if (!search_root.empty() && platform::list_directory(platform::join(search_root, "host/fxr"), versions)) {
        std::vector<std::uint32_t> best_parts;
        bool best_stable = false;
        for (const platform::FileInfo& v : versions) {
            if (!v.directory || v.name.empty() || v.name[0] < '0' || v.name[0] > '9') continue;
            const std::size_t dash = v.name.find('-');
            const std::string_view core = dash == std::string::npos ? std::string_view(v.name) : std::string_view(v.name).substr(0, dash);
            const bool stable = dash == std::string::npos;
            std::vector<std::uint32_t> parts;
            for (std::size_t at = 0; at <= core.size();) {
                const std::size_t dot = core.find('.', at);
                const std::string piece(core.substr(at, dot == std::string_view::npos ? core.size() - at : dot - at));
                parts.push_back(static_cast<std::uint32_t>(std::strtoul(piece.c_str(), nullptr, 10)));
                if (dot == std::string_view::npos) break;
                at = dot + 1;
            }
            const std::string candidate = platform::join(platform::join(search_root, "host/fxr/" + v.name), fxr_lib);
            const bool newer = parts > best_parts || (parts == best_parts && stable && !best_stable);
            if (newer && platform::exists(candidate)) {
                best_parts = std::move(parts);
                best_stable = stable;
                fxr_path = candidate;
            }
        }
    }
    if (fxr_path.empty()) {
        error = "no hostfxr under the .NET root '" + root + "' (JAGE_DOTNET_ROOT)";
        return false;
    }
    if (!c.fxr.open(fxr_path, error)) return false;
    auto set_writer = reinterpret_cast<hostfxr_set_error_writer_fn>(c.fxr.symbol("hostfxr_set_error_writer"));
    auto init = reinterpret_cast<hostfxr_initialize_for_runtime_config_fn>(c.fxr.symbol("hostfxr_initialize_for_runtime_config"));
    auto set_property = reinterpret_cast<hostfxr_set_runtime_property_value_fn>(c.fxr.symbol("hostfxr_set_runtime_property_value"));
    auto get_delegate = reinterpret_cast<hostfxr_get_runtime_delegate_fn>(c.fxr.symbol("hostfxr_get_runtime_delegate"));
    auto close = reinterpret_cast<hostfxr_close_fn>(c.fxr.symbol("hostfxr_close"));
    if (init == nullptr || set_property == nullptr || get_delegate == nullptr || close == nullptr) {
        error = "hostfxr at " + fxr_path + " lacks the hosting exports";
        return false;
    }
    if (set_writer != nullptr) set_writer(&error_writer);
    (void)apply_gc_environment(gc);
    const bool diagnostics = clr_diagnostics();
    if (!prepare_clr_diagnostics(error)) return false;
    if (diagnostics && diagnostics_choice() == 1)
        core::emit(core::Severity::Warning, "scripting", "--debug: the runtime's debugger and diagnostic port are open to every process of this user");
    const auto config_n = native(config);
    hostfxr_initialize_parameters ip{sizeof(hostfxr_initialize_parameters), nullptr, root.empty() ? nullptr : root_n.c_str()};
    hostfxr_handle h = nullptr;
    const std::int32_t rc = init(config_n.c_str(), &ip, &h);
    if (rc < 0 || h == nullptr) {
        error = "hostfxr_initialize_for_runtime_config failed (" + std::to_string(rc) + ") for " + config;
        return false;
    }
    for (const auto& [k, v] : gc_runtime_properties(gc)) (void)set_property(h, native(k).c_str(), native(v).c_str());
#if defined(__aarch64__) || defined(_M_ARM64)
    // the JIT's guard value of a swapped loop is wrong on arm64 (manual 22, "The JIT on arm64")
    (void)set_property(h, native("System.Runtime.TieredCompilation.QuickJitForLoops").c_str(), native("false").c_str());
#endif
    load_assembly_fn load_assembly = nullptr;
    get_function_pointer_fn get_function = nullptr;
    const std::int32_t r1 = get_delegate(h, hdt_load_assembly, reinterpret_cast<void**>(&load_assembly));
    const std::int32_t r2 = get_delegate(h, hdt_get_function_pointer, reinterpret_cast<void**>(&get_function));
    close(h);
    if (r1 != 0 || r2 != 0 || load_assembly == nullptr || get_function == nullptr) {
        error = "hostfxr refused the runtime delegates (" + std::to_string(r1) + ", " + std::to_string(r2) + ")";
        return false;
    }
    if (load_assembly(native(assembly).c_str(), nullptr, nullptr) != 0) {
        error = "the runtime could not load " + assembly;
        return false;
    }
    const auto other_build = [&assembly](std::string_view why) {
        char written[21] = "";
        if (platform::FileInfo info; platform::stat(assembly, info)) platform::format_utc(info.modified_ns, written);
        return assembly + ", written " + written + ", was made for another build than this " + std::string(core::engine_mark()) + " (" + std::string(why) + "): install the engine again as a whole, its C# part with it";
    };
    const auto type = native("Jage.Hosting.Host, Jage.Runtime");
    AttachFn attach = nullptr;
    const bool found = get_function(type.c_str(), native("Attach").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&attach)) == 0 &&
                       get_function(type.c_str(), native("Load").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&c.load)) == 0 &&
                       get_function(type.c_str(), native("PrepareGame").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&c.prepare_game)) == 0 &&
                       get_function(type.c_str(), native("Unload").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&c.unload)) == 0 &&
                       get_function(type.c_str(), native("UnloadInSteps").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&c.unload_in_steps)) == 0 &&
                       get_function(type.c_str(), native("Alive").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&c.alive)) == 0 &&
                       get_function(type.c_str(), native("Dependencies").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&c.dependencies)) == 0 &&
                       get_function(type.c_str(), native("Leave").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&c.leave)) == 0 &&
                       get_function(type.c_str(), native("Reenter").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&c.reenter)) == 0 &&
                       get_function(type.c_str(), native("RegisterSchemas").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&c.register_schemas)) == 0 &&
                       get_function(type.c_str(), native("PrepareSchemas").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&c.prepare_schemas)) == 0 &&
                       get_function(type.c_str(), native("UnloadSchemas").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&c.unload_schemas)) == 0 &&
                       get_function(type.c_str(), native("RunStartGate").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&c.run_start_gate)) == 0 &&
                       get_function(type.c_str(), native("DiscardStartGate").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&c.discard_start_gate)) == 0;
    const auto edit = native("Jage.Hosting.EditModeHost, Jage.Runtime");
    const auto edit_fn = [&](std::string_view name, auto& fn) { return get_function(edit.c_str(), native(name).c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&fn)) == 0 && fn != nullptr; };
    if (!edit_fn("Check", c.edit_check) || !edit_fn("Setup", c.edit_setup) || !edit_fn("Update", c.edit_update) || !edit_fn("Stop", c.edit_stop)) {
        error = other_build("it lacks entry points of Jage.Hosting.EditModeHost");
        return false;
    }
    const auto tool = native("Jage.Hosting.SceneToolHost, Jage.Runtime");
    const auto tool_fn = [&](std::string_view name, auto& fn) { return get_function(tool.c_str(), native(name).c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&fn)) == 0 && fn != nullptr; };
    if (!tool_fn("Check", c.tool_check) || !tool_fn("Open", c.tool_open) || !tool_fn("Close", c.tool_close) || !tool_fn("Compute", c.tool_run)) {
        error = other_build("it lacks entry points of Jage.Hosting.SceneToolHost");
        return false;
    }
    if (!found || attach == nullptr || c.load == nullptr || c.prepare_game == nullptr || c.unload == nullptr || c.unload_in_steps == nullptr || c.alive == nullptr || c.dependencies == nullptr || c.leave == nullptr || c.reenter == nullptr || c.register_schemas == nullptr || c.prepare_schemas == nullptr || c.unload_schemas == nullptr || c.run_start_gate == nullptr || c.discard_start_gate == nullptr) {
        error = other_build("it lacks entry points of Jage.Hosting.Host");
        return false;
    }
    if (managed_call(attach, &api()) == 0) {
        char why[512];
        std::int32_t length = 0;
        if (RefusalFn refusal = nullptr; get_function(type.c_str(), native("Refusal").c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&refusal)) == 0 && refusal != nullptr)
            length = managed_call(refusal, static_cast<char*>(why), static_cast<std::int32_t>(sizeof why));
        error = other_build(length > 0 ? std::string_view(why, static_cast<std::size_t>(length)) : std::string_view("their function tables differ"));
        return false;
    }
    c.load_assembly = load_assembly;
    c.get_function = get_function;
    c.status = ClrStatus{true, root, assembly, std::string(gc.name), diagnostics};
    core::emit(core::Severity::Info, "scripting", "CoreCLR started from " + fxr_path + " with GC profile " + std::string(gc.name) + (diagnostics ? ", diagnostics on" : ", diagnostics off"));
    return true;
}
#endif

}  // namespace

bool clr_available() noexcept { return JAGE_CLR_HOSTING != 0; }

void set_clr_diagnostics(bool on) noexcept { diagnostics_choice().store(on ? 1 : 0); }

bool clr_diagnostics_default(std::string_view profile) noexcept { return profile != "server" && profile != "host"; }

bool clr_diagnostics() noexcept {
    const int choice = diagnostics_choice();
    return choice >= 0 ? choice == 1 : clr_diagnostics_default(core::profile_name());
}

bool prepare_clr_diagnostics(std::string& error) {
    if (clr_diagnostics()) return true;
    std::string existing;
    if (platform::get_env("DOTNET_EnableDiagnostics", existing) && existing == "0") return true;
    if (jobs::started()) {
        error = "DOTNET_EnableDiagnostics=0 must be set before the job system starts, so the runtime would open its debugger and diagnostic port";
        return false;
    }
    if (!platform::set_env("DOTNET_EnableDiagnostics", "0")) {
        error = "could not set DOTNET_EnableDiagnostics=0, so the runtime would open its debugger and diagnostic port";
        return false;
    }
    return true;
}

void set_runtime_assembly(std::string_view path) {
    std::lock_guard lock(runtime_assembly_mutex());
    runtime_assembly_override().assign(path);
}

void clr_forget_runtime_files() noexcept {
#if !defined(_WIN32)
    if (!g_started.load(std::memory_order_acquire)) return;
    // the folder as the runtime reads it: TMPDIR, else /tmp
    std::string dir;
    if (!platform::get_env("TMPDIR", dir) || dir.empty()) dir = "/tmp/";
    if (dir.back() != '/') dir += '/';
    const std::string pid = std::to_string(platform::current_process_id());
    const std::string pipe = "clr-debug-pipe-" + pid + "-", diag = "dotnet-diagnostic-" + pid + "-";
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) return;
    // only names that carry this process's id whole: a socket name the address size cut short of it belongs to every runtime there
    for (const platform::FileInfo& e : entries)
        if (e.name.starts_with(pipe) || e.name.starts_with(diag)) (void)platform::remove_file(dir + e.name);
#endif
}

namespace {
std::string look_for_dotnet_root() {
    std::string v;
    if (platform::get_env("JAGE_DOTNET_ROOT", v) && !v.empty()) return v;
    const std::string exe = platform::executable_directory();
    if (platform::is_directory(platform::join(exe, "dotnet/host"))) return platform::join(exe, "dotnet");
    // an installed engine: the SDK beside bin/
    if (const std::string sdk = platform::normalize(platform::join(exe, "../dotnet")); platform::is_directory(platform::join(sdk, "host"))) return sdk;
    for (const char* f : {"jage-dotnet-root.txt", "../jage-dotnet-root.txt", "../../jage-dotnet-root.txt", "../../../jage-dotnet-root.txt"}) {
        std::string text;
        if (platform::read_text(platform::join(exe, f), text)) {
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
            if (!text.empty()) return text;
        }
    }
    if (platform::get_env("DOTNET_ROOT", v)) return v;
    return {};
}
}  // namespace

std::string find_dotnet_root() {
    if (!platform::confined()) return look_for_dotnet_root();
    const platform::EngineRootAccess look(platform::EngineRoot::Toolchain, platform::EveryFolder{});  // JAGE_DOTNET_ROOT is the starter's
    std::string root = look_for_dotnet_root();
    admit_dotnet_reads(root);
    return root;
}

std::string find_runtime_assembly() {
    {
        std::lock_guard lock(runtime_assembly_mutex());
        const std::string& p = runtime_assembly_override();
        if (!p.empty() && platform::exists(p)) return p;
    }
    std::string v;
    if (platform::get_env("JAGE_RUNTIME_ASSEMBLY", v) && platform::exists(v)) return v;
    const std::string exe = platform::executable_directory();
    for (const char* d : {"csharp", "../csharp/bin", "../../csharp/bin", "../../../csharp/bin"}) {
        const std::string p = platform::normalize(platform::join(platform::join(exe, d), "Jage.Runtime.dll"));
        if (platform::exists(p)) return p;
    }
    return {};
}

#if JAGE_CLR_HOSTING
namespace {
// LeakSanitizer (ASan outside Windows) and TSan report the uninstrumented runtime unless the process has the .NET sanitizer environment
bool dotnet_sanitizer_env_required() {
    bool sanitized = false;
#if defined(__has_feature)
#if (__has_feature(address_sanitizer) && !defined(_WIN32)) || __has_feature(thread_sanitizer)
    sanitized = true;
#endif
#endif
    std::string forced;
    return sanitized || (platform::get_env("JAGE_DOTNET_ENV_REQUIRED", forced) && forced == "1");
}
}  // namespace
#endif

bool clr_start(const GcProfile& gc, std::string& error) {
    Clr& c = clr();
    std::lock_guard lock(c.mutex);
    if (!c.tried) {
        c.tried = true;
#if JAGE_CLR_HOSTING
        std::string marker;
        if (dotnet_sanitizer_env_required() && !(platform::get_env("JAGE_DOTNET_SANITIZER_ENV", marker) && marker == "1")) {
            c.error = "this process hosts CoreCLR under a sanitizer without the .NET sanitizer environment (JAGE_DOTNET_SANITIZER_ENV=1 with LSan's and "
                      "TSan's suppressions): a ctest entry gets it from jage_dotnet_tests in cmake/JageSanitizers.cmake";
            core::emit(core::Severity::Error, "scripting", c.error);
            error = c.error;
            return false;
        }
        (void)platform::reset_inherited_signal_dispositions();  // before CoreCLR saves the actions it chains to
        c.ok = start_locked(c, gc, c.error);
        g_started.store(c.ok, std::memory_order_release);
#else
        (void)gc;
        c.error = "this build has no CoreCLR hosting (JAGE_CSHARP=OFF)";
#endif
    }
    if (!c.ok) error = c.error;
    return c.ok;
}

bool clr_call(std::string_view assembly, std::string_view type_name, std::string_view method, std::string_view argument, std::int32_t& result, std::string& error) {
#if JAGE_CLR_HOSTING
    using CallFn = std::int32_t (*)(const std::uint8_t*, std::int32_t);
    if (const platform::Confinement* held = platform::confinement(); held != nullptr && held->no_code) {  // the engine's own runners load the project's assemblies by the argument
        error = std::string(type_name) + " runs project code; this MCP server was started with --no-code";
        return false;
    }
    if (platform::detail::refused_library(assembly, error)) return false;
    Clr& c = clr();
    CallFn call = nullptr;
    {
        std::lock_guard lock(c.mutex);
        if (!c.ok || c.load_assembly == nullptr || c.get_function == nullptr) {
            error = "the CoreCLR runtime is not running";
            return false;
        }
        const std::string path(assembly);
        if (c.assemblies.insert(path).second && c.load_assembly(native(path).c_str(), nullptr, nullptr) != 0) {
            c.assemblies.erase(path);
            error = "the runtime could not load " + path;
            return false;
        }
        const auto type = native(type_name);
        const auto name = native(method);
        if (c.get_function(type.c_str(), name.c_str(), UNMANAGEDCALLERSONLY_METHOD, nullptr, nullptr, reinterpret_cast<void**>(&call)) != 0 || call == nullptr) {
            error = "no [UnmanagedCallersOnly] int " + std::string(type_name) + "." + std::string(method) + "(byte*, int)";
            return false;
        }
    }
    JAGE_PROFILE_ZONE("clr-call", "scripting");
    result = managed_call(call, reinterpret_cast<const std::uint8_t*>(argument.data()), static_cast<std::int32_t>(argument.size()));
    return true;
#else
    (void)assembly;
    (void)type_name;
    (void)method;
    (void)argument;
    (void)result;
    error = "this build has no CoreCLR hosting (JAGE_CSHARP=OFF)";
    return false;
#endif
}

ClrStatus clr_status() {
    Clr& c = clr();
    std::lock_guard lock(c.mutex);
    return c.status;
}

bool clr_load(std::string_view path, JageSim* sim, std::uint32_t flags, std::int32_t& handle, std::string& error) {
    if (platform::detail::refused_library(path, error)) return false;
    Clr& c = clr();
    if (!c.ok || c.load == nullptr) {
        error = "the CoreCLR runtime is not running";
        return false;
    }
    JAGE_PROFILE_ZONE("clr-load", "scripting");
    const std::int32_t rc = managed_call(c.load, reinterpret_cast<const std::uint8_t*>(path.data()), static_cast<std::int32_t>(path.size()), sim, flags);
    if (rc <= 0) {
        handle = rc < 0 ? -rc : 0;
        error = "the game assembly " + std::string(path) + " did not load (the console has the managed error)";
        return false;
    }
    handle = rc;
    return true;
}

bool clr_prepare_game(std::string_view path, std::int32_t step) {
    Clr& c = clr();
    if (!c.ok || c.prepare_game == nullptr) return false;
    JAGE_PROFILE_ZONE("clr-prepare-game", "scripting");
    return managed_call(c.prepare_game, reinterpret_cast<const std::uint8_t*>(path.data()), static_cast<std::int32_t>(path.size()), step) == 1;
}

constexpr std::int32_t kForgetPreparedGames = 3;  // Jage.Hosting.Host.PrepareStep.Forget
void clr_forget_prepared_games() {
    // attached is said after the table is filled, and without the lock a start holds
    if (managed_attached() && clr().prepare_game != nullptr) (void)managed_call(clr().prepare_game, static_cast<const std::uint8_t*>(nullptr), std::int32_t{0}, kForgetPreparedGames);
}

bool clr_unload(std::int32_t handle, bool& collected, std::string& error) {
    Clr& c = clr();
    collected = false;
    if (!c.ok || c.unload == nullptr) {
        error = "the CoreCLR runtime is not running";
        return false;
    }
    JAGE_PROFILE_ZONE("clr-unload", "scripting");
    const std::int32_t r = managed_call(c.unload, handle);
    if (r < 0) {
        error = "no managed context " + std::to_string(handle);
        return false;
    }
    collected = r == 1;
    return true;
}

std::int32_t clr_unload_in_steps(std::int32_t handle, bool schemas, ClrUnloadStep step) {
    Clr& c = clr();
    if (!c.ok || c.unload_in_steps == nullptr) return -1;
    JAGE_PROFILE_ZONE("clr-unload-step", "scripting");
    return managed_call(c.unload_in_steps, handle, schemas ? std::int32_t{1} : std::int32_t{0}, static_cast<std::int32_t>(step));
}

bool clr_leave(std::int32_t handle) {
    Clr& c = clr();
    return c.ok && c.leave != nullptr && managed_call(c.leave, handle) == 1;
}

bool clr_reenter(std::int32_t handle, JageSim* sim, std::uint32_t flags) {
    Clr& c = clr();
    return c.ok && c.reenter != nullptr && managed_call(c.reenter, handle, sim, flags) == 1;
}

std::int32_t clr_alive(std::int32_t handle) {
    Clr& c = clr();
    return c.ok && c.alive != nullptr ? managed_call(c.alive, handle) : -1;
}

std::int32_t clr_context_alive(std::int32_t handle) { return clr_alive(handle); }

void clr_dependencies(std::int32_t handle, std::vector<std::string>& out) {
    out.clear();
    Clr& c = clr();
    if (!c.ok || c.dependencies == nullptr) return;
    std::vector<std::uint8_t> text(1024);
    std::int32_t n = managed_call(c.dependencies, handle, text.data(), static_cast<std::int32_t>(text.size()));
    if (n > static_cast<std::int32_t>(text.size())) {
        text.resize(static_cast<std::size_t>(n));
        n = managed_call(c.dependencies, handle, text.data(), n);
    }
    if (n <= 0) return;
    const std::string_view all(reinterpret_cast<const char*>(text.data()), std::min(static_cast<std::size_t>(n), text.size()));
    for (std::size_t from = 0; from <= all.size();) {
        const std::size_t end = std::min(all.find('\n', from), all.size());
        if (end > from) out.emplace_back(all.substr(from, end - from));
        from = end + 1;
    }
}

namespace {
// Room for what the managed side says: a list of systems or a reason.
constexpr std::int32_t kEditText = 16 * 1024;
template <typename Fn, typename... A> std::int32_t edit_call(Fn fn, std::string& text, A... a) {
    text.clear();
    if (!clr().ok || fn == nullptr) { text = "the CoreCLR runtime is not running"; return -1; }
    std::string room(static_cast<std::size_t>(kEditText), '\0');
    std::int32_t written = 0;
    const std::int32_t r = managed_call(fn, a..., reinterpret_cast<std::uint8_t*>(room.data()), kEditText, &written);
    room.resize(static_cast<std::size_t>(std::clamp(written, 0, kEditText)));
    text = std::move(room);
    return r;
}
}  // namespace

bool clr_register_schemas(std::string_view path, std::int32_t& handle, std::string& error) {
    handle = 0;
    if (platform::detail::refused_library(path, error)) return false;
    JAGE_PROFILE_ZONE("clr-register-schemas", "scripting");
    std::string reason;
    const std::int32_t rc = edit_call(clr().register_schemas, reason, reinterpret_cast<const std::uint8_t*>(path.data()), static_cast<std::int32_t>(path.size()));
    if (rc < 0) {
        handle = rc == (-2147483647 - 1) || !clr().ok ? 0 : -rc;
        error = reason;
        return false;
    }
    handle = rc;
    return true;
}

bool clr_prepare_schemas(std::string_view path, std::string& error) {
    if (!path.empty() && platform::detail::refused_library(path, error)) return false;
    JAGE_PROFILE_ZONE("clr-prepare-schemas", "scripting");
    return edit_call(clr().prepare_schemas, error, reinterpret_cast<const std::uint8_t*>(path.data()), static_cast<std::int32_t>(path.size())) == 1;
}

bool clr_unload_schemas(std::int32_t handle, bool& collected, bool& runs, std::string& error) {
    Clr& c = clr();
    collected = runs = false;
    if (!c.ok || c.unload_schemas == nullptr) {
        error = "the CoreCLR runtime is not running";
        return false;
    }
    JAGE_PROFILE_ZONE("clr-unload-schemas", "scripting");
    const std::int32_t r = managed_call(c.unload_schemas, handle);
    if (r < 0) {
        error = "no managed schema context " + std::to_string(handle);
        return false;
    }
    collected = r == 1;
    runs = r == 2;
    return true;
}

std::int32_t clr_edit_check(std::string_view path, std::string& text) {
    return edit_call(clr().edit_check, text, reinterpret_cast<const std::uint8_t*>(path.data()), static_cast<std::int32_t>(path.size()));
}
std::int32_t clr_edit_setup(std::int32_t schemas, const JageApi* table, JageWorld* world, std::string& text) { return edit_call(clr().edit_setup, text, schemas, table, world); }
std::int32_t clr_edit_update(std::int32_t handle, std::int32_t index, const JageApi* table, JageWorld* world, const double* frame, const std::uint64_t* counts, std::string& text) {
    return edit_call(clr().edit_update, text, handle, index, table, world, frame, counts);
}
std::int32_t clr_edit_stop(std::int32_t handle, std::int32_t index, const JageApi* table, std::string& text) { return edit_call(clr().edit_stop, text, handle, index, table); }

std::int32_t clr_tool_check(std::string_view path, std::string& text) {
    return edit_call(clr().tool_check, text, reinterpret_cast<const std::uint8_t*>(path.data()), static_cast<std::int32_t>(path.size()));
}
std::int32_t clr_tool_open(std::int32_t schemas, std::string& text) { return edit_call(clr().tool_open, text, schemas); }
void clr_tool_close(std::int32_t schemas) { if (clr().ok && clr().tool_close != nullptr) managed_call(clr().tool_close, schemas); }
std::int32_t clr_tool_run(std::int32_t schemas, std::int32_t index, void* input, std::string& text) { return edit_call(clr().tool_run, text, schemas, index, input); }

bool clr_run_start_gate(std::string_view path, bool& ran, std::string& error) {
    ran = false;
    Clr& c = clr();
    if (!c.ok || c.run_start_gate == nullptr) {
        error = "the CoreCLR runtime is not running";
        return false;
    }
    JAGE_PROFILE_ZONE("clr-start-gate", "scripting");
    const std::int32_t rc = managed_call(c.run_start_gate, reinterpret_cast<const std::uint8_t*>(path.data()), static_cast<std::int32_t>(path.size()));
    if (rc == 2) return true;
    if (rc == 1) { ran = true; return true; }
    ran = true;
    error = "the start gate of " + std::string(path) + " failed (the console has the managed error)";
    return false;
}

void clr_discard_start_gate(std::string_view path) {
    Clr& c = clr();
    if (!c.ok || c.discard_start_gate == nullptr) return;
    managed_call(c.discard_start_gate, reinterpret_cast<const std::uint8_t*>(path.data()), static_cast<std::int32_t>(path.size()));
}

}  // namespace jage::scripting
