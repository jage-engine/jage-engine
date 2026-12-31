// The engine's C# toolchain found from the running binary: an install and a build tree have the same shape (manual 22, "Toolchain").
#include <array>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "clr.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scripting/host.hpp"

#if !defined(JAGE_DOTNET_SDK_VERSION_TEXT)
#define JAGE_DOTNET_SDK_VERSION_TEXT ""
#define JAGE_DOTNET_RUNTIME_VERSION_TEXT ""
#define JAGE_DOTNET_RID_TEXT ""
#endif

namespace jage::scripting {
namespace {

// bin/ of an install and cli/ of a build tree sit one level below the root; the test binaries of a build tree up to four
std::string engine_root() {
    const std::string exe = platform::executable_directory();
    for (const char* up : {"..", "../..", "../../..", "../../../.."}) {
        const std::string n = platform::normalize(platform::join(exe, up));
        if (platform::exists(platform::join(n, "csharp/bin/Jage.Game.targets"))) return n;
    }
    return {};
}

// "10.0.401" as three numbers; false for a preview or anything else
bool read_version(std::string_view text, std::array<std::uint32_t, 3>& out) {
    const char *at = text.data(), *end = text.data() + text.size();
    for (std::size_t i = 0; i < out.size(); ++i) {
        const auto r = std::from_chars(at, end, out[i]);
        if (r.ec != std::errc() || (i + 1 < out.size() ? r.ptr == end || *r.ptr != '.' : r.ptr != end)) return false;
        at = r.ptr + (i + 1 < out.size() ? 1 : 0);
    }
    return true;
}

// the newest version folder of `folder` that `fits`
template <class Fits>
bool newest_version(const std::string& folder, const Fits& fits, std::string& name, std::array<std::uint32_t, 3>& version) {
    std::vector<platform::FileInfo> entries;
    bool any = false;
    if (!platform::list_directory(folder, entries)) return false;
    for (const platform::FileInfo& e : entries) {
        std::array<std::uint32_t, 3> v{};
        if (!e.directory || !read_version(e.name, v) || !fits(v) || (any && v <= version)) continue;
        any = true;
        version = v;
        name = e.name;
    }
    return any;
}

// where a .NET installer, a package manager and a user put it
std::vector<std::string> machine_roots() {
    std::vector<std::string> out;
    std::string v;
    if (platform::get_env("DOTNET_ROOT", v) && !v.empty()) out.push_back(platform::normalize(v));
#if defined(_WIN32)
    if (platform::get_env("ProgramFiles", v) && !v.empty()) out.push_back(platform::join(platform::normalize(v), "dotnet"));
    if (platform::get_env("LOCALAPPDATA", v) && !v.empty()) out.push_back(platform::join(platform::normalize(v), "Microsoft/dotnet"));
#else
    for (const char* folder : {"/usr/local/share/dotnet", "/usr/share/dotnet", "/usr/lib/dotnet", "/usr/lib64/dotnet"}) out.emplace_back(folder);
    if (platform::get_env("HOME", v) && !v.empty()) out.push_back(platform::join(platform::normalize(v), ".dotnet"));
#endif
    return out;
}

std::string dotnet_program(const std::string& home) {
#if defined(_WIN32)
    return platform::join(home, "dotnet.exe");
#else
    return platform::join(home, "dotnet");
#endif
}

// the third line of an SDK's .version names its system and processor, osx-arm64; the editor loads its hostfxr, which another processor's refuses
bool same_processor(const std::string& sdk) {
    std::string text;
    if (!platform::read_text(platform::join(sdk, ".version"), text)) return false;
    std::string_view rest = text, line;
    for (int i = 0; i < 3; ++i) {
        const std::size_t end = std::min(rest.find('\n'), rest.size());
        line = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
    }
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
    const std::string_view own = JAGE_DOTNET_RID_TEXT;
    return line.substr(line.rfind('-') + 1) == own.substr(own.rfind('-') + 1);
}

// JAGE_DOTNET_ROOT: the folder a person names is the one to use
bool names_dotnet() {
    std::string named;
    return platform::get_env("JAGE_DOTNET_ROOT", named) && !named.empty();
}

}  // namespace

bool built_with_csharp() noexcept { return !std::string_view(JAGE_DOTNET_SDK_VERSION_TEXT).empty(); }

void admit_dotnet_reads(const std::string& root) {
    if (!platform::confined() || root.empty() || !platform::is_absolute(root)) return;
    for (const char* part : {"host", "library-packs", "packs", "sdk", "sdk-manifests", "shared", "templates"}) platform::admit_engine_reads(platform::join(root, part));
    platform::admit_engine_reads(dotnet_program(root));
}

bool find_machine_sdk(std::span<const std::string> roots, std::string_view sdk, std::string_view runtime, MachineSdk& out) {
    std::array<std::uint32_t, 3> pin{}, run{}, best{};
    if (!read_version(sdk, pin) || !read_version(runtime, run)) return false;
    bool any = false;
    for (const std::string& root : roots) {
        std::string name, shared;
        std::array<std::uint32_t, 3> v{}, r{};
        // a feature band is the hundred of the third number
        if (!newest_version(platform::join(root, "sdk"), [&](const auto& x) { return x[0] == pin[0] && x[1] == pin[1] && x[2] / 100 == pin[2] / 100 && x[2] >= pin[2]; }, name, v)) continue;
        if (!newest_version(platform::join(root, "shared/Microsoft.NETCore.App"), [&](const auto& x) { return x[0] == run[0] && x[1] == run[1] && x[2] >= run[2]; }, shared, r)) continue;
        if (!same_processor(platform::join(root, "sdk/" + name))) continue;
        if (!platform::is_directory(platform::join(root, "packs/Microsoft.NETCore.App.Ref")) || !platform::exists(dotnet_program(root)) || (any && v <= best)) continue;
        any = true;
        best = v;
        out = MachineSdk{root, name, shared};
    }
    return any;
}

bool find_csharp(Toolchain& out, std::string& error) {
    out = Toolchain{};
    out.sdk_version = out.pinned_sdk = JAGE_DOTNET_SDK_VERSION_TEXT;
    out.runtime_version = JAGE_DOTNET_RUNTIME_VERSION_TEXT;
    out.rid = JAGE_DOTNET_RID_TEXT;
    if (!built_with_csharp()) { error = "this engine was built without C# (JAGE_CSHARP)"; return false; }
    out.root = engine_root();
    if (out.root.empty()) {
        error = "no C# SDK folder (csharp/bin with Jage.Game.targets) above " + platform::executable_directory() + ": an installed engine and a build tree both hold one";
        return false;
    }
    out.csharp = platform::join(out.root, "csharp/bin");
    out.nuget_config = platform::join(out.root, "csharp/NuGet.config");
    for (const char* file : {"Jage.Runtime.dll", "Jage.Analyzers.dll", "Directory.Build.props"})
        if (!platform::exists(platform::join(out.csharp, file))) { error = "the C# SDK folder " + out.csharp + " has no " + file; return false; }
    if (!platform::exists(out.nuget_config)) { error = "no NuGet.config at " + out.nuget_config; return false; }
    return true;
}

bool find_toolchain(Toolchain& out, std::string& error) {
    if (!find_csharp(out, error)) return false;
    out.dotnet_home = find_dotnet_root();
    if (out.dotnet_home.empty() || !platform::is_directory(platform::join(out.dotnet_home, "sdk/" + out.pinned_sdk))) {
        // an SDK this machine has saves the download
        MachineSdk machine;
        const std::vector<std::string> roots = machine_roots();
        const platform::EngineRootAccess look(platform::EngineRoot::Toolchain, platform::EveryFolder{});  // the starter's own .NET, at a place this file lists
        if (!names_dotnet() && find_machine_sdk(roots, out.pinned_sdk, out.runtime_version, machine)) {
            admit_dotnet_reads(machine.home);
            out.dotnet_home = machine.home;
            out.sdk_version = machine.version;
            out.machine_sdk = true;
        } else {
            error = "no .NET SDK " + out.pinned_sdk + (out.dotnet_home.empty() ? std::string() : " in " + out.dotnet_home) + ": this engine compiles C# with that version and expects it in " +
                    platform::join(out.root, "dotnet") + " (the engine's part dotnet: " + core::engine_part_repair("dotnet") + ") or in the folder JAGE_DOTNET_ROOT names, as sdk/" + out.pinned_sdk;
            return false;
        }
    }
    out.dotnet = dotnet_program(out.dotnet_home);
    if (!platform::exists(out.dotnet)) {
        error = "the .NET SDK at " + out.dotnet_home + " has no dotnet executable" + (out.dotnet_home == platform::join(out.root, "dotnet") ? ": " + core::engine_part_repair("dotnet") : std::string());
        return false;
    }
    return true;
}

bool need_toolchain(Toolchain& out, std::string& error) {
    if (!find_toolchain(out, error)) {
        std::string why;
        const bool came = built_with_csharp() && !out.root.empty() && !names_dotnet() && core::fetch_engine_part("dotnet", why);
        if (!came) {
            if (!why.empty()) error = std::move(why);
            return false;
        }
        if (!find_toolchain(out, error)) return false;
    }
    static std::atomic<bool> told{false};
    if (out.machine_sdk && !told.exchange(true)) core::emit(core::Severity::Info, "engine-part", "C# compiles with this machine's .NET SDK " + out.sdk_version + " in " + out.dotnet_home);
    return true;
}

std::span<const std::pair<const char*, const char*>> dotnet_environment() noexcept {
    // DOTNET_ADD_GLOBAL_TOOLS_TO_PATH: the CLI's first run in a new DOTNET_CLI_HOME adds its tools folder to the user's PATH
    static constexpr std::pair<const char*, const char*> kVariables[] = {
        {"DOTNET_CLI_TELEMETRY_OPTOUT", "1"},       {"DOTNET_NOLOGO", "1"},          {"DOTNET_GENERATE_ASPNET_CERTIFICATE", "0"},
        {"DOTNET_ADD_GLOBAL_TOOLS_TO_PATH", "0"},   {"DOTNET_SYSTEM_GLOBALIZATION_INVARIANT", "1"}, {"DOTNET_CLI_UI_LANGUAGE", "en"},
        {"MSBUILDDISABLENODEREUSE", "1"},           {"DOTNET_MULTILEVEL_LOOKUP", "0"},
    };
    return kVariables;
}

DotnetCallTemp::DotnetCallTemp() : dir_("dotnet") {}

void DotnetCallTemp::add_to(std::vector<std::pair<std::string, std::string>>& environment) const {
    for (const char* name : {"TMPDIR", "TEMP", "TMP"}) environment.emplace_back(name, dir_.path());
    environment.emplace_back("NUGET_SCRATCH", nuget_scratch_directory());
}

std::string nuget_scratch_directory() { return platform::join(platform::engine_cache_directory(), "nuget-scratch"); }

}  // namespace jage::scripting
