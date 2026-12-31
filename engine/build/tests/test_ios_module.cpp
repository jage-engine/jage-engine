// The iOS module against Xcode 27.2's answers kept as fixtures (standin- files are made in their shape): the checks, the C# rule, the devices of devicectl and Build & Run.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "exporters/ios/ios_internal.hpp"
#include "modules/host_checks.hpp"
#include "jage/build/build.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/ios.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/operations.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "xcrun_fixture.hpp"

namespace {

namespace b = jage::build;
namespace m = jage::build::modules;
namespace p = jage::platform;
using b::Finding;
using b::ToolAnswer;
using Severity = Finding::Severity;

std::string fixture(std::string_view name) {
    std::string text;
    JAGE_CHECK(p::read_text(p::join(JAGE_XCODE_FIXTURES, name), text));
    return text;
}

const Finding* find(const std::vector<Finding>& list, std::string_view id) {
    const auto it = std::find_if(list.begin(), list.end(), [&](const Finding& f) { return f.id == id; });
    return it == list.end() ? nullptr : &*it;
}

// Xcode's tools answering from the fixtures, a command line each; a line without an answer does not start.
struct Xcode {
    std::map<std::string, ToolAnswer> answers;
    Xcode() {
        answer("/usr/bin/xcode-select -p", 0, fixture("xcode-select-p.txt"));
        answer("/usr/bin/xcodebuild -version", 0, fixture("xcodebuild-version.txt"));
        answer("/usr/bin/xcodebuild -checkFirstLaunchStatus", 0, "");
        answer("/usr/bin/xcodebuild -showsdks -json", 0, fixture("showsdks.json"));
        answer("/usr/bin/security find-identity -v -p codesigning", 0, fixture("find-identity-none.txt"));
    }
    void answer(const std::string& line, int code, std::string out) { answers[line] = ToolAnswer{true, false, code, std::move(out), {}}; }
    m::AppleProbe probe() {
        m::AppleProbe a;
        a.mac_host = true;
        a.xcrun = "/no/such/xcrun";
        a.call = [this](std::string_view program, std::span<const std::string> args, int) {
            std::string line(program);
            for (const std::string& s : args) line += " " + s;
            const auto it = answers.find(line);
            return it == answers.end() ? ToolAnswer{} : it->second;
        };
        return a;
    }
};

const b::Device* device(const b::DeviceList& list, std::string_view name) {
    const auto it = std::find_if(list.devices.begin(), list.devices.end(), [&](const b::Device& d) { return d.name == name; });
    return it == list.devices.end() ? nullptr : &*it;
}

}  // namespace

JAGE_TEST(ios_module, each_check_reads_xcode_27_2s_own_answers_and_names_its_fix) {
    Xcode x;
    m::AppleProbe probe = x.probe();
    std::vector<Finding> out;
    m::check_ios(probe, {}, out);
    for (const char* id : {"xcode", "xcode-version", "first-launch", "ios-platform"}) JAGE_CHECK(find(out, id) != nullptr && find(out, id)->severity == Severity::Ok);
    JAGE_CHECK(find(out, "xcode")->detail == "/Applications/Xcode.app/Contents/Developer" && find(out, "xcode-version")->summary == "Xcode 27.2");
    JAGE_CHECK(find(out, "ios-platform")->summary == "iOS SDK 27.2");
    // no Metal toolchain here and no identity in the build host's answer: neither is run by JAGE, both name what to do
    const Finding* metal = find(out, "metal-toolchain");
    JAGE_CHECK(metal != nullptr && metal->severity == Severity::Error && !metal->runnable && metal->fix.ends_with("xcodebuild -downloadComponent MetalToolchain"));
    const Finding* identity = find(out, "signing-identity");
    JAGE_CHECK(identity != nullptr && identity->severity == Severity::Warning && identity->detail == "0 valid identities found" && !identity->runnable);
    JAGE_CHECK(find(out, "provisioning-profile") == nullptr);
    // a distribution identity does not count for a device build
    x.answer("/usr/bin/security find-identity -v -p codesigning", 0, fixture("standin-find-identity-two.txt"));
    out.clear();
    m::check_ios(probe, {}, out);
    JAGE_CHECK(find(out, "signing-identity")->severity == Severity::Ok && find(out, "signing-identity")->summary == "1 Apple Development identity");

    // with a project: the profile of its bundle id, read from Xcode's folder through security cms; an expired one does not count
    const jage::test::TempDir tmp("ios-module");
    const std::string project = tmp.child("project"), profiles = tmp.child("profiles"), file = p::join(profiles, "tideline.mobileprovision");
    JAGE_CHECK(p::create_directories(project) && p::create_directories(profiles) && p::write_text(file, "signed profile bytes"));
    JAGE_CHECK(p::write_text(p::join(project, "project.json"), R"({"name": "tideline", "settings": {"player": {"ios": {"bundle_id": "de.silentfuture.tideline"}}}})"));
    probe.profiles = profiles;
    x.answer("/usr/bin/security cms -D -i " + file, 0, fixture("standin-profile-expired.plist"));
    out.clear();
    m::check_ios(probe, project, out);
    const Finding* expired = find(out, "provisioning-profile");
    JAGE_CHECK(expired != nullptr && expired->severity == Severity::Warning && expired->summary.find("no provisioning profile signs de.silentfuture.tideline") == 0 &&
               expired->detail.find("tideline.mobileprovision: ") == 0);
    x.answer("/usr/bin/security cms -D -i " + file, 0, fixture("standin-profile-development.plist"));
    out.clear();
    m::check_ios(probe, project, out);
    const Finding* profile = find(out, "provisioning-profile");
    JAGE_CHECK(profile != nullptr && profile->severity == Severity::Ok && profile->summary == "the profile Tideline Development signs de.silentfuture.tideline");
    // the profile's text never reaches a finding: its name and path do
    for (const Finding& f : out) JAGE_CHECK(f.detail.find("DeveloperCertificates") == std::string::npos && f.detail.find("YWJj") == std::string::npos);
}

JAGE_TEST(ios_module, a_csharp_game_builds_for_ios_on_a_mac_and_is_refused_with_its_reason_elsewhere) {
    const b::Exporter* ios = b::find_exporter("ios");
    JAGE_CHECK(ios != nullptr && ios->csharp_refused("macos").empty());
    JAGE_CHECK(ios != nullptr && ios->csharp_refused("linux").find("run on macOS only: build it on a Mac with Xcode") != std::string::npos);
    JAGE_CHECK(ios != nullptr && ios->csharp_refused("windows") == ios->csharp_refused("linux"));
}

JAGE_TEST(ios_module, the_device_list_keeps_ios_hardware_and_names_what_keeps_each_from_a_build) {
    b::DeviceList list;
    std::string error;
    // a real iPad of Xcode 27.2 (identifiers replaced): Developer Mode in version 5's properties.state and in the deprecated member
    JAGE_CHECK(b::ios::parse_device_list(fixture("devicectl-ipad.json"), list, error) && list.devices.size() == 1);
    const b::Device* ipad = device(list, "Fixture iPad");
    JAGE_CHECK(ipad != nullptr && ipad->usable && ipad->id == "00008122-000000000000001E" && ipad->model == "iPad Air 13-inch (M3) (iPad15,5)" && ipad->os == "iOS 27.2.1" &&
               ipad->state == "connected" && ipad->detail == "transport localNetwork, pairing paired, developer mode enabled");
    JAGE_CHECK(b::ios::parse_device_list(fixture("standin-devicectl-devices.json"), list, error));
    // the watch and the simulator are left out, the rest in devicectl's order
    JAGE_CHECK(list.devices.size() == 7 && list.devices[0].name == "Test iPhone" && device(list, "Test Watch") == nullptr && device(list, "iPad Air 11-inch (M4)") == nullptr);
    const b::Device* phone = device(list, "Test iPhone");
    JAGE_CHECK(phone != nullptr && phone->usable && phone->id == "00008140-000A1B2C3D4E5F60" && phone->model == "iPhone 17 Pro (iPhone18,1)" && phone->os == "iOS 27.2" &&
               phone->state == "connected" && phone->detail == "transport wired, pairing paired, developer mode enabled");
    // a paired device with no tunnel open now takes a build: devicectl opens one for the install
    JAGE_CHECK(device(list, "Idle iPad") != nullptr && device(list, "Idle iPad")->usable && device(list, "Idle iPad")->state == "disconnected");
    const auto why = [&](std::string_view name) { const b::Device* d = device(list, name); return d == nullptr || d->usable ? std::string() : d->why; };
    JAGE_CHECK(why("Test iPad").find("does not trust this Mac yet: connect it with a cable, unlock it and tap Trust") == 3);
    // Developer Mode off in version 5 alone (no deprecated members), and in the deprecated member alone
    JAGE_CHECK(why("Locked iPhone").find("Developer Mode is off") == 0 && device(list, "Locked iPhone")->detail.find("developer mode disabled") != std::string::npos);
    JAGE_CHECK(why("Legacy iPhone").find("Developer Mode is off") == 0);
    JAGE_CHECK(why("Old iPhone") == "it runs iOS 17.5, older than the bundle's MinimumOSVersion 18.0");
    JAGE_CHECK(why("Away iPhone").find("it is not reachable now") == 0);
    // the choice among them: the usable iOS devices only, by UDID
    b::Device chosen;
    JAGE_CHECK(!b::choose_device("ios", list, "", chosen, error) && error.find("several devices are ready (Test iPhone (00008140-000A1B2C3D4E5F60), Idle iPad") == 0 &&
               error.find("Watch") == std::string::npos && error.ends_with("name one with --device <UDID>"));
    JAGE_CHECK(!b::choose_device("ios", list, "Locked iPhone", chosen, error) && error.find("takes no build: Developer Mode is off") != std::string::npos);
    // Xcode 27.2's own answer on the build host, a booted simulator alone, lists no device
    JAGE_CHECK(b::ios::parse_device_list(fixture("devicectl-simulator.json"), list, error) && list.devices.empty());
    JAGE_CHECK(!b::ios::parse_device_list("{\"info\": {}}", list, error) && error == "xcrun devicectl list devices wrote no device list");
    // the list is registered for ios beside android; the iOS exporter starts its own app, so ios registers no launcher; an empty list says how to connect one
    const b::DevicePlatformEntry* e = b::find_device_platform("ios");
    JAGE_CHECK(e != nullptr && e->list != nullptr && e->launch == nullptr && b::device_platform_names().find("ios") != std::string::npos);
    JAGE_CHECK(b::connect_steps("ios").find("tap Trust") != std::string::npos && b::connect_steps("ios").find("Developer Mode") != std::string::npos);
}

JAGE_TEST(ios_module, the_list_asks_devicectl_through_xcrun_for_stdout_within_its_limit_and_a_refused_device_stops_jage_build_before_the_build) {
    const jage::test::TempDir tmp("ios-devices");
    const xcrun_fixture::StandinXcrun xcrun(tmp, "standin-devicectl-devices.json");
    b::DeviceQuery q;
    b::DeviceList list;
    std::string error;
    const bool listed = b::list_devices("ios", q, list, error);
    if (b::host_platform() != "macos") {
        JAGE_CHECK(!listed && error == "iOS devices are listed by Xcode's devicectl, which runs on a Mac with Xcode");
        return;
    }
    JAGE_CHECK(listed && list.tool == "/usr/bin/xcrun devicectl" && list.devices.size() == 7);
    if (!listed) std::printf("    %s\n", error.c_str());
    // devicectl ends itself at the query's limit and writes the list on stdout: no file of device serials is left anywhere
    const std::vector<std::string> calls = xcrun.call_lines();
    JAGE_CHECK(calls.size() == 1 && calls[0].ends_with(" devicectl list devices --quiet --timeout 5 --json-output -"));
    // a device the list refuses is refused by jage build before anything is built, with the list's reason
    const std::string project = tmp.child("project"), out = tmp.child("out");
    JAGE_CHECK(jage::scene::Project::create(project, "DeviceFirst", error));
    const std::vector<std::string_view> args{"build", project, "--platform", "ios", "--out", out, "--launch", "--device", "Locked iPhone"};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r) && r.exit_code == 1 &&
               r.stdout_text.find("build failed: the device Locked iPhone (00008130-003D4E5F60718293) takes no build: Developer Mode is off") != std::string::npos);
    if (r.exit_code != 1) std::printf("    %s\n", r.stdout_text.c_str());
    JAGE_CHECK(!xcrun.called("device install") && !p::exists(out));
}

JAGE_TEST(ios_module, a_mac_without_xcode_is_told_to_install_it_and_no_xcrun_is_started) {
    if (b::host_platform() != "macos") return;  // xcrun, which opens a window that offers the tools, is a Mac's
    const jage::test::TempDir tmp("ios-no-xcode");
    const xcrun_fixture::StandinXcrun xcrun(tmp, "standin-devicectl-devices.json");
    JAGE_CHECK(p::remove_file(p::join(xcrun.developer, "usr/bin/devicectl")));
    b::DeviceList list;
    std::string error;
    JAGE_CHECK(!b::list_devices("ios", b::DeviceQuery{}, list, error) && error.ends_with(": install Xcode and open it once") && xcrun.call_lines().empty());
    if (!xcrun.call_lines().empty()) std::printf("    %s\n", error.c_str());
}

JAGE_TEST(ios_module, cancel_of_an_ios_build_and_run_operation_ends_its_devicectl_calls) {
    if (b::host_platform() != "macos") return;  // devicectl and its xcrun are a Mac's
    const jage::test::TempDir tmp("ios-cancel");
    const package_fixture::EnvVar home("JAGE_EXPORT_HOME", tmp.child("home"));
    const xcrun_fixture::StandinXcrun xcrun(tmp, "standin-devicectl-devices.json", "launch-hangs");
    p::Operations ops;
    std::string error;
    const std::vector<std::string> args{"build", tmp.child("project"), "--platform", "ios", "--out", tmp.child("out"), "--install", "--launch", "--device", "00008140-000A1B2C3D4E5F60"};
    const std::uint64_t id = ops.start(p::OperationDesc{"Build and run", p::ProgramClass::Engine, JAGE_STANDIN_IOS_BUILD, args, "build"}, error);
    JAGE_CHECK(id != 0);
    p::OperationState o;
    const jage::test::HangDeadline started;
    while (!xcrun.called("device process launch") && started.open()) (void)ops.wait(id, 100, o);
    // the pre-build list, the deploy's list, the install and the launch, which waits for the app
    const std::vector<std::uint32_t> calls = xcrun.pids();
    JAGE_CHECK(xcrun.called("device process launch") && calls.size() == 4 && p::process_alive(calls.back()));
    JAGE_CHECK(ops.cancel(id) && ops.wait(id, 10000, o) && o.stage == p::OperationState::Stage::Cancelled);
    const auto any_alive = [&] { return std::any_of(calls.begin(), calls.end(), [](std::uint32_t c) { return p::process_alive(c); }); };
    const jage::test::HangDeadline gone(10);
    while (any_alive() && gone.open()) p::sleep_ns(50'000'000);
    JAGE_CHECK(!any_alive());
}

JAGE_TEST(ios_module, a_launch_goes_to_the_device_chosen_before_the_build_or_to_none) {
    if (b::host_platform() != "macos") return;  // devicectl is a Mac's
    namespace i = jage::build::ios::detail;
    const jage::test::TempDir tmp("ios-carried");
    // the list now has the one iPad, which would be the free choice; the build chose a phone that is away since
    const xcrun_fixture::StandinXcrun xcrun(tmp, "devicectl-ipad.json");
    i::Deploy d;
    d.variant = b::ios::Variant::Device;
    d.app = tmp.child("Game.app");
    d.device = "00008140-000A1B2C3D4E5F60";
    d.device_name = "Test iPhone";
    i::DeployReport report;
    int code = 0;
    std::string error;
    JAGE_CHECK(!i::deploy(d, report, code, error) && error.find("the device Test iPhone (00008140-000A1B2C3D4E5F60), chosen before the build, is no longer connected") == 0);
    if (error.empty() || error.find("Test iPhone") == std::string::npos) std::printf("    %s\n", error.c_str());
    d.device.clear();
    JAGE_CHECK(!i::deploy(d, report, code, error) && error == "no device was chosen before the build" && !xcrun.called("device install"));
}

JAGE_TEST(ios_module, a_launch_writes_its_steps_and_the_apps_lines_through_the_builds_echo) {
    namespace i = jage::build::ios::detail;
    i::Deploy d;
    d.variant = b::ios::Variant::Catalyst;
    d.launch = true;
    d.executable = p::executable_path();
    d.arguments = {"doctor-tool", "answer"};
    d.launch_seconds = 60;
    std::vector<std::pair<std::string, bool>> lines;
    d.echo = [&lines](std::string_view line, bool app) { lines.emplace_back(std::string(line), app); };
    i::DeployReport report;
    int code = 0;
    std::string error;
    JAGE_CHECK(i::deploy(d, report, code, error) && code == 3 && report.launched);
    const auto has = [&](std::string_view line, bool app) { return std::find(lines.begin(), lines.end(), std::pair<std::string, bool>(std::string(line), app)) != lines.end(); };
    JAGE_CHECK(!lines.empty() && lines[0].first.starts_with("launching ") && !lines[0].second);
    JAGE_CHECK(has("said on stdout", true) && has("said on stderr", true));
}
