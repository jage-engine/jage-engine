// device.list and build.and-run against jage_standin_adb, and doctor.fix of a platform module as an operation (manual 14, "Build And Run").
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "package_fixture.hpp"
#include "jage/build/build.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/operations.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace b = jage::build;
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
using package_fixture::EnvVar;

JAGE_TEST(devices, device_list_reads_the_stand_in_and_build_and_run_stops_at_the_modules_error_with_its_fix) {
    const jage::test::TempDir tmp("editor-devices");
    const EnvVar home("JAGE_EXPORT_HOME", tmp.child("home")), android("ANDROID_HOME", ""), serial("ANDROID_SERIAL", ""), scenario("JAGE_STANDIN_ADB_SCENARIO", "devices"),
        transcript("JAGE_STANDIN_ADB_TRANSCRIPT", JAGE_ADB_TRANSCRIPT), calls("JAGE_STANDIN_ADB_CALLS", tmp.child("calls.txt"));
    const std::string sdk = tmp.child("sdk"), adb = p::join(sdk, b::host_platform() == "windows" ? "platform-tools/adb.exe" : "platform-tools/adb");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(JAGE_STANDIN_ADB, bytes) && p::create_directories(p::parent_path(adb)) && p::write_file(adb, bytes) && p::set_executable(adb));
    const std::string root = tmp.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "devices", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));

    const ed::CommandResult listed = s.run("device.list", j::Value(j::Object{{"sdk", j::Value(sdk)}}));
    JAGE_CHECK(listed.ok && listed.value.find("tool")->as_string() == adb && listed.value.find("devices")->as_array().size() == 7);
    if (!listed.ok) std::printf("    %s\n", listed.error.c_str());
    // the device a person names is asked, no other
    std::string adb_calls;
    JAGE_CHECK(p::read_text(tmp.child("calls.txt"), adb_calls) && adb_calls.find("-s ") == std::string::npos);
    const ed::CommandResult one = s.run("device.list", j::Value(j::Object{{"sdk", j::Value(sdk)}, {"device", j::Value("R5CX")}}));
    JAGE_CHECK(one.ok && one.value.find("devices")->as_array()[0].find("os")->as_string() == "Android API 35");
    JAGE_CHECK(p::read_text(tmp.child("calls.txt"), adb_calls) && adb_calls.find("-s R5CX") != std::string::npos && adb_calls.find("-s TB311") == std::string::npos);
    // a name that is not connected fails as jage engine devices --device does, and an empty one is refused before any call
    const ed::CommandResult away = s.run("device.list", j::Value(j::Object{{"sdk", j::Value(sdk)}, {"device", j::Value("NOPE")}}));
    JAGE_CHECK(!away.ok && away.error.find("--device NOPE is no connected device (Pixel 8a (R5CX, device), ") == 0);
    const ed::CommandResult unnamed = s.run("device.list", j::Value(j::Object{{"platform", j::Value("android")}, {"device", j::Value("")}}));
    JAGE_CHECK(!unnamed.ok && unnamed.error.find("device is empty: name a device") == 0);
    // without an adb the list names the module that brings one
    const ed::CommandResult none = s.run("device.list", j::Value(j::Object{}));
    JAGE_CHECK(!none.ok && none.error.find("jage engine module install android --part platform-tools") != std::string::npos);

    // no Android tools in this home: Build And Run stops before it saves or starts anything, with the finding and its fix
    const ed::CommandResult refused = s.run("build.and-run", j::Value(j::Object{{"platform", j::Value("android")}, {"device", j::Value("R5CX")}}));
    JAGE_CHECK(!refused.ok && refused.error.starts_with("the Android tools a build needs are missing: jage engine module install android installs them"));
    JAGE_CHECK(refused.value.find("finding") != nullptr && refused.value.find("finding")->find("severity")->as_string() == "error");
    JAGE_CHECK(s.build_and_run.is_null() && s.operations().list().empty());
    // a foreign desktop platform cannot run on this host
    const std::string foreign_desktop = b::host_platform() == "windows" ? "macos" : "windows";
    const ed::CommandResult foreign = s.run("build.and-run", j::Value(j::Object{{"platform", j::Value(foreign_desktop)}}));
    JAGE_CHECK(!foreign.ok && foreign.error.find("cannot run a ") != std::string::npos && foreign.error.find("build.run builds it") != std::string::npos);
    // a desktop platform refuses a device argument
    const ed::CommandResult desk_dev = s.run("build.and-run", j::Value(j::Object{{"platform", j::Value(b::host_platform())}, {"device", j::Value("R5CX")}}));
    JAGE_CHECK(!desk_dev.ok && desk_dev.error.find("takes no device") != std::string::npos);
    // build.and-run's own options are not exporter options
    const ed::CommandResult own = s.run("build.and-run", j::Value(j::Object{{"platform", j::Value("android")}, {"options", j::Value(j::Object{{"launch", j::Value("on")}})}}));
    JAGE_CHECK(!own.ok && own.error == "launch is build.and-run's own: device names the device");
}

JAGE_TEST(devices, doctor_fix_of_a_platform_modules_finding_runs_jage_engine_module_fix_as_an_operation_of_the_module_group) {
    const jage::test::TempDir tmp("editor-module-fix");
    const EnvVar home("JAGE_EXPORT_HOME", tmp.child("home")), android("ANDROID_HOME", "");
    const std::string root = tmp.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "fix", error));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.frame_loop = true;
    JAGE_CHECK(s.open_project(root, error));
    // in a window without wait the command answers at once with the operation, so the frame thread never waits for a download
    const ed::CommandResult started = s.run("doctor.fix", j::Value(j::Object{{"finding", j::Value("platform.android.tools")}}));
    JAGE_CHECK(started.ok && started.value.find("operation") != nullptr && s.operations().list().size() == 1);
    if (!started.ok) std::printf("    %s\n", started.error.c_str());
    if (s.operations().list().size() != 1) return;
    const jage::platform::OperationState o = s.operations().list().front();
    JAGE_CHECK(o.title == "Fix platform.android.tools");
    // no licence of this home is on record, so the fix the child runs refuses with its sentence, which the operation ends with
    const ed::CommandResult waited = s.run("operation.wait", j::Value(j::Object{{"id", j::Value(o.id)}, {"timeout", j::Value(120)}}));
    JAGE_CHECK(!waited.ok && waited.error.find("has no fix jage runs: jage engine module install android") != std::string::npos);
    if (waited.ok || waited.error.find("has no fix jage runs") == std::string::npos) std::printf("    %s\n", waited.error.c_str());
    s.shutdown();
}

JAGE_TEST(devices, desktop_build_and_run_starts_non_blocking_operation_without_install_or_device) {
    const jage::test::TempDir tmp("editor-desktop-build-and-run");
    const std::string root = tmp.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "deskrun", error));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.frame_loop = true;
    JAGE_CHECK(s.open_project(root, error));

    // Omitting platform defaults to the host desktop platform and starts an async build operation immediately.
    const ed::CommandResult started = s.run("build.and-run", j::Value(j::Object{{"out", j::Value(tmp.child("out"))}, {"storefront", j::Value("steam")}}));
    JAGE_CHECK(started.ok && started.value.find("operation") != nullptr && s.operations().list().size() == 1);
    if (!started.ok) std::printf("    %s\n", started.error.c_str());
    if (s.operations().list().size() == 1) {
        const jage::platform::OperationState o = s.operations().list().front();
        JAGE_CHECK(o.group == "build" && o.title.find("Build and run") != std::string::npos);
        JAGE_CHECK(s.build_and_run.find("storefront") != nullptr && s.build_and_run.find("storefront")->as_string() == "steam");
        JAGE_CHECK(s.build_and_run.find("platform") != nullptr && s.build_and_run.find("platform")->as_string() == b::host_platform());
        (void)s.run("operation.cancel", j::Value(j::Object{{"id", j::Value(o.id)}}));
    }
    s.shutdown();
}

JAGE_TEST(devices, desktop_build_and_run_cancel_stops_launched_executable_and_respects_switches) {
    const jage::test::TempDir tmp("editor-desktop-cancel");
    const std::string root = tmp.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "deskcancel", error));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = p::executable_path();
    s.frame_loop = true;
    JAGE_CHECK(s.open_project(root, error));

    // Boolean exporter switches validate true/false and skip --<switch> when false.
    const ed::CommandResult bad_ios = s.run("build.and-run", j::Value(j::Object{{"platform", j::Value("ios")}, {"options", j::Value(j::Object{{"simulator", j::Value("maybe")}})}}));
    JAGE_CHECK(!bad_ios.ok && bad_ios.error == "simulator is a switch: true or false");
    j::Object run_args{{"out", j::Value(tmp.child("out"))}};
    if (b::host_platform() == "macos") {
        const ed::CommandResult bad_mac = s.run("build.and-run", j::Value(j::Object{{"platform", j::Value("macos")}, {"options", j::Value(j::Object{{"notarize", j::Value("maybe")}})}}));
        JAGE_CHECK(!bad_mac.ok && bad_mac.error == "notarize is a switch: true or false");
        run_args.emplace_back("options", j::Value(j::Object{{"notarize", j::Value("false")}}));
    }

    const std::string pid_file = tmp.child("child.pid");
    const std::string args_file = tmp.child("build.args");
    const EnvVar pid_env("JAGE_TEST_DESKTOP_LAUNCH_PID_FILE", pid_file);
    const EnvVar args_env("JAGE_TEST_BUILD_ARGS_FILE", args_file);

    const ed::CommandResult started = s.run("build.and-run", j::Value(std::move(run_args)));
    JAGE_CHECK(started.ok && started.value.find("operation") != nullptr);
    if (!started.ok) std::printf("    start: %s\n", started.error.c_str());
    const std::uint64_t op_id = started.ok && started.value.find("operation") != nullptr ? started.value.find("operation")->as_uint() : 0;

    std::string pid_text;
    for (int i = 0; i < 100; ++i) {
        if (p::read_text(pid_file, pid_text) && pid_text.find('\n') != std::string::npos) break;
        p::sleep_ns(50'000'000);
    }
    const std::uint32_t child_pid = pid_text.empty() ? 0u : static_cast<std::uint32_t>(std::strtoul(pid_text.c_str(), nullptr, 10));
    JAGE_CHECK(child_pid != 0u && p::process_alive(child_pid));

    std::string args_text;
    JAGE_CHECK(p::read_text(args_file, args_text) && args_text.find("--launch\n") != std::string::npos);
    if (b::host_platform() == "macos") JAGE_CHECK(args_text.find("--notarize\n") == std::string::npos);

    const ed::CommandResult cancelled = s.run("operation.cancel", j::Value(j::Object{{"id", j::Value(op_id)}}));
    JAGE_CHECK(cancelled.ok && cancelled.value.find("stage") != nullptr && cancelled.value.find("stage")->as_string() == "cancelled");

    bool alive = true;
    for (int i = 0; i < 40; ++i) {
        if (!p::process_alive(child_pid)) { alive = false; break; }
        p::sleep_ns(50'000'000);
    }
    JAGE_CHECK(!alive);
    s.shutdown();
}

// Bug: Linux names its missing linker native-compiler, so Build And Run refused a test build and the switch stayed off.
JAGE_TEST(devices, a_csharp_game_runs_as_a_test_build_where_no_linker_is_installed) {
    const std::string host = b::host_platform();
    if (host == "macos") return;  // a Mac without the linker has no shader compiler either and builds nothing
    const jage::test::TempDir tmp("editor-run-without-linker");
    const std::string root = tmp.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "nolinker", error) && p::create_directories(p::join(root, "source")) && p::write_text(p::join(root, "source/Game.cs"), "class Game {}\n"));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = p::executable_path();
    s.frame_loop = true;
    JAGE_CHECK(s.open_project(root, error));
    // each system's own place for the tool names a folder without it
    const EnvVar away(host == "windows" ? "ProgramFiles(x86)" : "PATH", tmp.child("nothing"));
    JAGE_CHECK(!b::native_linker_missing(host, root).empty());

    const auto run = [&](const char* name, j::Object a) {
        const std::string args_file = tmp.child(std::string(name) + ".args");
        const EnvVar pid_env("JAGE_TEST_DESKTOP_LAUNCH_PID_FILE", tmp.child(std::string(name) + ".pid")), args_env("JAGE_TEST_BUILD_ARGS_FILE", args_file);
        a.emplace_back("out", j::Value(tmp.child(name)));
        const ed::CommandResult r = s.run("build.and-run", j::Value(std::move(a)));
        if (!r.ok) return "refused: " + r.error;
        std::string args;
        for (int i = 0; i < 200 && args.find("--progress\n") == std::string::npos; ++i) {
            p::sleep_ns(50'000'000);
            (void)p::read_text(args_file, args);
        }
        (void)s.run("operation.cancel", j::Value(j::Object{{"id", *r.value.find("operation")}}));
        return args;
    };
    const auto expect = [](const std::string& said, std::string_view part) {
        JAGE_CHECK(said.find(part) != std::string::npos);
        if (said.find(part) == std::string::npos) std::printf("    %s\n", said.c_str());
    };
    // unasked first: a choice is kept for the platform
    expect(run("unasked", {}), "--development\n--coreclr\n");
    expect(run("chosen", {{"test_build", j::Value(true)}}), "--development\n--coreclr\n");
    expect(run("finished", {{"test_build", j::Value(false)}}), "a test build needs none (test_build)");
    s.shutdown();
}
