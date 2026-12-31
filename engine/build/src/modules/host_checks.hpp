#pragma once
// The checks of the in-tree platform modules, each with its tool calls passed in so a test gives stand-ins (manual 28, "Platform modules").
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/build/platform_module.hpp"

namespace jage::build::modules {

// What the Apple checks call: the tools, the xcrun that finds the Metal toolchain, the folder Xcode keeps provisioning profiles in.
struct AppleProbe {
    ToolCall call;
    std::string xcrun = "/usr/bin/xcrun";
    std::string profiles;  // empty: ~/Library/Developer/Xcode/UserData/Provisioning Profiles
    bool mac_host = false;
    bool sdk_folders = false;  // read the selected Xcode's iPhoneOS SDKs from its folder before asking xcodebuild -showsdks (apple_probe: true)
};
[[nodiscard]] AppleProbe apple_probe();
void check_macos(const AppleProbe& probe, std::string_view project, std::vector<Finding>& out);
// native-linker: Apple's linker, which NativeAOT links a C# game with, from an Xcode or the Command Line Tools.
void check_apple_linker(const AppleProbe& probe, std::string_view project, std::vector<Finding>& out);
void check_ios(const AppleProbe& probe, std::string_view project, std::vector<Finding>& out);

// `sdk` and `jdk` as jage build's --sdk and --jdk (empty: the module, then the environment); `ndk_version` the runtime's, empty: no runtime found;
// `tool_home` the module's (empty: none).
struct AndroidProbe {
    std::string sdk, jdk, ndk_version, tool_home;
    std::vector<std::string> without_asking;  // the parts a fix installs without asking again (parts_without_asking)
};
void check_android(const AndroidProbe& probe, std::string_view project, std::vector<Finding>& out);

// The C# link tools NativeAOT needs on the host that builds the platform: Visual Studio's C++ tools on Windows, clang on Linux.
struct NativeProbe {
    ToolCall call;
    std::string vswhere;  // Windows: the Visual Studio Installer's vswhere.exe
    bool own_host = false;
};
// What to install where NativeAOT finds no linker, for the doctor's findings and the build's error alike; empty for a host without a desktop module.
[[nodiscard]] std::string_view native_linker_fix(std::string_view host) noexcept;
void check_windows(const NativeProbe& probe, std::string_view project, std::vector<Finding>& out);
void check_linux(const NativeProbe& probe, std::string_view project, std::vector<Finding>& out);

inline Finding make(std::string id, Finding::Severity severity, std::string summary, std::string detail = {}, std::string fix = {}, bool runnable = false) {
    Finding f;
    f.id = std::move(id);
    f.severity = severity;
    f.summary = std::move(summary);
    f.detail = std::move(detail);
    f.fix = std::move(fix);
    f.runnable = runnable;
    return f;
}

inline std::string trimmed(std::string_view s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    while (!s.empty() && (s.front() == '\n' || s.front() == '\r' || s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    return std::string(s);
}

inline std::string first_line(std::string_view s) {
    const std::string t = trimmed(s);
    return t.substr(0, t.find('\n'));
}

// The last line a tool wrote: its error stream's, else its output's.
inline std::string last_said(const ToolAnswer& a) {
    const std::string t = trimmed(a.errors.empty() ? a.output : a.errors);
    return t.substr(t.rfind('\n') == std::string::npos ? 0 : t.rfind('\n') + 1);
}

// What a C# game asks of a platform's tools: needed with C# in the project, likely without a project, not at all for a project without C#.
enum class CsharpNeed : std::uint8_t { None, Likely, Needed };
[[nodiscard]] CsharpNeed csharp_need(std::string_view project);
inline Finding::Severity missing_severity(CsharpNeed need) { return need == CsharpNeed::Needed ? Finding::Severity::Error : Finding::Severity::Warning; }

// Whether `version` ("27.2", "27.2.1") is at least `minimum`, compared part by part as numbers.
[[nodiscard]] bool version_at_least(std::string_view version, std::string_view minimum) noexcept;

}  // namespace jage::build::modules
