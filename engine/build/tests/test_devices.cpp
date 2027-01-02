// Android devices and Build & Run against jage_standin_adb replaying tools/android/adb_transcript.json: the list's rules, the adb lookup, the call sequence (manual 28, "Devices and Build & Run").
#include <algorithm>
#include <cstdlib>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "package_fixture.hpp"
#include "jage/build/android.hpp"
#include "jage/build/build.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/build/run_tool.hpp"
#include "jage/core/json.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/operations.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace b = jage::build;
namespace a = jage::build::android;
namespace p = jage::platform;
namespace j = jage::core::json;
using package_fixture::EnvVar;

extern int (*deploy_child)(const char* adb, const char* apk);

namespace {

bool has(const std::string& text, std::string_view what) {
    if (text.find(what) != std::string::npos) return true;
    std::printf("    expected \"%.*s\" in: %s\n", static_cast<int>(what.size()), what.data(), text.c_str());
    return false;
}

// An SDK folder whose platform-tools/adb is the stand-in, the transcript and a calls file, with the scenario set and no SDK or tool home of this machine.
struct Adb {
    explicit Adb(const jage::test::TempDir& tmp, const std::string& scenario)
        : sdk(tmp.child("sdk")), calls(tmp.child("calls.txt")), env_scenario("JAGE_STANDIN_ADB_SCENARIO", scenario), env_transcript("JAGE_STANDIN_ADB_TRANSCRIPT", JAGE_ADB_TRANSCRIPT),
          env_calls("JAGE_STANDIN_ADB_CALLS", calls), env_home("JAGE_EXPORT_HOME", tmp.child("home")), env_android("ANDROID_HOME", ""), env_serial("ANDROID_SERIAL", "") {
        path = p::join(sdk, b::host_platform() == "windows" ? "platform-tools/adb.exe" : "platform-tools/adb");
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(JAGE_STANDIN_ADB, bytes) && p::create_directories(p::parent_path(path)) && p::write_file(path, bytes) && p::set_executable(path));
        JAGE_CHECK(p::write_text(calls, ""));
    }
    std::vector<std::string> call_lines() const {
        std::string text;
        std::vector<std::string> out;
        if (!p::read_text(calls, text)) return out;
        for (std::size_t at = 0; at < text.size();) {
            const std::size_t end = std::min(text.find('\n', at), text.size());
            out.push_back(text.substr(at, end - at));
            at = end + 1;
        }
        return out;
    }
    std::string sdk, calls, path;
    // the serials the calls since the last look named, each once
    std::vector<std::string> spoken_to() {
        std::vector<std::string> out;
        for (const std::string& c : call_lines()) {
            if (!c.starts_with("-s ")) continue;
            const std::string serial = c.substr(3, c.find(' ', 3) - 3);
            if (std::find(out.begin(), out.end(), serial) == out.end()) out.push_back(serial);
        }
        JAGE_CHECK(p::write_text(calls, ""));
        return out;
    }
    EnvVar env_scenario, env_transcript, env_calls, env_home, env_android, env_serial;
};

// The stand-in's server mode: each call starts adb's server as adb does unless it runs; the server ends with this guard.
struct Server {
    explicit Server(const jage::test::TempDir& tmp) : folder(tmp.child("server")), env("JAGE_STANDIN_ADB_SERVER", folder) { JAGE_CHECK(p::create_directories(folder)); }
    ~Server() {
        (void)p::write_text(p::join(folder, "stop"), "stop");
        const jage::test::HangDeadline wait(10);
        while (pid() != 0 && wait.open()) p::sleep_ns(50'000'000);
    }
    std::uint32_t pid() const {
        std::string text;
        if (!p::read_text(p::join(folder, "server.pid"), text) || !text.ends_with('\n')) return 0;
        const auto id = static_cast<std::uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
        return id != 0 && p::process_alive(id) ? id : 0;
    }
    std::vector<std::uint32_t> numbers(std::string_view file) const {
        std::string text;
        std::vector<std::uint32_t> out;
        if (p::read_text(p::join(folder, std::string(file)), text))
            for (std::size_t at = 0, nl = 0; (nl = text.find('\n', at)) != std::string::npos; at = nl + 1) out.push_back(static_cast<std::uint32_t>(std::strtoul(text.c_str() + at, nullptr, 10)));
        return out;
    }
    std::string folder;
    EnvVar env;
};

const b::Device* find(const b::DeviceList& list, std::string_view id) {
    const auto it = std::find_if(list.devices.begin(), list.devices.end(), [&](const b::Device& d) { return d.id == id; });
    return it == list.devices.end() ? nullptr : &*it;
}

b::DeviceList listed(const Adb& adb, const std::string& project = {}, const std::string& device = {}) {
    b::DeviceQuery q;
    q.device = device;
    q.sdk = adb.sdk;
    q.project = project;
    // the limits of a loaded night, not the production ones
    q.list_seconds = q.read_seconds = 60;
    b::DeviceList list;
    std::string error;
    JAGE_CHECK(b::list_devices("android", q, list, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    return list;
}

// the record, version keys and tool files of the module's platform-tools part, as an install writes them
void fabricate_platform_tools(const std::string& tools, const std::string& adb_bytes_from) {
    const b::ToolPart* part = a::tool_part("platform-tools");
    JAGE_CHECK(part != nullptr);
    if (part == nullptr) return;
    const std::string folder = b::tool_part_folder(tools, *part), root = b::tool_part_root(tools, *part, b::tool_host());
    JAGE_CHECK(p::create_directories(root));
    JAGE_CHECK(p::write_text(p::join(folder, std::string(b::kToolPartFile)),
                             j::write(j::Value(j::Object{{"format", j::Value(b::kToolPartFormat)}, {"version", j::Value(1)}, {"id", j::Value(part->id)}, {"part_version", j::Value(part->version)},
                                                         {"files", j::Value(1)}, {"bytes", j::Value(1)}}))));
    std::map<std::string, std::string> files;
    for (const b::ToolVersionKey& k : part->version_keys) files[std::string(k.file)] += std::string(k.key) + "=" + std::string(k.value) + "\n";
    for (const auto& [file, text] : files) JAGE_CHECK(p::write_text(p::join(root, file), text));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(adb_bytes_from, bytes));
    for (const std::string_view t : b::archive_for_host(*part, b::tool_host())->tools) JAGE_CHECK(p::write_file(p::join(root, std::string(t)), bytes) && p::set_executable(p::join(root, std::string(t))));
}

// the child of the Cancel case: deploy-child of main.cpp
int run_deploy_child(const char* adb, const char* apk) {
    a::Deploy d;
    d.adb = adb;
    d.serial = "R5CX";
    d.apk = apk;
    d.package = "com.jage.test";
    d.install = d.launch = true;
    a::DeployReport report;
    int code = 0;
    std::string error;
    return a::deploy(d, report, code, error) ? code : 1;
}
[[maybe_unused]] const bool deploy_child_set = (deploy_child = &run_deploy_child, true);

a::Deploy deploy_of(const Adb& adb, const std::string& apk, std::vector<std::string>* lines) {
    a::Deploy d;
    d.adb = adb.path;
    d.serial = "R5CX";
    d.apk = apk;
    d.package = "com.jage.test";
    d.install = d.launch = true;
    d.state_seconds = d.install_seconds = d.clear_seconds = d.start_seconds = 60;
    d.arguments = {"--platform-report", "a,b"};
    d.echo = [lines](std::string_view line, bool app) { if (lines != nullptr) lines->push_back(std::string(app ? "app: " : "step: ") + std::string(line)); };
    return d;
}

}  // namespace

JAGE_TEST(devices, every_adb_state_reads_with_its_sentence_and_the_api_and_abi_rules_decide_what_is_usable) {
    const jage::test::TempDir tmp("devices-states");
    Adb adb(tmp, "devices");
    b::DeviceList list = listed(adb);
    JAGE_CHECK(list.devices.size() == 7 && list.tool == adb.path);
    // a list that names no device tells what adb tells: the serial, the state and the model
    const b::Device* pixel = find(list, "R5CX");
    JAGE_CHECK(pixel != nullptr && !pixel->usable && !pixel->asked && pixel->ready && pixel->state == "device" && pixel->name == "Pixel 8a" && pixel->model == "Pixel_8a" && pixel->os.empty() && has(pixel->why, "it was not asked"));
    const std::vector<std::string> calls = adb.call_lines();
    JAGE_CHECK(calls.size() == 2 && calls[0] == "start-server" && calls[1] == "devices -l");
    const b::Device* locked = find(list, "LOCKED");
    JAGE_CHECK(locked != nullptr && !locked->usable && locked->state == "unauthorized" && locked->why == "unlock the device and allow USB debugging for this computer");
    const b::Device* gone = find(list, "GONE");
    JAGE_CHECK(gone != nullptr && gone->state == "offline" && gone->why == "reconnect the cable");
    const b::Device* perm = find(list, "PERM");
    JAGE_CHECK(perm != nullptr && perm->state == "no permissions" && has(perm->why, "are your udev rules wrong?"));
    // adb's serial of a device that reports none is three words
    const b::Device* nameless = find(list, "(no serial number)");
    JAGE_CHECK(nameless != nullptr && nameless->state == "unauthorized");
    // the JSON of jage engine devices and device.list
    const j::Value v = b::devices_json("android", list);
    JAGE_CHECK(v.find("tool")->as_string() == adb.path && v.find("devices")->as_array().size() == 7 && v.find("connect") == nullptr);
    // usable keeps its meaning in the contract: a device that was not asked is not called usable, and asked says why
    JAGE_CHECK(!v.find("devices")->as_array()[0].find("asked")->as_bool() && !v.find("devices")->as_array()[0].find("usable")->as_bool());
    // the named device answers for itself; its name is the read's stdout alone, without adb's server lines on its stderr
    list = listed(adb, {}, "R5CX");
    pixel = find(list, "R5CX");
    JAGE_CHECK(pixel != nullptr && pixel->usable && pixel->asked && pixel->name == "Pixel 8a" && pixel->os == "Android API 35" && has(pixel->detail, "ABIs arm64-v8a, armeabi-v7a, armeabi; device akita"));
    // a 32-bit tablet at the minimum API takes a project with the default ABIs, and none of arm64-v8a alone
    list = listed(adb, {}, "TB311");
    const b::Device* tablet = find(list, "TB311");
    JAGE_CHECK(tablet != nullptr && tablet->usable && tablet->os == "Android API " + std::to_string(a::kMinSdk));
    const std::string project = tmp.child("Arm64");
    JAGE_CHECK(p::create_directories(project) && p::write_text(p::join(project, "project.json"), R"({"name": "Arm64", "settings": {"player": {"android_abis": ["arm64-v8a"]}}})"));
    list = listed(adb, project, "TB311");
    tablet = find(list, "TB311");
    JAGE_CHECK(tablet != nullptr && !tablet->usable && has(tablet->why, "it runs armeabi-v7a, armeabi, and the project builds arm64-v8a"));
    // one API level below the engine's minimum, read from the constant
    list = listed(adb, {}, "OLD24");
    const b::Device* old = find(list, "OLD24");
    JAGE_CHECK(old != nullptr && old->name == "Old Phone");
    JAGE_CHECK(old != nullptr && !old->usable && has(old->why, "Android API " + std::to_string(a::kMinSdk - 1) + ", below this engine's minimum, API " + std::to_string(a::kMinSdk)));
    // only a device in the state device is asked
    (void)adb.spoken_to();
    (void)listed(adb, {}, "LOCKED");
    JAGE_CHECK(adb.spoken_to().empty());
    // the rule on its own: the minimum passes, one below does not
    std::string why;
    const std::vector<std::string> abis{"armeabi-v7a"}, defaults{"arm64-v8a", "armeabi-v7a"};
    JAGE_CHECK(a::device_takes(a::kMinSdk, abis, defaults, why) && !a::device_takes(a::kMinSdk - 1, abis, defaults, why));
}

JAGE_TEST(devices, the_command_speaks_to_the_named_device_alone_and_to_none_without_a_name) {
    const jage::test::TempDir tmp("devices-named");
    using Serials = std::vector<std::string>;
    std::string out;
    const auto run = [&out](std::vector<std::string_view> args) {
        p::ProcessResult r;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r));
        out = r.stdout_text;
        return r.exit_code;
    };
    {
        Adb adb(tmp, "devices");
        JAGE_CHECK(run({"engine", "devices", "--sdk", adb.sdk}) == 0 && adb.spoken_to().empty());
        JAGE_CHECK(has(out, "Pixel 8a (R5CX): device\n") && has(out, "--device <serial> asks one of them"));
        const EnvVar serial("ANDROID_SERIAL", "TB311");
        JAGE_CHECK(run({"engine", "devices", "--sdk", adb.sdk}) == 0 && adb.spoken_to() == Serials{"TB311"});
        JAGE_CHECK(has(out, "Lenovo TB311FU (TB311): device, Android API " + std::to_string(a::kMinSdk) + ", usable") && has(out, "Pixel 8a (R5CX): device\n"));
        // --device wins over the variable, by name as by serial, also where adb writes the name's hyphen as a space
        JAGE_CHECK(run({"engine", "devices", "--sdk", adb.sdk, "--device", "Pixel-8a"}) == 0 && adb.spoken_to() == Serials{"R5CX"});
        JAGE_CHECK(run({"engine", "devices", "--sdk", adb.sdk, "--device", "NOPE"}) == 1 && adb.spoken_to().empty() && has(out, "--device NOPE is no connected device"));
        // an empty name is a mistake of the caller, never a free choice
        JAGE_CHECK(run({"engine", "devices", "--sdk", adb.sdk, "--device", ""}) == 2 && adb.call_lines().empty() && has(out, "--device is empty"));
        const EnvVar away("ANDROID_SERIAL", "GONE-HOME");
        JAGE_CHECK(run({"engine", "devices", "--sdk", adb.sdk}) == 0 && adb.spoken_to().empty() && has(out, "ANDROID_SERIAL GONE-HOME is no connected device"));
    }
    // the launch's own choice, before anything is built
    Adb adb(tmp, "deploy-two");
    const std::string project = tmp.child("project"), folder = tmp.child("out");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project, "NamedDevice", error));
    JAGE_CHECK(run({"build", project, "--platform", "android", "--out", folder, "--sdk", adb.sdk, "--launch"}) == 1 && adb.spoken_to().empty());
    JAGE_CHECK(has(out, "several devices are connected (Pixel 8a (R5CX, device), A8150 (P4E, device)): name one with --device <serial>"));
    JAGE_CHECK(run({"build", project, "--platform", "android", "--out", folder, "--sdk", adb.sdk, "--launch", "--device", ""}) == 2 && adb.call_lines().empty() && has(out, "--device is empty"));
    JAGE_CHECK(run({"build", project, "--platform", "android", "--out", folder, "--sdk", adb.sdk, "--launch", "--device", "P4E"}) == 1 && adb.spoken_to() == Serials{"P4E"});
    JAGE_CHECK(has(out, "an Android build needs"));
    const EnvVar serial("ANDROID_SERIAL", "GONE-HOME");
    JAGE_CHECK(run({"build", project, "--platform", "android", "--out", folder, "--sdk", adb.sdk, "--launch"}) == 1 && adb.spoken_to().empty() && has(out, "ANDROID_SERIAL GONE-HOME is no connected device"));
}

JAGE_TEST(devices, the_adb_server_a_list_starts_outlives_the_call_and_the_next_list_finds_it) {
    const jage::test::TempDir tmp("devices-server");
    const Adb adb(tmp, "devices");
    const Server server(tmp);
    JAGE_CHECK(listed(adb).devices.size() == 7);
    const std::uint32_t pid = server.pid();
    JAGE_CHECK(pid != 0);
    JAGE_CHECK(listed(adb).devices.size() == 7);
    JAGE_CHECK(server.pid() == pid && server.numbers("starts").size() == 1);
}

// The Build panel lists while it is open, which nobody asked for: that list starts no server and ends none of another version.
JAGE_TEST(devices, a_list_nobody_asked_for_reads_a_running_server_of_its_version_and_starts_none) {
    const jage::test::TempDir tmp("devices-running");
    const Adb adb(tmp, "devices");
    p::TcpListener probe;
    JAGE_CHECK(p::net_init() && probe.listen("127.0.0.1", 0));
    const std::uint16_t free_port = probe.port();
    probe.close();
    const EnvVar port("ANDROID_ADB_SERVER_PORT", std::to_string(free_port)), socket("ADB_SERVER_SOCKET", ""), address("ANDROID_ADB_SERVER_ADDRESS", "");
    const auto quiet = [&] {
        b::DeviceQuery q;
        q.sdk = adb.sdk;
        q.list_seconds = q.read_seconds = 60;
        q.running_only = true;
        b::DeviceList list;
        std::string error;
        JAGE_CHECK(b::list_devices("android", q, list, error));
        return list;
    };
    {
        const Server server(tmp);
        JAGE_CHECK(quiet().idle && quiet().devices.empty() && server.pid() == 0 && adb.call_lines().empty());
        JAGE_CHECK(listed(adb).devices.size() == 7 && server.pid() != 0);
        const b::DeviceList list = quiet();
        JAGE_CHECK(!list.idle && list.devices.size() == 7 && server.numbers("starts").size() == 1);
    }
    // a server of version 40 answers: this adb would end it, so nothing is listed
    const std::size_t before = adb.call_lines().size();
    p::TcpListener older;
    JAGE_CHECK(older.listen("127.0.0.1", free_port));
    std::thread answer([&] {
        p::TcpStream client;
        std::uint8_t bytes[64];
        if (older.accept(client, 60'000) && client.recv_some(bytes) > 0) (void)client.send_all("OKAY00040028");
    });
    JAGE_CHECK(quiet().idle);
    answer.join();
    const std::vector<std::string> calls = adb.call_lines();
    JAGE_CHECK(calls.size() == before + 1 && calls.back() == "version");
}

JAGE_TEST(devices, the_adb_is_the_options_then_android_homes_then_the_modules_and_a_missing_one_names_the_module) {
    const jage::test::TempDir tmp("devices-adb");
    const Adb adb(tmp, "devices");
    const std::string tools = tmp.child("tools");
    a::Adb found;
    std::string error;
    JAGE_CHECK(!a::find_adb("", tools, found, error) && has(error, "jage engine module install android --part platform-tools"));
    fabricate_platform_tools(tools, adb.path);
    JAGE_CHECK(a::find_adb("", tools, found, error) && found.source == "module" && has(found.path, p::join(tools, "android-sdk/platform-tools")));
    JAGE_CHECK(a::find_adb(adb.sdk, tools, found, error) && found.source == "option" && found.path == adb.path);
    {
        // the SDK a person set comes before the module's part
        const EnvVar home("ANDROID_HOME", adb.sdk);
        JAGE_CHECK(a::find_adb("", tools, found, error) && found.source == "environment" && found.path == adb.path);
    }
    {
        // an SDK without platform-tools is said, with the module's adb there or not: no other adb takes its place unsaid
        const EnvVar home("ANDROID_HOME", tmp.child("bare-sdk"));
        JAGE_CHECK(!a::find_adb("", tools, found, error) && has(error, "ANDROID_HOME names an Android SDK without") && has(error, "--part platform-tools"));
    }
    // a module part that fails its quick check is named with its repair
    JAGE_CHECK(p::write_text(p::join(b::tool_part_root(tools, *a::tool_part("platform-tools"), b::tool_host()), "source.properties"), "Pkg.Revision=1.0.0\n"));
    JAGE_CHECK(!a::find_adb("", tools, found, error) && has(error, "JAGE's own platform-tools part does not verify") && has(error, "jage engine module verify android"));
    // a platform without a lister is refused with the ones there are
    b::DeviceList none;
    JAGE_CHECK(!b::list_devices("tvos", b::DeviceQuery{}, none, error) && has(error, "this program lists no tvos devices; it lists the devices of: android"));
}

// The tests' own guard: the machine's adb reaches the phones on somebody's desk, so any adb but the stand-in is refused before its first call.
JAGE_TEST(devices, a_test_starts_no_adb_and_no_devicectl_but_the_stand_ins) {
    const jage::test::TempDir tmp("devices-guard");
    const Adb adb(tmp, "devices");
    const std::string started = tmp.child("started"), sdk = tmp.child("other-sdk"), other = p::join(sdk, p::join("platform-tools", std::string(p::file_name(adb.path))));
    JAGE_CHECK(p::create_directories(p::parent_path(other)) && p::write_text(other, "#!/bin/sh\nset -eu\necho started > '" + started + "'\n") && p::set_executable(other));
    b::DeviceList list;
    std::string error;
    {
        const EnvVar home("ANDROID_HOME", sdk);
        JAGE_CHECK(!b::list_devices("android", b::DeviceQuery{}, list, error) && has(error, other + " was not started: JAGE_TEST_ADB allows "));
    }
    // a child process of a test is held to the same adb
    const std::vector<std::string_view> args{"engine", "devices", "--sdk", sdk};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r) && r.exit_code == 1 && has(r.stdout_text, "JAGE_TEST_ADB allows "));
    JAGE_CHECK(!p::exists(started) && adb.call_lines().empty());
    if (b::host_platform() != "macos") return;
    const EnvVar developer("DEVELOPER_DIR", "");
    JAGE_CHECK(!b::list_devices("ios", b::DeviceQuery{}, list, error) && has(error, "JAGE_TEST_XCRUN allows "));
}

JAGE_TEST(devices, a_device_list_past_its_limit_is_ended_and_named) {
    const jage::test::TempDir tmp("devices-slow");
    const Adb adb(tmp, "slow");
    b::DeviceQuery q;
    q.sdk = adb.sdk;
    q.list_seconds = 1;
    b::DeviceList list;
    std::string error;
    JAGE_CHECK(!b::list_devices("android", q, list, error) && has(error, "devices -l") && has(error, "did not end within 1 s"));
    // no device: the steps a person takes
    const Adb empty(tmp, "empty");
    list = listed(empty);
    JAGE_CHECK(list.devices.empty() && has(b::devices_json("android", list).find("connect")->as_string(), "tap Build number seven times"));
}

JAGE_TEST(android_deploy, build_and_run_installs_clears_starts_and_reads_the_exit_line_in_the_transcripts_order) {
    const jage::test::TempDir tmp("deploy-order");
    const Adb adb(tmp, "deploy");
    const std::string apk = tmp.child("Game.apk");
    JAGE_CHECK(p::write_text(apk, "PK"));
    std::vector<std::string> lines;
    a::DeployReport report;
    int code = 0;
    std::string error;
    JAGE_CHECK(a::deploy(deploy_of(adb, apk, &lines), report, code, error));
    JAGE_CHECK(code == 3 && report.installed && report.launched && report.exit_line);
    const std::vector<std::string> want{"start-server", "-s R5CX get-state", "-s R5CX install -r -t " + apk, "-s R5CX logcat -c",
                                        "-s R5CX shell 'am' 'start' '-S' '-W' '-n' 'com.jage.test/io.jage.shell.JageActivity' '--esa' 'jage.args' '--platform-report,a\\,b'",
                                        "-s R5CX logcat -v tag jage:V *:S"};
    JAGE_CHECK(adb.call_lines() == want);
    if (adb.call_lines() != want) for (const std::string& c : adb.call_lines()) std::printf("    call: %s\n", c.c_str());
    // the app's lines up to its exit line, none after it
    JAGE_CHECK(std::find(lines.begin(), lines.end(), "app: platform: jage_android_main returned 3") != lines.end());
    JAGE_CHECK(std::none_of(lines.begin(), lines.end(), [](const std::string& l) { return l.find("after the marker") != std::string::npos; }));
    // logcat's own "--------- beginning of main" is no line of the app
    JAGE_CHECK(std::none_of(lines.begin(), lines.end(), [](const std::string& l) { return l.starts_with("app: ---------"); }));
    JAGE_CHECK(std::find(lines.begin(), lines.end(), "step: installed " + apk + " as com.jage.test on R5CX") != lines.end());
}

JAGE_TEST(android_deploy, the_one_connected_device_is_chosen_and_two_are_refused_with_the_list) {
    const jage::test::TempDir tmp("deploy-choice");
    b::Device chosen;
    std::string error;
    const auto pick = [&](const Adb& adb, const std::string& device, const std::string& project = {}) {
        b::DeviceQuery q;
        q.sdk = adb.sdk;
        q.device = device;
        q.project = project;
        q.list_seconds = q.read_seconds = 60;
        b::DeviceList list;
        return b::pick_device("android", q, list, chosen, error);
    };
    {
        // the one device there is was not named: it is chosen first and asked then, once a build of this user went to it
        Adb adb(tmp, "deploy");
        JAGE_CHECK(b::take_device("android", "R5CX", error));
        JAGE_CHECK(pick(adb, "") && chosen.id == "R5CX" && chosen.asked && chosen.os == "Android API 35");
        JAGE_CHECK(adb.spoken_to() == std::vector<std::string>{"R5CX"});
        // its answer can still refuse the build
        const std::string project = tmp.child("X86");
        JAGE_CHECK(p::create_directories(project) && p::write_text(p::join(project, "project.json"), R"({"name": "X86", "settings": {"player": {"android_abis": ["x86_64"]}}})"));
        JAGE_CHECK(!pick(adb, "", project) && has(error, "the device Pixel 8a (R5CX) takes no build: it runs arm64-v8a"));
    }
    {
        Adb adb(tmp, "deploy-two");
        JAGE_CHECK(!pick(adb, "") && has(error, "several devices are connected (Pixel 8a (R5CX, device), A8150 (P4E, device)): name one with --device <serial>") && adb.spoken_to().empty());
        JAGE_CHECK(pick(adb, "P4E") && chosen.name == "A8150" && adb.spoken_to() == std::vector<std::string>{"P4E"});
        JAGE_CHECK(!pick(adb, "NOPE") && has(error, "--device NOPE is no connected device (Pixel 8a (R5CX, device), A8150 (P4E, device))"));
    }
    {
        // one ready beside one locked: the locked one may be the one meant, so neither is taken nor asked
        Adb adb(tmp, "deploy-locked");
        JAGE_CHECK(!pick(adb, "") && has(error, "several devices are connected (Pixel 8a (R5CX, device), LOCKED (LOCKED, unauthorized)): name one") && adb.spoken_to().empty());
        JAGE_CHECK(pick(adb, "R5CX") && chosen.id == "R5CX");
    }
    {
        const Adb adb(tmp, "devices");
        JAGE_CHECK(!pick(adb, "LOCKED") && has(error, "takes no build: unlock the device"));
        JAGE_CHECK(!pick(adb, "OLD24") && has(error, "takes no build: it runs Android API"));
    }
    JAGE_CHECK(!b::choose_device("android", b::DeviceList{}, "", chosen, error) && has(error, "USB debugging"));
}

JAGE_TEST(android_deploy, an_update_incompatible_install_names_the_uninstall_and_runs_none) {
    const jage::test::TempDir tmp("deploy-incompatible");
    const Adb adb(tmp, "deploy-incompatible");
    const std::string apk = tmp.child("Game.apk");
    JAGE_CHECK(p::write_text(apk, "PK"));
    a::DeployReport report;
    int code = 0;
    std::string error;
    JAGE_CHECK(!a::deploy(deploy_of(adb, apk, nullptr), report, code, error) && !report.installed && !report.launched);
    JAGE_CHECK(has(error, "INSTALL_FAILED_UPDATE_INCOMPATIBLE") && has(error, "adb -s R5CX uninstall com.jage.test") && has(error, "its data"));
    const std::vector<std::string> calls = adb.call_lines();
    JAGE_CHECK(calls.size() == 3 && std::none_of(calls.begin(), calls.end(), [](const std::string& c) { return c.find("uninstall") != std::string::npos; }));
}

JAGE_TEST(android_deploy, a_failed_log_clear_stops_the_launch_before_an_old_exit_line_is_read) {
    const jage::test::TempDir tmp("deploy-clear");
    const Adb adb(tmp, "deploy-clear-fails");
    const std::string apk = tmp.child("Game.apk");
    JAGE_CHECK(p::write_text(apk, "PK"));
    a::DeployReport report;
    int code = 0;
    std::string error;
    JAGE_CHECK(!a::deploy(deploy_of(adb, apk, nullptr), report, code, error) && report.installed && !report.launched);
    JAGE_CHECK(has(error, "logcat -c failed (exit code 1)") && has(error, "failed to clear the 'main' log"));
    JAGE_CHECK(!adb.call_lines().empty() && adb.call_lines().back() == "-s R5CX logcat -c");
}

JAGE_TEST(android_deploy, cancel_of_a_build_and_run_operation_ends_its_adb_calls_and_leaves_the_server) {
    const jage::test::TempDir tmp("deploy-cancel");
    const Adb adb(tmp, "deploy-silent");
    const Server server(tmp);
    const std::string apk = tmp.child("Game.apk");
    JAGE_CHECK(p::write_text(apk, "PK"));
    p::Operations ops;
    std::string error;
    const std::uint64_t id = ops.start(p::OperationDesc{"Build and run", p::ProgramClass::Engine, p::executable_path(), {"deploy-child", adb.path, apk}, "build"}, error);
    JAGE_CHECK(id != 0);
    p::OperationState o;
    const auto logging = [&] { const std::vector<std::string> c = adb.call_lines(); return !c.empty() && c.back().starts_with("-s R5CX logcat -v tag"); };
    const jage::test::HangDeadline started;
    while (!logging() && started.open()) (void)ops.wait(id, 100, o);
    // the log's call is the sixth adb call, after start-server, and waits for a line
    const std::vector<std::uint32_t> clients = server.numbers("clients");
    JAGE_CHECK(logging() && clients.size() == 6 && p::process_alive(clients.back()));
    JAGE_CHECK(ops.cancel(id) && ops.wait(id, 10000, o) && o.stage == p::OperationState::Stage::Cancelled);
    const auto any_alive = [&] { return std::any_of(clients.begin(), clients.end(), [](std::uint32_t c) { return p::process_alive(c); }); };
    const jage::test::HangDeadline gone(10);
    while (any_alive() && gone.open()) p::sleep_ns(50'000'000);
    JAGE_CHECK(!any_alive());
    JAGE_CHECK(server.pid() != 0);
}

JAGE_TEST(android_deploy, a_launch_to_a_device_that_is_not_connected_is_refused_before_the_build) {
    const jage::test::TempDir tmp("deploy-before-build");
    const Adb adb(tmp, "deploy");
    const std::string project = tmp.child("project"), out = tmp.child("out");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project, "DeviceFirst", error));
    const std::vector<std::string_view> args{"build", project, "--platform", "android", "--out", out, "--sdk", adb.sdk, "--launch", "--device", "NOPE"};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r) && r.exit_code == 1 && has(r.stdout_text, "build failed: --device NOPE is no connected device (Pixel 8a (R5CX, device))"));
    const std::vector<std::string> calls = adb.call_lines();
    JAGE_CHECK(calls.size() > 1 && calls[1] == "devices -l" && std::none_of(calls.begin(), calls.end(), [](const std::string& c) { return c.find("get-state") != std::string::npos; }));
    JAGE_CHECK(!p::exists(out));
}

JAGE_TEST(android_deploy, a_launch_without_its_exit_line_within_the_limit_is_named) {
    const jage::test::TempDir tmp("deploy-silent");
    const Adb adb(tmp, "deploy-silent");
    const std::string apk = tmp.child("Game.apk");
    JAGE_CHECK(p::write_text(apk, "PK"));
    a::Deploy d = deploy_of(adb, apk, nullptr);
    d.launch_seconds = 1;
    a::DeployReport report;
    int code = 0;
    std::string error;
    JAGE_CHECK(!a::deploy(d, report, code, error) && report.launched && !report.exit_line);
    JAGE_CHECK(has(error, "jage_android_main returned <code>\" within 1 s") && has(error, "adb -s R5CX shell am force-stop com.jage.test"));
}

JAGE_TEST(android_deploy, the_exporter_takes_the_four_options_and_its_launch_reaches_the_registered_launcher) {
    const b::Exporter* e = b::find_exporter("android");
    JAGE_CHECK(e != nullptr);
    if (e == nullptr) return;
    for (const std::string_view name : {"install", "launch", "device", "launch-timeout"}) {
        const auto o = e->options();
        JAGE_CHECK(std::any_of(o.begin(), o.end(), [&](const b::ExporterOption& x) { return x.name == name && x.after_build; }));
    }
    const jage::test::TempDir tmp("deploy-exporter");
    const Adb adb(tmp, "deploy");
    const std::string apk = tmp.child("Game.apk");
    JAGE_CHECK(p::write_text(apk, "PK"));
    b::BuildOptions o;
    o.platform = "android";
    o.exporter_options = {{"sdk", adb.sdk}, {"launch", "on"}, {"device", "R5CX"}};
    std::vector<std::string> lines;
    o.launch_echo = [&lines](std::string_view line, bool app) { if (app) lines.emplace_back(line); };
    JAGE_CHECK(e->launches(o));
    b::BuildResult r;
    r.app = apk;
    r.device = {"R5CX", "Pixel 8a"};
    r.report.emplace_back("android_package", j::Value("com.jage.test"));
    j::Object report;
    int code = 0;
    std::string error;
    JAGE_CHECK(e->launch(o, r, true, report, code, error) && code == 3);
    const j::Value v(std::move(report));
    JAGE_CHECK(v.find("device")->as_string() == "R5CX" && v.find("device_name")->as_string() == "Pixel 8a" && v.find("installed")->as_bool() && v.find("exit_code")->as_int() == 3);
    JAGE_CHECK(std::find(lines.begin(), lines.end(), "platform: jage_android_main returned 3") != lines.end());
}

// A build takes minutes: the device chosen before it can be unplugged and another plugged in, which nobody chose.
JAGE_TEST(android_deploy, the_launch_goes_to_the_device_chosen_before_the_build_or_to_none) {
    const b::Exporter* e = b::find_exporter("android");
    const jage::test::TempDir tmp("deploy-carried");
    Adb adb(tmp, "deploy");
    const std::string apk = tmp.child("Game.apk"), project = tmp.child("project");
    std::string error;
    JAGE_CHECK(e != nullptr && p::write_text(apk, "PK") && p::create_directories(project));
    if (e == nullptr) return;
    b::BuildOptions o;
    o.platform = "android";
    o.project = project;
    o.exporter_options = {{"sdk", adb.sdk}, {"launch", "on"}};
    JAGE_CHECK(b::take_device("android", "R5CX", error));
    // the check before the build chooses the one connected device; that this SDK has no build-tools stops it only afterwards
    const std::unique_ptr<b::ExportJob> job = e->start(b::ExportInput{&o, project, tmp.child("out"), {}, nullptr});
    JAGE_CHECK(!job->check_options(error) && has(error, "an Android build needs") && job->chosen_device().id == "R5CX" && job->chosen_device().name == "Pixel 8a");
    (void)adb.spoken_to();
    b::BuildResult r;
    r.app = apk;
    r.device = job->chosen_device();
    r.report.emplace_back("android_package", j::Value("com.jage.test"));
    // now R5CX is away and P4E is the one connected device
    const EnvVar scenario("JAGE_STANDIN_ADB_SCENARIO", "deploy-other");
    j::Object report;
    int code = 0;
    JAGE_CHECK(!e->launch(o, r, true, report, code, error) && has(error, "the device Pixel 8a (R5CX) is not ready"));
    JAGE_CHECK(adb.spoken_to() == std::vector<std::string>{"R5CX"});
    r.device = {};
    JAGE_CHECK(!e->launch(o, r, true, report, code, error) && has(error, "no device was chosen before the build") && adb.spoken_to().empty());
}

// A device that is alone on the cable is nobody's choice: the first build to it needs its name, and that yes is this user's and this device's alone.
JAGE_TEST(android_deploy, a_first_build_to_an_unnamed_device_installs_nothing_and_after_its_name_was_given_once_it_installs) {
    const b::Exporter* e = b::find_exporter("android");
    const jage::test::TempDir tmp("deploy-first");
    Adb adb(tmp, "deploy");
    const std::string apk = tmp.child("Game.apk"), project = tmp.child("project"), folder = tmp.child("out");
    std::string error, out;
    JAGE_CHECK(e != nullptr && p::write_text(apk, "PK") && jage::scene::Project::create(project, "FirstProbe", error));
    if (e == nullptr) return;
    const auto run = [&](std::vector<std::string> args) {
        const std::vector<std::string_view> words(args.begin(), args.end());
        p::ProcessResult r;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, words, r));
        out = r.stdout_text;
        return r.exit_code;
    };
    const std::vector<std::string> build{"build", project, "--platform", "android", "--out", folder, "--sdk", adb.sdk, "--launch"};
    std::vector<std::string> named(build);
    named.insert(named.end(), {"--device", "R5CX"});
    // nobody named it: exit code 1, the whole line to run, and no word to the device
    JAGE_CHECK(run(build) == 1 && adb.spoken_to().empty() && !b::device_taken("android", "R5CX"));
    JAGE_CHECK(has(out, "build failed: no build of yours went to Pixel 8a (R5CX) yet: name it once with --device R5CX"));
    JAGE_CHECK(has(out, " --sdk ") && has(out, b::host_platform() == "windows" ? " --launch --device R5CX" : b::command_line("jage", named)));
    // a program reads the device from the refusal's record
    std::vector<std::string> records(build);
    records.emplace_back("--progress");
    JAGE_CHECK(run(records) == 1 && has(out, R"("result":{"first_device":{"id":"R5CX","name":"Pixel 8a"}})") && out.find("--progress --device") == std::string::npos);
    // an MCP caller names the device for its own build alone: the check passes it, nothing is kept, and the refusal says whose yes is
    JAGE_CHECK(!jage::core::mcp_call());  // this process has read the variable before it is set for the children
    {
        const EnvVar mcp("JAGE_MCP_CALLER", "1");
        JAGE_CHECK(run(named) == 1 && has(out, "an Android build needs") && !b::device_taken("android", "R5CX"));
        JAGE_CHECK(run(build) == 1 && has(out, "name it for this build with --device R5CX or the parameter device; a name given through MCP is not kept, only a person's yes is"));
    }
    (void)adb.spoken_to();
    JAGE_CHECK(run(build) == 1 && adb.spoken_to().empty() && has(out, "name it once with --device R5CX"));
    // named once: the check passes the device and stops at this SDK's missing build-tools; from then on the same line does so without the name
    JAGE_CHECK(run(named) == 1 && has(out, "an Android build needs") && b::device_taken("android", "R5CX"));
    JAGE_CHECK(run(build) == 1 && has(out, "an Android build needs"));
    b::BuildOptions o;
    o.platform = "android";
    o.project = project;
    o.exporter_options = {{"sdk", adb.sdk}, {"launch", "on"}};
    const std::unique_ptr<b::ExportJob> job = e->start(b::ExportInput{&o, project, folder, {}, nullptr});
    JAGE_CHECK(!job->check_options(error) && has(error, "an Android build needs"));
    b::BuildResult r;
    r.app = apk;
    r.device = job->chosen_device();
    r.report.emplace_back("android_package", j::Value("com.jage.test"));
    j::Object report;
    int code = 0;
    JAGE_CHECK(!r.device.first && e->launch(o, r, true, report, code, error) && code == 3 && j::Value(std::move(report)).find("installed")->as_bool());
    // the yes is kept in this user's engine folder, the project holds none of it, and another device asks again
    std::string kept, settings;
    JAGE_CHECK(p::read_text(p::join(tmp.child("home"), "devices.json"), kept) && has(kept, "R5CX") && p::read_text(p::join(project, "project.json"), settings) && settings.find("R5CX") == std::string::npos);
    (void)adb.spoken_to();
    const EnvVar other("JAGE_STANDIN_ADB_SCENARIO", "deploy-other");
    JAGE_CHECK(run(build) == 1 && has(out, "no build of yours went to A8150 (P4E) yet") && adb.spoken_to().empty());
    // another user of this computer has an engine folder of their own
    const EnvVar scenario("JAGE_STANDIN_ADB_SCENARIO", "deploy"), home("JAGE_EXPORT_HOME", tmp.child("home-of-another"));
    JAGE_CHECK(run(build) == 1 && has(out, "no build of yours went to Pixel 8a (R5CX) yet") && adb.spoken_to().empty());
}

JAGE_TEST(android_deploy, jage_build_with_progress_writes_each_stage_as_a_step_and_the_result_as_its_last_record) {
    const jage::test::TempDir tmp("build-progress");
    const std::string project = tmp.child("project"), runtime = tmp.child("runtime"), out = tmp.child("out"), platform = b::host_platform();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project, "ProgressProbe", error));
    JAGE_CHECK(p::create_directories(p::join(runtime, "shaders")));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + platform + "\", \"commit\": \"" + b::engine_commit_name() + "\", \"version\": \"" + b::engine_version_name() + "\", \"shaders\": \"precompiled\", \"graphics\": \"none\"}\n"));
    JAGE_CHECK(p::write_text(p::join(runtime, "jage-player"), "stand-in player") && p::write_text(p::join(runtime, "shaders/common.slang"), "// shader\n") &&
               p::write_text(p::join(runtime, "shaders-list.txt"), "common\n"));
    const auto records_of = [](const std::string& text) {
        std::vector<j::Value> records;
        for (std::size_t at = 0, nl = 0; (nl = text.find('\n', at)) != std::string::npos; at = nl + 1) {
            j::Value v;
            j::ParseError e;
            const bool parsed = j::parse(std::string_view(text).substr(at, nl - at), v, e) && v.type() == j::Type::Object;
            JAGE_CHECK(parsed);
            if (!parsed) std::printf("    not a record: %s\n", text.substr(at, nl - at).c_str());
            records.push_back(std::move(v));
        }
        return records;
    };
    const std::vector<std::string_view> args{"build", project, "--platform", platform, "--out", out, "--runtime", runtime, "--progress"};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r));
    std::vector<j::Value> records = records_of(r.stdout_text);
    JAGE_CHECK(r.exit_code == 0 && records.size() >= 2);
    if (r.exit_code != 0 || records.size() < 2) { std::printf("    exit %d: %s\n", r.exit_code, r.stdout_text.c_str()); return; }
    JAGE_CHECK(std::any_of(records.begin(), records.end(), [](const j::Value& v) { return v.find("progress") != nullptr && v.find("progress")->find("step")->as_string() == "packs done"; }));
    const j::Value& last = records.back();
    JAGE_CHECK(last.find("ok") != nullptr && last.find("ok")->as_bool() && !last.find("result")->find("build")->as_string().empty() && last.find("result")->find("out")->as_string() == out);
    // a refused build is the record ok false with its sentence, exit 1
    const std::string no_project = tmp.child("no-project");
    const std::vector<std::string_view> missing{"build", no_project, "--platform", platform, "--out", out, "--runtime", runtime, "--progress"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, missing, r) && r.exit_code == 1);
    records = records_of(r.stdout_text);
    JAGE_CHECK(!records.empty() && records.back().find("ok") != nullptr && !records.back().find("ok")->as_bool() && records.back().find("error")->as_string().starts_with("build failed: "));
    // --progress with --base is a usage error
    const std::vector<std::string_view> base{"build", project, "--platform", platform, "--out", out, "--progress", "--base", out};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, base, r) && r.exit_code == 2 && has(r.stdout_text, "--progress takes no --base"));
}

JAGE_TEST(devices, desktop_exporters_declare_launch_options_and_launch_runs_executable) {
    for (const std::string_view pl : {"macos", "windows", "linux"}) {
        const b::Exporter* e = b::find_exporter(pl);
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) continue;
        const auto opts = e->options();
        JAGE_CHECK(std::any_of(opts.begin(), opts.end(), [](const b::ExporterOption& x) { return x.name == "launch" && x.after_build && x.value.empty(); }));
        JAGE_CHECK(std::any_of(opts.begin(), opts.end(), [](const b::ExporterOption& x) { return x.name == "launch-timeout" && x.after_build && !x.value.empty(); }));
        b::BuildOptions bo;
        JAGE_CHECK(!e->launches(bo));
        bo.exporter_options.emplace_back("launch", "on");
        JAGE_CHECK(e->launches(bo));
    }

    // check_options validates timeout, run arguments, server builds and host mismatch before building.
    const std::string host = std::string(b::host_platform());
    const std::string foreign = host == "windows" ? "macos" : "windows";
    auto check_opts = [](std::string_view pl, const b::BuildOptions& bo, std::string& err) {
        const b::Exporter* e = b::find_exporter(pl);
        b::ExportInput in;
        in.options = &bo;
        std::unique_ptr<b::ExportJob> job = e->start(in);
        return job->check_options(err);
    };
    {
        b::BuildOptions bo;
        bo.exporter_options.emplace_back("launch-timeout", "30");
        std::string err;
        JAGE_CHECK(!check_opts(host, bo, err) && err.find("--launch-timeout needs --launch") != std::string::npos);
    }
    {
        b::BuildOptions bo;
        bo.exporter_options.emplace_back("launch", "on");
        bo.exporter_options.emplace_back("launch-timeout", "0");
        std::string err;
        JAGE_CHECK(!check_opts(host, bo, err) && err.find("1 to 86400") != std::string::npos);
    }
    {
        b::BuildOptions bo;
        bo.run_arguments.push_back("--version");
        std::string err;
        JAGE_CHECK(!check_opts(host, bo, err) && err.find("need --launch") != std::string::npos);
    }
    {
        b::BuildOptions bo;
        bo.server = true;
        bo.exporter_options.emplace_back("launch", "on");
        std::string err;
        JAGE_CHECK(!check_opts(host, bo, err) && err.find("server builds") != std::string::npos);
    }
    {
        b::BuildOptions bo;
        bo.exporter_options.emplace_back("launch", "on");
        std::string err;
        JAGE_CHECK(!check_opts(foreign, bo, err) && err.find("only") != std::string::npos);
    }

    // Running exporter->launch on the host streams stdout through launch_echo and returns the child's exit code.
    const b::Exporter* host_exp = b::find_exporter(host);
    JAGE_CHECK(host_exp != nullptr);
    if (host_exp == nullptr) return;
    b::BuildOptions bo;
    bo.platform = host;
    bo.out = std::string(p::parent_path(JAGE_CLI_BINARY));
    bo.exporter_options.emplace_back("launch", "on");
    bo.exporter_options.emplace_back("launch-timeout", "30");
    bo.run_arguments = {"version"};
    std::vector<std::pair<std::string, bool>> lines;
    bo.launch_echo = [&](std::string_view line, bool app) { lines.emplace_back(std::string(line), app); };
    b::BuildResult br;
    br.executable = JAGE_CLI_BINARY;
    j::Object report;
    int exit_code = -1;
    std::string err;
    JAGE_CHECK(host_exp->launch(bo, br, true, report, exit_code, err));
    JAGE_CHECK(exit_code == 0 && err.empty());
    const j::Value rv(std::move(report));
    JAGE_CHECK(rv.find("launched") != nullptr && rv.find("launched")->as_bool());
    JAGE_CHECK(rv.find("installed") != nullptr && !rv.find("installed")->as_bool());
    JAGE_CHECK(rv.find("executable") != nullptr && rv.find("executable")->as_string() == JAGE_CLI_BINARY);
    JAGE_CHECK(rv.find("exit_code") != nullptr && rv.find("exit_code")->as_int() == 0);
    const std::string ver = b::engine_version_name();
    JAGE_CHECK(std::any_of(lines.begin(), lines.end(), [&](const auto& kv) { return kv.second && kv.first.find(ver) != std::string::npos; }));

    // Default desktop launch has no time limit when --launch-timeout is omitted.
    b::BuildOptions bo_default;
    bo_default.platform = host;
    bo_default.exporter_options.emplace_back("launch", "on");
    bo_default.run_arguments = {"version"};
    j::Object report_default;
    int code_default = -1;
    std::string err_default;
    JAGE_CHECK(host_exp->launch(bo_default, br, true, report_default, code_default, err_default));
    JAGE_CHECK(code_default == 0 && err_default.empty());
}
