// The macOS and iOS modules: Xcode, its first launch, the iOS SDK, the Metal toolchain, the signing identity and the project's provisioning profile (manual 28, "Platform modules").
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "exporters/ios/ios_internal.hpp"
#include "json_members.hpp"
#include "modules/host_checks.hpp"
#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/ios.hpp"
#include "jage/build/metal_library.hpp"
#include "jage/build/start_set.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::build::modules {
namespace {

using Severity = Finding::Severity;
using core::json::Value;

constexpr std::string_view kDeviceSteps = "manual 28, \"A device for the first time\", steps 3 and 4";

void metal_finding(const AppleProbe& probe, std::string_view minimum_system, std::vector<Finding>& out, bool brought = false, std::string_view unread = {}, std::string_view start = {}) {
    MetalToolchain tc;
    std::string error;
    const auto with_start = [&](std::string detail) { return start.empty() ? detail : detail + "; " + std::string(start); };
    if (find_metal_toolchain(probe.xcrun, minimum_system, tc, error)) {
        out.push_back(make("metal-toolchain", Severity::Ok, "Metal toolchain: " + tc.identity, with_start(tc.metal)));
        return;
    }
    if (brought) {
        out.push_back(make("metal-toolchain", Severity::Warning, "no Metal toolchain: the engine brings the shaders of its own templates compiled, and a finished game with others needs it", with_start(error), tc.install));
        return;
    }
    // an engine whose set does not read says which file, since its libraries would have answered
    const std::string set = unread.empty() ? std::string() : ", and the Metal libraries the engine brings are not used (" + std::string(unread) + ")";
    out.push_back(make("metal-toolchain", Severity::Error, "no Metal toolchain: shaders ship as Metal libraries Xcode's toolchain compiles" + set, with_start(error), tc.install));
}

bool read_project(std::string_view project, std::string& name, Value& settings, std::string& error) {
    std::string text;
    const std::string file = platform::join(project, "project.json");
    if (!platform::read_text(file, text)) { error = "cannot read " + file; return false; }
    Value doc;
    core::json::ParseError perr;
    if (!core::json::parse(text, doc, perr) || doc.type() != core::json::Type::Object) { error = file + " is no JSON object"; return false; }
    name = detail::string_or_empty(doc, "name");
    if (const Value* s = doc.find("settings")) settings = *s;
    return true;
}

void profile_finding(const AppleProbe& probe, std::string_view project, std::vector<Finding>& out) {
    std::string name, error, bundle;
    Value settings;
    AppSettings app;
    if (!read_project(project, name, settings, error) || !read_app_settings(settings, name, app, error) || !ios::bundle_id("", app, bundle, error)) {
        out.push_back(make("provisioning-profile", Severity::Warning, "the project's bundle id does not read", error, "check player.bundle_identifier and player.ios.bundle_id in project.json"));
        return;
    }
    std::string folder = probe.profiles;
    if (std::string home; folder.empty() && platform::get_env("HOME", home)) folder = platform::join(home, "Library/Developer/Xcode/UserData/Provisioning Profiles");
    std::vector<platform::FileInfo> files;
    const platform::EngineRootAccess system(platform::EngineRoot::System, folder, false);
    (void)platform::list_directory(folder, files);
    char now[21];
    platform::format_utc(platform::wall_ns(), now);
    std::string why;
    for (const platform::FileInfo& f : files) {
        if (f.directory || !f.name.ends_with(".mobileprovision")) continue;
        const std::string path = platform::join(folder, f.name);
        const std::vector<std::string> args{"cms", "-D", "-i", ios::detail::safe_path(path)};
        const ToolAnswer a = probe.call("/usr/bin/security", args, 30);
        if (!a.started || a.exit_code != 0) continue;
        const std::size_t start = a.output.find("<?xml");
        ios::Profile p;
        std::string reason;
        if (!ios::read_profile(start == std::string::npos ? std::string_view(a.output) : std::string_view(a.output).substr(start), p, reason)) continue;
        if (ios::check_profile(p, bundle, "", now, reason)) {
            out.push_back(make("provisioning-profile", Severity::Ok, "the profile " + p.name + " signs " + bundle, path));
            return;
        }
        why = f.name + ": " + reason;
    }
    out.push_back(make("provisioning-profile", Severity::Warning, "no provisioning profile signs " + bundle + ": a device build is signed ad hoc, which a device does not install",
                       why.empty() ? "none in " + folder : why, std::string(kDeviceSteps)));
}

std::string sdk_version_of(const Value& sdk) {
    const Value* v = sdk.find("sdkVersion");
    return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string();
}

}  // namespace

AppleProbe apple_probe() {
    AppleProbe p;
    p.call = &call_tool;
    p.sdk_folders = true;
#if defined(__APPLE__)
    p.mac_host = true;
#endif
    return p;
}

void check_apple_linker(const AppleProbe& probe, std::string_view project, std::vector<Finding>& out) {
    const CsharpNeed need = csharp_need(project);
    if (need == CsharpNeed::None) { out.push_back(make("native-linker", Severity::Ok, "no linker needed: the project has no C#")); return; }
    // xcode-select, never xcrun or clang: without developer tools those two open a window that offers them
    const std::vector<std::string> print{"-p"};
    const ToolAnswer a = probe.call("/usr/bin/xcode-select", print, 10);
    const std::string developer = first_line(a.output);
    if (a.started && a.exit_code == 0 && platform::exists(developer)) { out.push_back(make("native-linker", Severity::Ok, "Apple's linker", developer)); return; }
    out.push_back(make("native-linker", missing_severity(need), "no Apple linker: NativeAOT links a finished game's C# with it", developer.empty() ? "xcode-select -p names no developer folder" : "no folder " + developer,
                       std::string(native_linker_fix("macos"))));
}

void check_macos(const AppleProbe& probe, std::string_view project, std::vector<Finding>& out) {
    if (!probe.mac_host) {
        out.push_back(make("host", Severity::Warning, "a macOS client's shaders are compiled by Xcode's Metal toolchain, which runs on a Mac", "this machine is " + host_platform(),
                           "build macOS clients on a Mac; a macOS server builds here"));
        return;
    }
    MetalSet brought;
    std::string unread;
    const bool reads = read_metal_set(metal_set_folder(), brought, &unread);
    StartSet start;
    metal_finding(probe, {}, out, reads, unread, read_start_set(shaders::shipped_directory(), start) ? start_set_line(start) : std::string());
    check_apple_linker(probe, project, out);
    if (platform::exists("/usr/bin/codesign")) out.push_back(make("codesign", Severity::Ok, "codesign signs the bundle", "/usr/bin/codesign"));
    else out.push_back(make("codesign", Severity::Error, "no /usr/bin/codesign to sign the bundle", {}, "xcode-select --install"));
}

void check_ios(const AppleProbe& probe, std::string_view project, std::vector<Finding>& out) {
    if (!probe.mac_host) {
        out.push_back(make("host", Severity::Error, "iOS builds need a Mac with Xcode", "this machine is " + host_platform(), "build iOS on a Mac with Xcode"));
        return;
    }
    const std::vector<std::string> select{"-p"};
    ToolAnswer a = probe.call("/usr/bin/xcode-select", select, 10);
    const std::string developer = first_line(a.output);
    if (!a.started || a.exit_code != 0 || developer.find(".app/Contents/Developer") == std::string::npos) {
        out.push_back(make("xcode", Severity::Error, "no Xcode is selected", a.started ? "xcode-select -p names " + (developer.empty() ? std::string("nothing") : developer) : "xcode-select did not start",
                           "install Xcode, then sudo xcode-select -s /Applications/Xcode.app"));
        return;
    }
    out.push_back(make("xcode", Severity::Ok, "Xcode is selected", developer));
    // the newest iPhoneOS SDK of the selected Xcode as its folder holds it: xcodebuild -showsdks reads the same SDKSettings.json, at a second's cost
    std::string on_disk;
    if (probe.sdk_folders) {
        const std::string sdks = platform::join(developer, "Platforms/iPhoneOS.platform/Developer/SDKs");
        std::vector<platform::FileInfo> entries;
        if (platform::list_directory(sdks, entries))
            for (const platform::FileInfo& e : entries) {
                std::string text;
                Value settings;
                core::json::ParseError perr;
                if (!e.name.ends_with(".sdk") || !platform::read_text(platform::join(platform::join(sdks, e.name), "SDKSettings.json"), text) || !core::json::parse(text, settings, perr)) continue;
                const std::string version = detail::string_or_empty(settings, "Version");
                if (!version.empty() && version_at_least(version, ios::kMinimumOs) && (on_disk.empty() || version_at_least(version, on_disk))) on_disk = version;
            }
    }
    // the four tool runs side by side, each on a thread of its own: an xcodebuild start waits on the disk, -showsdks alone takes a second under load
    struct Run {
        const AppleProbe* probe = nullptr;
        const char* program = nullptr;
        std::vector<std::string> args;
        int seconds = 0;
        ToolAnswer answer;
        platform::ThreadHandle thread;
    };
    Run runs[] = {{&probe, "/usr/bin/xcodebuild", {"-version"}, 30, {}, {}},
                  {&probe, "/usr/bin/xcodebuild", {"-checkFirstLaunchStatus"}, 30, {}, {}},
                  {&probe, on_disk.empty() ? "/usr/bin/xcodebuild" : nullptr, {"-showsdks", "-json"}, 60, {}, {}},
                  {&probe, "/usr/bin/security", {"find-identity", "-v", "-p", "codesigning"}, 30, {}, {}}};
    const auto run = [](void* arg) {
        auto* r = static_cast<Run*>(arg);
        if (r->program != nullptr) r->answer = r->probe->call(r->program, r->args, r->seconds);
    };
    for (Run& r : runs)
        if (r.program != nullptr && !platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, run, &r, r.thread)) run(&r);
    std::vector<Finding> metal;
    metal_finding(probe, ios::kMinimumOs, metal);
    for (Run& r : runs)
        if (r.thread.joinable) platform::join_thread(r.thread);
    a = runs[0].answer;
    const std::string said = first_line(a.output);
    const std::string number = said.starts_with("Xcode ") ? said.substr(6) : std::string();
    if (number.empty()) out.push_back(make("xcode-version", Severity::Warning, "xcodebuild -version names no Xcode", said, "open Xcode once and check its installation"));
    else if (!version_at_least(number, ios::kMinXcode))
        out.push_back(make("xcode-version", Severity::Warning, "Xcode " + number + " is older than " + std::string(ios::kMinXcode) + ", the oldest this engine was proven with", {}, "update Xcode"));
    else out.push_back(make("xcode-version", Severity::Ok, "Xcode " + number));
    a = runs[1].answer;
    if (a.started && a.exit_code == 0) out.push_back(make("first-launch", Severity::Ok, "Xcode's first launch is done"));
    else out.push_back(make("first-launch", Severity::Error, "Xcode's first launch and licence are not done", last_said(a), "open Xcode once, or run sudo xcodebuild -runFirstLaunch"));
    a = runs[2].answer;
    std::string best = on_disk;
    Value list;
    core::json::ParseError perr;
    if (a.started && a.exit_code == 0 && core::json::parse(a.output, list, perr) && list.type() == core::json::Type::Array)
        for (const Value& sdk : list.as_array())
            if (detail::string_or_empty(sdk, "platform") == "iphoneos" && version_at_least(sdk_version_of(sdk), ios::kMinimumOs) && (best.empty() || version_at_least(sdk_version_of(sdk), best))) best = sdk_version_of(sdk);
    if (!best.empty()) out.push_back(make("ios-platform", Severity::Ok, "iOS SDK " + best));
    else out.push_back(make("ios-platform", Severity::Error, "no iOS SDK " + std::string(ios::kMinimumOs) + " or newer in Xcode", last_said(a), "xcodebuild -downloadPlatform iOS"));
    for (Finding& f : metal) out.push_back(std::move(f));
    a = runs[3].answer;
    std::size_t count = 0;
    for (std::size_t at = a.output.find("\"Apple Development: "); at != std::string::npos; at = a.output.find("\"Apple Development: ", at + 1)) ++count;
    if (count > 0) out.push_back(make("signing-identity", Severity::Ok, std::to_string(count) + " Apple Development identit" + (count == 1 ? "y" : "ies")));
    else out.push_back(make("signing-identity", Severity::Warning, "no Apple Development identity: a device build is signed ad hoc, which a device does not install", last_said(a),
                            std::string(kDeviceSteps)));
    if (!project.empty()) profile_finding(probe, project, out);
}

namespace {

class AppleModule final : public PlatformModule {
public:
    explicit AppleModule(std::string_view name) : name_(name) {}
    std::string_view platform() const override { return name_; }
    void check(std::string_view, std::string_view project, std::vector<Finding>& out) const override {
        if (name_ == "ios") check_ios(apple_probe(), project, out);
        else check_macos(apple_probe(), project, out);
    }

private:
    std::string_view name_;
};

const AppleModule kMacosModule{"macos"};
const AppleModule kIosModule{"ios"};

}  // namespace

JAGE_PLATFORM_MODULE("macos", kMacosModule);
JAGE_PLATFORM_MODULE("ios", kIosModule);

}  // namespace jage::build::modules
