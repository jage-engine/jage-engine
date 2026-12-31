// The Android module: the SDK's build-tools and platform, the JDK and the NDK a C# game links with (manual 28, "Platform modules").
#include <string>
#include <utility>
#include <vector>

#include "json_members.hpp"
#include "modules/host_checks.hpp"
#include "jage/build/android.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_lookup.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/tool_home.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scripting/host.hpp"

namespace jage::build::modules {

using Severity = Finding::Severity;
using core::json::Value;

CsharpNeed csharp_need(std::string_view project) {
    if (project.empty()) return CsharpNeed::Likely;
    return scripting::project_has_code(project) ? CsharpNeed::Needed : CsharpNeed::None;
}

namespace {

// The parts of `ids` a fix of `finding` installs: the NDK for ndk, every other part for tools.
std::vector<std::string> fix_parts(const std::vector<std::string>& ids, std::string_view finding) {
    std::vector<std::string> out;
    for (const std::string& id : ids)
        if ((id == "ndk") == (finding == "ndk")) out.push_back(id);
    return out;
}

// The install a runnable finding's fix runs, as the command a person types.
std::string install_line(const std::vector<std::string>& parts) {
    std::string line = "jage engine module install android";
    for (const std::string& id : parts) line += " --part " + id;
    return line;
}

}  // namespace

void check_android(const AndroidProbe& probe, std::string_view project, std::vector<Finding>& out) {
    android::Tools tools;
    std::string missing;
    if (android::find_tools(probe.sdk, probe.jdk, probe.tool_home, tools, missing)) {
        out.push_back(make("tools", Severity::Ok, "Android SDK build-tools " + std::string(android::kBuildTools) + ", platform " + std::string(android::kPlatform) + " and a JDK",
                           tools.sdk + " (" + tools.sdk_source + "), " + tools.jdk + " (" + tools.jdk_source + ")"));
    } else if (const std::vector<std::string> parts = fix_parts(probe.without_asking, "tools"); !parts.empty()) {
        // the licence was accepted before: the fix installs the parts without asking again
        out.push_back(make("tools", Severity::Error, "the Android tools a build needs are missing; the module installs them with the licence accepted before", missing, install_line(parts), true));
    } else {
        out.push_back(make("tools", Severity::Error, "the Android tools a build needs are missing", missing,
                           "jage engine module install android installs them; or install the Android SDK build-tools " + std::string(android::kBuildTools) + ", the platform " +
                               std::string(android::kPlatform) + " and a JDK 17 or newer, then set ANDROID_HOME and JAVA_HOME (manual 28, \"Android\")"));
    }
    const CsharpNeed need = csharp_need(project);
    if (need == CsharpNeed::None) { out.push_back(make("ndk", Severity::Ok, "no NDK needed: the project has no C#")); return; }
    if (probe.ndk_version.empty()) return;
    android::Ndk ndk;
    std::string error;
    if (android::find_ndk(probe.sdk, probe.ndk_version, probe.tool_home, ndk, error)) out.push_back(make("ndk", Severity::Ok, "Android NDK " + ndk.version, ndk.root + " (" + ndk.source + ")"));
    else if (probe.ndk_version == android::kNdk && !fix_parts(probe.without_asking, "ndk").empty())
        out.push_back(make("ndk", missing_severity(need), "no Android NDK " + probe.ndk_version + " to link a C# game; the module installs it with the licence accepted before", error,
                           install_line({"ndk"}), true));
    else
        out.push_back(make("ndk", missing_severity(need), "no Android NDK " + probe.ndk_version + " to link a C# game", error,
                           (probe.ndk_version == android::kNdk ? std::string("jage engine module install android installs it; or install ") : std::string("install ")) +
                               "the Android NDK " + probe.ndk_version + " into <the SDK>/ndk/" + probe.ndk_version + ", or set ANDROID_NDK_ROOT to it (manual 22, \"Android\")"));
}

namespace {

// The NDK the engine's Android runtime was built with: its runtime.json's aot.ndk_version, from the engine's own runtime or the installed package.
std::string runtime_ndk_version(std::string_view home) {
    std::string dir, error;
    if (!find_runtime(engine_root_directory(), "android", {}, "arm64-v8a", dir, error)) {
        InstalledExport x;
        bool found = false;
        for (const char* name : {"android-arm64-v8a", "android"})
            if (installed_runtime(home, name, x, found, error) && found) { dir = x.runtime; break; }
    }
    std::string text;
    Value rt;
    core::json::ParseError perr;
    if (dir.empty() || !platform::read_text(platform::join(dir, "runtime.json"), text) || !core::json::parse(text, rt, perr)) return {};
    const Value* aot = rt.find("aot");
    return aot != nullptr ? detail::string_or_empty(*aot, "ndk_version") : std::string();
}

class AndroidModule final : public PlatformModule {
public:
    std::string_view platform() const override { return "android"; }
    std::span<const ToolPart> parts() const override { return android::tool_parts(); }
    std::string_view licence_source() const override { return android::kRepositoryManifest; }
    std::span<const ToolLicence> licences() const override { return android::tool_licences(); }
    // the variables alone, no option and no tool home: what a machine with its own SDK offers
    bool environment_ready(bool csharp, std::string& where) const override {
        android::Tools tools;
        std::string missing;
        if (!android::find_tools({}, {}, {}, tools, missing)) return false;
        where = tools.sdk + ", " + tools.jdk;
        if (!csharp) return true;
        android::Ndk ndk;
        if (!android::find_ndk({}, android::kNdk, {}, ndk, missing)) return false;
        where += ", " + ndk.root;
        return true;
    }
    void check(std::string_view home, std::string_view project, std::vector<Finding>& out) const override {
        AndroidProbe p;
        p.ndk_version = runtime_ndk_version(home);
        p.tool_home = tool_home(home);
        ModuleTable table;
        std::string error;
        if (module_table(*this, table, error)) p.without_asking = parts_without_asking(table, home, csharp_need(project) != CsharpNeed::None);
        check_android(p, project, out);
    }
    // tools and ndk: the parts the build lacks, installed as jage engine module install would without an acceptance, the record's standing
    bool fix(const ModuleFix& with, std::string_view finding, std::string& done, std::string& error) const override {
        if (finding != "tools" && finding != "ndk") return PlatformModule::fix(with, finding, done, error);
        ModuleTable table;
        if (!module_table(*this, table, error)) { error = "the android module's pins do not read: " + error; return false; }
        ModuleInstallOptions o;
        o.home = std::string(with.home);
        o.parts = fix_parts(parts_without_asking(table, with.home, csharp_need(with.project) != CsharpNeed::None), finding);
        o.archives = std::string(with.archives);
        o.progress = with.progress;
        if (o.parts.empty()) { error = "no part of the android module for " + std::string(finding) + " installs without the licence accepted: jage engine module licence android"; return false; }
        std::vector<ModulePartReport> parts;
        if (!install_module(table, o, parts, error)) return false;
        for (const ModulePartReport& r : parts) done += (done.empty() ? "" : ", ") + r.id + " " + r.version + " " + r.state;
        done = "the android module's " + done;
        return true;
    }
};

const AndroidModule kAndroidModule;

}  // namespace

JAGE_PLATFORM_MODULE("android", kAndroidModule);

}  // namespace jage::build::modules
