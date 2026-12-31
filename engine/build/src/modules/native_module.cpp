// The Windows and Linux modules: the tools NativeAOT links a C# game with on its own system (manual 28, "Platform modules").
#include <string>
#include <utility>
#include <vector>

#include "modules/host_checks.hpp"
#include "jage/build/build.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::build::modules {

using Severity = Finding::Severity;

void check_windows(const NativeProbe& probe, std::string_view project, std::vector<Finding>& out) {
    if (!probe.own_host) return;
    const CsharpNeed need = csharp_need(project);
    if (need == CsharpNeed::None) { out.push_back(make("native-linker", Severity::Ok, "no linker needed: the project has no C#")); return; }
    const std::string fix(native_linker_fix("windows"));
    const std::string summary = "no Visual Studio C++ tools: NativeAOT links a C# game with Microsoft's linker";
    if (!platform::exists(probe.vswhere)) { out.push_back(make("native-linker", missing_severity(need), summary, "no " + probe.vswhere, fix)); return; }
    const std::vector<std::string> args{"-latest", "-prerelease", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath", "-utf8"};
    const ToolAnswer a = probe.call(probe.vswhere, args, 30);
    const std::string vs = first_line(a.output);
    if (!a.started || a.exit_code != 0 || vs.empty()) {
        out.push_back(make("native-linker", missing_severity(need), summary, "vswhere finds no installation with Microsoft.VisualStudio.Component.VC.Tools.x86.x64", fix));
        return;
    }
    const std::string vcvars = platform::join(vs, "VC/Auxiliary/Build/vcvarsall.bat");
    if (!platform::exists(vcvars)) { out.push_back(make("native-linker", missing_severity(need), summary, "no " + vcvars, fix)); return; }
    out.push_back(make("native-linker", Severity::Ok, "Visual Studio C++ tools", vs));
}

void check_linux(const NativeProbe& probe, std::string_view project, std::vector<Finding>& out) {
    if (!probe.own_host) return;
    const CsharpNeed need = csharp_need(project);
    if (need == CsharpNeed::None) { out.push_back(make("native-compiler", Severity::Ok, "no compiler needed: the project has no C#")); return; }
    const std::vector<std::string> args{"--version"};
    const ToolAnswer a = probe.call("clang", args, 10);
    if (a.started && a.exit_code == 0) { out.push_back(make("native-compiler", Severity::Ok, first_line(a.output))); return; }
    out.push_back(make("native-compiler", missing_severity(need), "no clang: NativeAOT compiles and links a C# game with it", a.started ? first_line(a.output) : "clang is not on PATH",
                       std::string(native_linker_fix("linux"))));
}

namespace {

NativeProbe native_probe(bool own_host) {
    NativeProbe p;
    p.call = &call_tool;
    p.own_host = own_host;
    if (std::string programs; platform::get_env("ProgramFiles(x86)", programs)) p.vswhere = platform::join(programs, "Microsoft Visual Studio/Installer/vswhere.exe");
    return p;
}

class WindowsModule final : public PlatformModule {
public:
    std::string_view platform() const override { return "windows"; }
    void check(std::string_view, std::string_view project, std::vector<Finding>& out) const override { check_windows(native_probe(host_platform() == "windows"), project, out); }
};

class LinuxModule final : public PlatformModule {
public:
    std::string_view platform() const override { return "linux"; }
    void check(std::string_view, std::string_view project, std::vector<Finding>& out) const override { check_linux(native_probe(host_platform() == "linux"), project, out); }
};

const WindowsModule kWindowsModule;
const LinuxModule kLinuxModule;

}  // namespace

JAGE_PLATFORM_MODULE("windows", kWindowsModule);
JAGE_PLATFORM_MODULE("linux", kLinuxModule);

}  // namespace jage::build::modules
