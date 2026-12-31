// The web module's C# host (manual 22, "C# in the browser"): the pack's runtime.c starts Mono interpreter-only, as dotnet.js would.
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scripting/web_csharp.hpp"

extern "C" {
typedef struct _MonoDomain MonoDomain;
typedef struct _MonoAssembly MonoAssembly;
typedef struct _MonoAssemblyName MonoAssemblyName;
typedef void (*MonoLogCallback)(const char* domain, const char* level, const char* message, int fatal, void* user);
MonoDomain* mono_wasm_load_runtime_common(int debug_level, MonoLogCallback log_callback, const char* interp_opts);
void mono_set_assemblies_path(const char* path);
int monovm_initialize(int property_count, const char** keys, const char** values);
MonoAssemblyName* mono_assembly_name_new(const char* name);
void mono_assembly_name_free(MonoAssemblyName* name);
MonoAssembly* mono_assembly_load(MonoAssemblyName* name, const char* basedir, int* status);
int __gxx_wasm_personality_v0(void* exception);

// the pack's archives come from an older Emscripten, whose catch blocks call the personality by this name
std::uintptr_t _Unwind_CallPersonality(void* exception) { return static_cast<std::uintptr_t>(__gxx_wasm_personality_v0(exception)); }
}

namespace jage::scripting::web {
namespace {

std::mutex g_mutex;
bool g_started = false;
bool g_loaded = false;
std::atomic<double> g_start_ms{-1.0};

void log(const char* domain, const char* level, const char* message, int fatal, void*) {
    const std::string text = std::string(domain != nullptr ? domain : "mono") + ": " + (message != nullptr ? message : "");
    core::emit(fatal != 0 ? core::Severity::Error : (level != nullptr && level[0] == 'e') ? core::Severity::Error : core::Severity::Warning, "scripting", text);
}

}  // namespace

bool start_csharp(std::string_view assemblies_dir, std::string_view game_assembly, std::string& error) {
    const std::lock_guard lock(g_mutex);
    if (g_started) {
        if (!g_loaded) error = "the C# runtime started but the game assembly did not load";
        return g_loaded;
    }
    const std::string dir(assemblies_dir);
    if (!platform::exists(platform::join(dir, "System.Private.CoreLib.dll"))) {
        error = "no System.Private.CoreLib.dll in " + dir;
        return false;
    }
    const std::int64_t begin = platform::monotonic_ns();
    mono_set_assemblies_path(dir.c_str());
    // the runtime's properties as a .NET app's runtimeconfig gives them: no ICU in the module, so invariant globalization
    const char* keys[] = {"System.Globalization.Invariant", "System.Globalization.PredefinedCulturesOnly", "APP_CONTEXT_BASE_DIRECTORY"};
    const char* values[] = {"true", "false", dir.c_str()};
    if (monovm_initialize(3, keys, values) != 0) {
        error = "the C# runtime refused its properties";
        return false;
    }
    if (mono_wasm_load_runtime_common(0, &log, "") == nullptr) {
        error = "the C# runtime did not start";
        return false;
    }
    g_started = true;
    const std::string name(game_assembly);
    MonoAssemblyName* an = mono_assembly_name_new(name.c_str());
    int status = 0;
    MonoAssembly* game = an != nullptr ? mono_assembly_load(an, dir.c_str(), &status) : nullptr;
    if (an != nullptr) mono_assembly_name_free(an);
    if (game == nullptr) {
        error = "the game assembly " + name + " did not load from " + dir + " (status " + std::to_string(status) + ")";
        return false;
    }
    g_loaded = true;
    g_start_ms.store(static_cast<double>(platform::monotonic_ns() - begin) / 1e6);
    return true;
}

double start_milliseconds() noexcept { return g_start_ms.load(); }

}  // namespace jage::scripting::web
