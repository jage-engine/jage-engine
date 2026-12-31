// jage doctor: the check registry, the finding form, the platform modules' checks with stand-in tools and the runnable fixes.
#include <algorithm>
#include <cstdio>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "doctor_checks.hpp"
#include "package_internal.hpp"
#include "modules/host_checks.hpp"
#include "jage/build/build.hpp"
#include "jage/build/codesign.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/ios.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/core/doctor.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/tls.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace {

namespace m = jage::build::modules;
using jage::build::Finding;
using jage::build::ToolAnswer;
using Severity = Finding::Severity;

const Finding* find(const std::vector<Finding>& list, std::string_view id) {
    const auto it = std::find_if(list.begin(), list.end(), [&](const Finding& f) { return f.id == id; });
    return it == list.end() ? nullptr : &*it;
}

// A stand-in for the host's tools: the answer of each command line, "program arg arg"; a line without one does not start.
struct StandIn {
    std::map<std::string, ToolAnswer> answers;
    std::vector<std::string> calls;
    std::mutex calls_mutex;  // the iOS check runs its tools on threads of their own
    jage::build::ToolCall call() {
        return [this](std::string_view program, std::span<const std::string> args, int) {
            std::string line(program);
            for (const std::string& a : args) line += " " + a;
            {
                const std::lock_guard<std::mutex> lock(calls_mutex);
                calls.push_back(line);
            }
            const auto it = answers.find(line);
            return it == answers.end() ? ToolAnswer{} : it->second;
        };
    }
    void answer(const std::string& line, int exit_code, std::string output, std::string errors = {}) { answers[line] = ToolAnswer{true, false, exit_code, std::move(output), std::move(errors)}; }
};

bool unique_ids(const std::vector<Finding>& found) {
    std::vector<std::string> ids;
    for (const Finding& f : found) ids.push_back(f.id);
    std::sort(ids.begin(), ids.end());
    return std::adjacent_find(ids.begin(), ids.end()) == ids.end();
}

// An Xcode 27.2 with the iOS platform, its first launch done and one identity, as xcodebuild and security answer.
void xcode_ready(StandIn& s) {
    s.answer("/usr/bin/xcode-select -p", 0, "/Applications/Xcode.app/Contents/Developer\n");
    s.answer("/usr/bin/xcodebuild -version", 0, "Xcode 27.2\nBuild version 27B52\n");
    s.answer("/usr/bin/xcodebuild -checkFirstLaunchStatus", 0, "");
    s.answer("/usr/bin/xcodebuild -showsdks -json", 0,
             R"([{"platform" : "driverkit", "sdkVersion" : "27.2"}, {"canonicalName" : "iphoneos27.2", "platform" : "iphoneos", "sdkVersion" : "27.2"}])");
    s.answer("/usr/bin/security find-identity -v -p codesigning", 0,
             "  1) 0123456789ABCDEF0123456789ABCDEF01234567 \"Apple Development: Dev Person (TEAM123456)\"\n     1 valid identities found\n");
}

}  // namespace

JAGE_TEST(doctor, the_project_check_names_missing_intermediates_without_writing_them) {
    namespace p = jage::platform;
    p::ScopedTempDir root("doctor-imports");
    const auto cache = p::join(root.path(), "cache");
    const auto dir = p::join(cache, "intermediate/ab/abcd");
    JAGE_CHECK(p::create_directories(dir) && p::write_text(p::join(root.path(), "project.json"), R"({"name":"geometry"})"));
    JAGE_CHECK(p::write_text(p::join(cache, "index.json"), R"({"version":1,"records":[{"path":"kit.gltf","id":"0123456789abcdef","imported":true,"intermediate_dir":"intermediate/ab/abcd","files":["model.bin","table.bin"]}]})"));
    JAGE_CHECK(p::write_text(p::join(dir, "model.bin"), "model"));
    const auto* check = jage::core::find_doctor_check("project");
    JAGE_CHECK(check != nullptr);
    if (!check) return;
    jage::core::DoctorScope scope;
    scope.project = root.path();
    std::vector<Finding> found;
    check->check(scope, found);
    const Finding* issue = find(found, "project.intermediates");
    JAGE_CHECK(issue && issue->detail.find("kit.gltf") != std::string::npos && issue->fix.find("jage assets scan") != std::string::npos);
    JAGE_CHECK(!p::exists(p::join(dir, "table.bin")) && p::write_text(p::join(dir, "table.bin"), "table"));
    found.clear();
    check->check(scope, found);
    JAGE_CHECK(find(found, "project.intermediates") == nullptr);
}

JAGE_TEST(doctor, every_check_reports_findings_of_the_one_form_in_the_order_of_the_check_ids) {
    jage::platform::ScopedTempDir home("doctor-home");
    const std::string host = jage::build::host_platform();
    std::vector<std::string> platforms{"linux"};
    if (host != "linux") platforms.push_back(host);
    const jage::core::DoctorScope scope = jage::build::doctor_scope(platforms, {}, true, home.path());
    std::vector<Finding> found;
    jage::core::run_doctor(scope, found);
    std::vector<std::string> checks;
    for (const jage::core::DoctorCheck& c : jage::core::doctor_checks()) checks.emplace_back(c.id);
    for (const char* id : {"cache", "disk", "dotnet", "exports", "feed", "graphics", "install", "paths", "platform", "project", "signing"}) JAGE_CHECK(std::find(checks.begin(), checks.end(), id) != checks.end());
    JAGE_CHECK(std::is_sorted(checks.begin(), checks.end()));
    JAGE_CHECK(!found.empty());
    std::size_t last = 0;
    for (const Finding& f : found) {
        const std::string check = f.id.substr(0, f.id.find('.'));
        const auto at = std::find(checks.begin(), checks.end(), check);
        JAGE_CHECK(at != checks.end() && f.id.size() > check.size() + 1);
        const std::size_t index = static_cast<std::size_t>(at - checks.begin());
        JAGE_CHECK(index >= last);
        last = index;
        JAGE_CHECK(!f.summary.empty());
        JAGE_CHECK(f.severity == Severity::Ok || !f.fix.empty());
    }
    JAGE_CHECK(find(found, "exports.feeds") != nullptr && find(found, "exports.feeds")->severity == Severity::Ok);
    JAGE_CHECK(find(found, "feed.tokens") != nullptr && find(found, "feed.tokens")->severity == Severity::Ok);
    // a line about https where TLS comes from a package of the system; it names that package when it is missing
    const Finding* downloads = find(found, "install.downloads");
    const jage::platform::TlsMissing lack = jage::platform::tls_missing();
    JAGE_CHECK((downloads != nullptr) == (lack.any() || !jage::platform::tls_library().empty()));
    JAGE_CHECK(downloads == nullptr || (downloads->severity == (lack.any() ? Severity::Warning : Severity::Ok) && downloads->fix == lack.fix));
    // the system's free space and the host's own module ran for real
    JAGE_CHECK(find(found, "disk.home") != nullptr && find(found, "disk.home")->summary.find("GiB free") != std::string::npos);
    const std::string own = "platform." + host + ".";
    JAGE_CHECK(std::any_of(found.begin(), found.end(), [&](const Finding& f) { return f.id.starts_with(own) && f.id != own + "exporter" && f.id != own + "csharp" && f.id != own + "tools"; }));
    JAGE_CHECK(unique_ids(found));
    const jage::core::json::Value v = jage::core::finding_json(found.front());
    JAGE_CHECK(v.as_object().size() == 6);
    for (const char* member : {"id", "severity", "summary", "detail", "fix"}) JAGE_CHECK(v.find(member) != nullptr && v.find(member)->type() == jage::core::json::Type::String);
    JAGE_CHECK(v.find("runnable") != nullptr && v.find("runnable")->type() == jage::core::json::Type::Bool);
    Finding e;
    e.severity = Severity::Error;
    JAGE_CHECK(jage::core::finding_json(e).find("severity")->as_string() == "error");
}

JAGE_TEST(doctor, a_platform_nobody_named_reports_what_it_lacks_as_a_warning_and_a_named_one_as_an_error) {
    jage::platform::ScopedTempDir home("doctor-scope");
    const jage::core::DoctorScope every = jage::build::doctor_scope({}, {}, true, home.path());
    JAGE_CHECK(!every.platforms_named && !every.platforms.empty());
    std::vector<Finding> found;
    jage::core::run_doctor(every, found);
    JAGE_CHECK(unique_ids(found));
    for (const Finding& f : found) JAGE_CHECK((!f.id.starts_with("platform.") && !f.id.starts_with("signing.")) || f.severity != Severity::Error);
    const std::vector<std::string> named{"no-such-platform"};
    const jage::core::DoctorScope one = jage::build::doctor_scope(named, {}, true, home.path());
    JAGE_CHECK(one.platforms_named);
    jage::core::run_doctor(one, found);
    JAGE_CHECK(find(found, "platform.no-such-platform.exporter") != nullptr && find(found, "platform.no-such-platform.exporter")->severity == Severity::Error);
}

JAGE_TEST(doctor, the_ios_checks_name_each_missing_part_of_xcode_with_the_command_that_installs_it) {
    StandIn s;
    m::AppleProbe p;
    p.call = s.call();
    p.xcrun = "/no/such/xcrun";
    std::vector<Finding> out;
    m::check_ios(p, {}, out);
    JAGE_CHECK(out.size() == 1 && out[0].id == "host" && out[0].severity == Severity::Error);
    p.mac_host = true;
    out.clear();
    s.answer("/usr/bin/xcode-select -p", 0, "/Library/Developer/CommandLineTools\n");
    m::check_ios(p, {}, out);
    JAGE_CHECK(out.size() == 1 && out[0].id == "xcode" && out[0].severity == Severity::Error && out[0].fix.find("xcode-select -s") != std::string::npos);
    xcode_ready(s);
    s.answer("/usr/bin/xcodebuild -version", 0, "Xcode 26.4\nBuild version 26E100\n");
    s.answer("/usr/bin/xcodebuild -checkFirstLaunchStatus", 69, "");
    s.answer("/usr/bin/xcodebuild -showsdks -json", 0, R"([{"platform" : "iphoneos", "sdkVersion" : "17.5"}, {"platform" : "macosx", "sdkVersion" : "27.2"}])", "xcodebuild[812:4410] [MT] DVTPlugInLoading\n");
    s.answer("/usr/bin/security find-identity -v -p codesigning", 0, "     0 valid identities found\n");
    out.clear();
    m::check_ios(p, {}, out);
    JAGE_CHECK(find(out, "xcode") != nullptr && find(out, "xcode")->severity == Severity::Ok);
    JAGE_CHECK(find(out, "xcode-version") != nullptr && find(out, "xcode-version")->severity == Severity::Warning);
    JAGE_CHECK(find(out, "first-launch") != nullptr && find(out, "first-launch")->severity == Severity::Error && !find(out, "first-launch")->runnable);
    const Finding* sdk = find(out, "ios-platform");
    // Xcode's downloads are commands for the user: jage runs none of them
    JAGE_CHECK(sdk != nullptr && sdk->severity == Severity::Error && !sdk->runnable && sdk->fix == "xcodebuild -downloadPlatform iOS");
    const Finding* metal = find(out, "metal-toolchain");
    JAGE_CHECK(metal != nullptr && metal->severity == Severity::Error && !metal->runnable && metal->fix.ends_with("xcodebuild -downloadComponent MetalToolchain"));
    JAGE_CHECK(find(out, "signing-identity") != nullptr && find(out, "signing-identity")->severity == Severity::Warning);
    JAGE_CHECK(find(out, "provisioning-profile") == nullptr);
    xcode_ready(s);
    // the log lines xcodebuild writes beside its list, with their brackets, are on its error stream
    s.answer("/usr/bin/xcodebuild -showsdks -json", 0, R"([{"canonicalName" : "iphoneos27.2", "platform" : "iphoneos", "sdkVersion" : "27.2"}])", "xcodebuild[812:4410] [MT] note: [1 of 2]\n");
    out.clear();
    m::check_ios(p, {}, out);
    for (const char* id : {"xcode", "xcode-version", "first-launch", "ios-platform", "signing-identity"}) JAGE_CHECK(find(out, id) != nullptr && find(out, id)->severity == Severity::Ok);
    JAGE_CHECK(find(out, "ios-platform")->summary == "iOS SDK 27.2");
    JAGE_CHECK(m::version_at_least("27.2", jage::build::ios::kMinXcode) && m::version_at_least("27.10", "27.2") && m::version_at_least("28", "27.2.1") && !m::version_at_least("27.1.9", "27.2"));
}

JAGE_TEST(doctor, a_fix_runs_only_for_a_runnable_finding_this_machine_has_now) {
    std::string done, error;
    jage::platform::ScopedTempDir home("doctor-fix");
    const std::vector<std::string> platforms{"linux"};
    const jage::core::DoctorScope scope = jage::build::doctor_scope(platforms, {}, true, home.path());
    JAGE_CHECK(!jage::core::run_doctor_fix(scope, "install.engine", done, error) && error.find("no fix jage runs") != std::string::npos);
    JAGE_CHECK(!jage::core::run_doctor_fix(scope, "exports.no-such-platform", done, error) && error.find("no finding") != std::string::npos);
    JAGE_CHECK(!jage::core::run_doctor_fix(scope, "nothing", done, error) && error.find("no check") != std::string::npos);
    const jage::build::PlatformModule* ios = jage::build::find_platform_module("ios");
    JAGE_CHECK(ios != nullptr && !ios->fix(jage::build::ModuleFix{}, "ios-platform", done, error) && error.find("runs no fix") != std::string::npos);
}

JAGE_TEST(doctor, a_tool_call_keeps_its_two_streams_and_ends_a_tool_past_its_limit_on_every_system) {
    const std::string self = jage::platform::executable_path();
    const std::vector<std::string> answer{"doctor-tool", "answer"}, hang{"doctor-tool", "hang"};
    const ToolAnswer a = jage::build::call_tool(self, answer, 60);
    JAGE_CHECK(a.started && !a.timed_out && a.exit_code == 3);
    JAGE_CHECK(m::trimmed(a.output) == "said on stdout" && m::trimmed(a.errors) == "said on stderr" && m::last_said(a) == "said on stderr");
    const std::int64_t start = jage::platform::monotonic_ns();
    const ToolAnswer h = jage::build::call_tool(self, hang, 2);
    const double took = static_cast<double>(jage::platform::monotonic_ns() - start) / 1e9;
    JAGE_CHECK(h.started && h.timed_out && h.exit_code == -1 && m::trimmed(h.output) == "said on stdout");
    (void)jage::test::hang_guard("call_tool's 2 s limit on a tool that waits 120 s", took, 60, "s");
    JAGE_CHECK(!jage::build::call_tool("jage-doctor-no-such-tool", answer, 10).started);
}

JAGE_TEST(doctor, the_jage_on_path_is_this_engine_through_a_link_a_junction_or_the_launcher_and_in_any_case_on_windows) {
    jage::platform::ScopedTempDir dir("doctor-path");
#if defined(_WIN32)
    const std::string program = "jage.exe";
    const char separator = ';';
#else
    const std::string program = "jage";
    const char separator = ':';
#endif
    const std::string bin = jage::platform::join(dir.child("engine-a"), "bin"), other = jage::platform::join(dir.child("engine-b"), "bin");
    JAGE_CHECK(jage::platform::create_directories(bin) && jage::platform::create_directories(other));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(bin, program), "a") && jage::platform::write_text(jage::platform::join(other, program), "b"));
    JAGE_CHECK(jage::platform::create_directory_link("engine-a", dir.child("current")));
    const std::string self = jage::platform::join(bin, program);
    const std::string through_link = jage::platform::join(dir.child("current"), "bin");
    std::string text;
    bool walked = jage::platform::read_text(jage::platform::join(through_link, program), text);
#if defined(_WIN32)
    // a standard user's junction that RedirectionGuard does not follow: no shell starts jage through it, so only the steps through it are left out
    constexpr DWORD kUntrustedMountPoint = 448;
    const DWORD walk_error = walked ? static_cast<DWORD>(ERROR_SUCCESS) : ::GetLastError();
    if (!walked) std::printf("    reading through the junction failed: Windows error %lu\n", static_cast<unsigned long>(walk_error));
    const bool skipped = !walked && walk_error == kUntrustedMountPoint;
    if (skipped) std::printf("    skipped: PATH through the junction, Windows error 448 (an untrusted mount point: this session does not follow junctions a standard user made)\n");
#else
    const bool skipped = false;
#endif
    Finding f;
    if (!skipped) {
        JAGE_CHECK(walked && text == "a");
        f = jage::build::doctor::install_path_finding(dir.child("missing") + separator + through_link, self);
        JAGE_CHECK(f.id == "install.path" && f.severity == Severity::Ok && f.summary == "PATH starts this engine");
#if defined(_WIN32)
        std::string upper = self;
        for (char& c : upper) c = c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        f = jage::build::doctor::install_path_finding(through_link, upper);
        JAGE_CHECK(f.severity == Severity::Ok);
#endif
    }
    f = jage::build::doctor::install_path_finding(other + separator + through_link, self);
    JAGE_CHECK(f.severity == Severity::Warning && f.fix.find("first on PATH") != std::string::npos);
    f = jage::build::doctor::install_path_finding(dir.child("missing"), self);
    JAGE_CHECK(f.severity == Severity::Ok && f.summary.starts_with("no jage on PATH"));
    // the launcher <home>/current/bin/jage stands for the engine its selection names
    const std::string home = dir.child("home"), engine_bin = jage::platform::join(home, "a1b2c3d4e5f6/engine/bin"), launcher_bin = jage::platform::join(home, "current/bin");
    JAGE_CHECK(jage::platform::create_directories(engine_bin) && jage::platform::create_directories(launcher_bin) && jage::platform::write_text(jage::platform::join(engine_bin, program), "c") &&
               jage::platform::write_text(jage::platform::join(launcher_bin, program), "launcher") && jage::platform::write_text(jage::platform::join(home, "current/selected"), "a1b2c3d4e5f6/engine\n"));
    f = jage::build::doctor::install_path_finding(launcher_bin, jage::platform::join(engine_bin, program));
    JAGE_CHECK(f.severity == Severity::Ok && f.summary == "PATH starts this engine");
    f = jage::build::doctor::install_path_finding(launcher_bin, self);
    JAGE_CHECK(f.severity == Severity::Warning && f.fix.find("first on PATH") != std::string::npos);
}

// install.launcher: the launcher <home>/current/bin/jage missing, other bytes than the current engine's bin/jage-launcher, and equal to it
JAGE_TEST(doctor, the_launcher_of_the_home_is_there_and_the_one_the_current_engine_ships) {
    namespace p = jage::platform;
    p::ScopedTempDir dir("doctor-launcher");
#if defined(_WIN32)
    const std::string exe = ".exe";
#else
    const std::string exe;
#endif
    const std::string home = dir.child("home"), engine_bin = p::join(home, "a1b2c3d4e5f6/engine/bin"), launcher = p::join(home, "current/bin/jage" + exe);
    Finding f = jage::build::doctor::install_launcher_finding(home);
    JAGE_CHECK(f.id == "install.launcher" && f.severity == Severity::Ok && f.summary.starts_with("no engine is current"));
    JAGE_CHECK(p::create_directories(engine_bin) && p::create_directories(p::join(home, "current")) && p::write_text(p::join(engine_bin, "jage-launcher" + exe), "launcher") && p::write_text(p::join(home, "current/selected"), "a1b2c3d4e5f6/engine\n"));
    f = jage::build::doctor::install_launcher_finding(home);
    std::printf("    %s: %s\n", f.summary.c_str(), f.fix.c_str());
    JAGE_CHECK(f.severity == Severity::Warning && f.summary.starts_with("no launcher in the home") && f.fix == "jage engine use a1b2c3d4e5f6");
    JAGE_CHECK(p::create_directories(p::parent_path(launcher)) && p::write_text(launcher, "an older launcher"));
    f = jage::build::doctor::install_launcher_finding(home);
    std::printf("    %s: %s\n", f.summary.c_str(), f.fix.c_str());
    JAGE_CHECK(f.severity == Severity::Warning && f.summary.starts_with("the launcher differs") && f.fix == "jage engine use a1b2c3d4e5f6");
    JAGE_CHECK(p::write_text(launcher, "launcher"));
    f = jage::build::doctor::install_launcher_finding(home);
    JAGE_CHECK(f.severity == Severity::Ok && f.summary == "the launcher is the one the current engine ships");
}

JAGE_TEST(doctor, export_findings_have_one_id_each_and_a_windows_path_counts_utf16_units) {
    jage::platform::ScopedTempDir home("doctor-exports");
    const std::vector<std::string> platforms{"crate", "kiln"};
    const jage::core::DoctorScope scope = jage::build::doctor_scope(platforms, {}, true, home.path());
    std::vector<jage::build::PlatformState> rows;
    rows.push_back({{}, {}, "needs-key", "nda:acme", "first", {}, "install the key file"});
    rows.push_back({{}, {}, "needs-key", "nda:acme", "second", {}, "install the key file"});
    rows.push_back({"crate", "Crate", "available", "public", "first", "crate.zip", {}});
    rows.push_back({"kiln", "Kiln", "not-offered", {}, {}, {}, "no feed offers it"});
    rows.push_back({"vat", "Vat", "available", "public", "first", "vat.zip", {}});
    const std::vector<std::string> problems{"first: index does not verify", "second: package crate does not read"};
    std::vector<Finding> out;
    jage::build::doctor::export_findings(scope, true, rows, problems, out);
    JAGE_CHECK(unique_ids(out));
    const Finding* cls = find(out, "exports.class.nda:acme");
    JAGE_CHECK(cls != nullptr && cls->detail.find("first") != std::string::npos && cls->detail.find("second") != std::string::npos);
    JAGE_CHECK(find(out, "exports.crate") != nullptr && find(out, "exports.crate")->runnable && find(out, "exports.kiln") != nullptr && find(out, "exports.vat") == nullptr);
    const Finding* bad = find(out, "exports.problems");
    JAGE_CHECK(bad != nullptr && bad->detail.find("index does not verify") != std::string::npos && bad->detail.find("does not read") != std::string::npos);
    JAGE_CHECK(jage::build::doctor::windows_path_units("C:/a") == 4);
    JAGE_CHECK(jage::build::doctor::windows_path_units("C:/\xc3\xa4\xe6\x97\xa5") == 5);
    JAGE_CHECK(jage::build::doctor::windows_path_units("C:/\xf0\x9f\x8e\xae") == 5);
}

// A build without the system's linker ends with the fix of `jage doctor`, and one that failed for another reason does not.
JAGE_TEST(doctor, a_finished_build_without_a_linker_says_what_the_doctor_says) {
    namespace j = jage::core::json;
    namespace p = jage::platform;
    p::ScopedTempDir dir("doctor-build-linker");
    const std::string csharp = dir.child("csharp"), home = dir.child("home"), runtime = dir.child("runtime"), says = p::join(home, "publish-says");
    JAGE_CHECK(p::create_directories(p::join(csharp, "source")) && p::write_text(p::join(csharp, "source/Game.cs"), "class Game {}\n") && p::create_directories(home));
    JAGE_CHECK(p::create_directories(p::join(runtime, "csharp")) && p::write_text(p::join(runtime, "csharp/Jage.Runtime.dll"), "runtime") && p::write_text(dir.child("Game.dll"), "game"));
    j::Object aot = {{"dotnet", p::executable_path()}, {"home", home}, {"rid", "test-rid"}, {"sdk_version", "test"}, {"runtime_version", "linker-" + std::to_string(p::current_process_id())}};
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), j::write(j::Object{{"aot", std::move(aot)}})));

    const std::string host = jage::build::host_platform();
    StandIn s;
    std::vector<Finding> found;
    m::NativeProbe n;
    n.call = s.call();
    n.vswhere = dir.child("vswhere.exe");
    n.own_host = true;
    m::AppleProbe mac;
    mac.call = s.call();
    mac.mac_host = true;
    if (host == "windows") m::check_windows(n, csharp, found);
    else if (host == "macos") m::check_apple_linker(mac, csharp, found);
    else m::check_linux(n, csharp, found);
    JAGE_CHECK(found.size() == 1 && found[0].severity == Severity::Error && !found[0].fix.empty());
    const std::string fix = found.empty() ? std::string("none") : found[0].fix;
    JAGE_CHECK((fix.find("apt-get") != std::string::npos) == (host == "linux"));

    // .NET's own lines, of its targets for Linux and macOS and of those for Windows
    const std::string unix_line = "Microsoft.NETCore.Native.Unix.targets(316,5): error : Platform linker ('clang' or 'gcc') not found in PATH. Ensure you have all the required prerequisites documented at https://aka.ms/nativeaot-prerequisites.";
    const std::string windows_line = "Microsoft.NETCore.Native.Windows.targets(142,5): error : Platform linker not found. Ensure you have all the required prerequisites documented at https://aka.ms/nativeaot-prerequisites, in particular the Desktop Development for C++ workload in Visual Studio.";
    jage::build::NativeGame game;
    game.assemblies = {dir.child("Game.dll")};
    game.runtime = runtime;
    game.lock_wait_ms = 0;
    const auto error_of = [&](const std::string& line) {
        JAGE_CHECK(p::write_text(says, line));
        jage::build::NativeGameResult r;
        std::string error;
        JAGE_CHECK(!jage::build::compile_native_game(game, r, error));
        JAGE_CHECK(error.find(line) != std::string::npos);
        const std::size_t from = error.find('(') + 1, to = error.find("):", from);
        if (to != std::string::npos) (void)p::remove_file(error.substr(from, to - from) + ".lock");
        return error;
    };
    const std::string linker = error_of(host == "windows" ? windows_line : unix_line);
    std::printf("    without a linker: %s\n", linker.c_str());
    JAGE_CHECK(linker.ends_with("\n  " + fix));
    const std::string other = error_of("Entry.cs(3,9): error CS0246: The type or namespace name 'Hero' could not be found");
    JAGE_CHECK(other.find(fix) == std::string::npos);
}

JAGE_TEST(doctor, the_android_and_native_link_checks_name_the_missing_tools_by_what_the_project_needs) {
    jage::platform::ScopedTempDir dir("doctor-tools");
    const std::string sdk = dir.child("sdk"), csharp = dir.child("csharp"), plain = dir.child("plain");
    JAGE_CHECK(jage::platform::create_directories(sdk) && jage::platform::create_directories(plain) && jage::platform::create_directories(jage::platform::join(csharp, "source")));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(csharp, "source/Game.cs"), "class Game {}\n"));
    m::AndroidProbe a;
    a.sdk = sdk;
    a.jdk = dir.child("jdk");
    a.ndk_version = "30.0.16248370";
    std::vector<Finding> out;
    m::check_android(a, plain, out);
    const Finding* tools = find(out, "tools");
    JAGE_CHECK(tools != nullptr && tools->severity == Severity::Error && tools->detail.find("build-tools") != std::string::npos && tools->fix.find("ANDROID_HOME") != std::string::npos);
    JAGE_CHECK(find(out, "ndk") != nullptr && find(out, "ndk")->severity == Severity::Ok);
    out.clear();
    m::check_android(a, csharp, out);
    // the option's SDK holds no NDK, so the environment's would be taken
    if (std::string env; !jage::platform::get_env("ANDROID_NDK_ROOT", env) && !jage::platform::get_env("ANDROID_NDK_HOME", env) &&
                         !(jage::platform::get_env("ANDROID_HOME", env) && jage::platform::is_directory(jage::platform::join(env, "ndk/30.0.16248370"))))
        JAGE_CHECK(find(out, "ndk") != nullptr && find(out, "ndk")->severity == Severity::Error && find(out, "ndk")->fix.find("30.0.16248370") != std::string::npos);
    StandIn s;
    m::NativeProbe n;
    n.call = s.call();
    n.vswhere = dir.child("vswhere.exe");
    out.clear();
    m::check_windows(n, csharp, out);
    JAGE_CHECK(out.empty());
    n.own_host = true;
    m::check_windows(n, {}, out);
    JAGE_CHECK(out.size() == 1 && out[0].id == "native-linker" && out[0].severity == Severity::Warning && out[0].fix.find("Desktop development with C++") != std::string::npos);
    JAGE_CHECK(jage::platform::write_text(n.vswhere, "stand-in"));
    const std::string vs = dir.child("vs");
    s.answer(n.vswhere + " -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath -utf8", 0, vs + "\n");
    out.clear();
    m::check_windows(n, csharp, out);
    JAGE_CHECK(out.size() == 1 && out[0].severity == Severity::Error && out[0].detail.find("vcvarsall.bat") != std::string::npos);
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(vs, "VC/Auxiliary/Build")) && jage::platform::write_text(jage::platform::join(vs, "VC/Auxiliary/Build/vcvarsall.bat"), "@echo off\n"));
    out.clear();
    m::check_windows(n, csharp, out);
    JAGE_CHECK(out.size() == 1 && out[0].severity == Severity::Ok && out[0].detail == vs);
    out.clear();
    m::check_linux(n, plain, out);
    JAGE_CHECK(out.size() == 1 && out[0].severity == Severity::Ok);
    out.clear();
    m::check_linux(n, csharp, out);
    JAGE_CHECK(out.size() == 1 && out[0].id == "native-compiler" && out[0].severity == Severity::Error && out[0].fix.find("apt-get install clang") != std::string::npos);
    // Apple's linker: asked of xcode-select alone, since clang and xcrun answer a Mac without developer tools with a window
    m::AppleProbe mac;
    mac.call = s.call();
    mac.mac_host = true;
    s.answer("/usr/bin/xcode-select -p", 2, "", "xcode-select: error: Unable to get active developer directory.\n");
    out.clear();
    s.calls.clear();
    m::check_apple_linker(mac, csharp, out);
    JAGE_CHECK(out.size() == 1 && out[0].id == "native-linker" && out[0].severity == Severity::Error && out[0].fix.find("xcode-select --install") != std::string::npos);
    JAGE_CHECK(s.calls == std::vector<std::string>{"/usr/bin/xcode-select -p"});
    out.clear();
    m::check_apple_linker(mac, plain, out);
    JAGE_CHECK(out.size() == 1 && out[0].severity == Severity::Ok);
    s.answer("/usr/bin/xcode-select -p", 0, vs + "\n");
    out.clear();
    m::check_apple_linker(mac, csharp, out);
    JAGE_CHECK(out.size() == 1 && out[0].severity == Severity::Ok && out[0].detail == vs);
    // another system's game is never refused for this machine's linker
    JAGE_CHECK(jage::build::native_linker_missing("no-such-platform", csharp).empty() && jage::build::native_linker_missing(jage::build::host_platform(), plain).empty());
}

namespace {

namespace cs = jage::build::codesign;

// A probe of a machine with these identities and variables.
jage::build::doctor::SigningProbe signing_probe(std::string host, std::vector<cs::Report> listed, std::map<std::string, std::string> env, bool lists = true) {
    jage::build::doctor::SigningProbe probe;
    probe.host = std::move(host);
    probe.identities = [listed = std::move(listed), lists](cs::Kind, std::vector<cs::Report>& out, std::string& error) {
        out = listed;
        if (!lists) error = "security did not start";
        return lists;
    };
    probe.env = [env = std::move(env)](std::string_view name) {
        const auto it = env.find(std::string(name));
        return it == env.end() ? std::string() : it->second;
    };
    return probe;
}
cs::Report identity(std::string signer, std::string sha1) {
    cs::Report r;
    r.signer = std::move(signer);
    r.digest = std::move(sha1);
    return r;
}
std::vector<Finding> signing_of(const std::vector<std::string>& platforms, bool named, const jage::build::doctor::SigningProbe& probe) {
    jage::core::DoctorScope scope;
    scope.platforms = platforms;
    scope.platforms_named = named;
    std::vector<Finding> out;
    jage::build::doctor::signing_findings(scope, probe, out);
    return out;
}

}  // namespace

JAGE_TEST(doctor, signing_names_the_release_identity_the_variable_picks_and_the_notary_profile_by_name_alone) {
    const cs::Report development = identity("Apple Development: Dev Person (TEAM123456)", "0123456789ABCDEF0123456789ABCDEF01234567");
    const cs::Report release = identity("Developer ID Application: Silent Future (TEAM123456)", "89ABCDEF0123456789ABCDEF0123456789ABCDEF");
    // no Developer ID identity: a warning with the fix, and no notary profile named
    std::vector<Finding> out = signing_of({"macos"}, true, signing_probe("macos", {development}, {}));
    const Finding* id = find(out, "signing.macos.identity");
    JAGE_CHECK(id != nullptr && id->severity == Severity::Warning && id->summary.find("no Developer ID Application identities") != std::string::npos &&
               id->fix.find("JAGE_APPLE_SIGN_IDENTITY") != std::string::npos);
    JAGE_CHECK(find(out, "signing.macos.notary") != nullptr && find(out, "signing.macos.notary")->summary.find("names no notary profile") != std::string::npos);
    // the variable names one identity by its exact name, by its SHA-1; the notary profile is named and its credential is not read
    out = signing_of({"macos"}, true, signing_probe("macos", {development, release}, {{"JAGE_APPLE_SIGN_IDENTITY", release.signer}, {"JAGE_NOTARY_KEYCHAIN_PROFILE", "jage-notary"}}));
    JAGE_CHECK(find(out, "signing.macos.identity") != nullptr && find(out, "signing.macos.identity")->severity == Severity::Ok &&
               find(out, "signing.macos.identity")->summary == "JAGE_APPLE_SIGN_IDENTITY names " + release.signer);
    JAGE_CHECK(find(out, "signing.macos.notary") != nullptr && find(out, "signing.macos.notary")->summary.find("names the notary profile jage-notary") != std::string::npos);
    out = signing_of({"macos"}, true, signing_probe("macos", {development, release},
                                                    {{"JAGE_APPLE_SIGN_IDENTITY", release.signer}, {"JAGE_NOTARY_KEYCHAIN_PROFILE", "jage-notary"}, {"JAGE_NOTARY_KEYCHAIN", "/Library/Keychains/release.keychain-db"}}));
    JAGE_CHECK(find(out, "signing.macos.notary") != nullptr &&
               find(out, "signing.macos.notary")->summary.find("in keychain /Library/Keychains/release.keychain-db") != std::string::npos);
    out = signing_of({"macos"}, true, signing_probe("macos", {development, release}, {{"JAGE_APPLE_SIGN_IDENTITY", "89abcdef0123456789abcdef0123456789abcdef"}}));
    JAGE_CHECK(find(out, "signing.macos.identity")->severity == Severity::Ok && find(out, "signing.macos.identity")->detail == release.digest);
    // a name no identity has, and a part of two names: an error when the platform is named, a warning when it is not
    out = signing_of({"macos"}, true, signing_probe("macos", {development, release}, {{"JAGE_APPLE_SIGN_IDENTITY", "Developer ID Application: Nobody"}}));
    id = find(out, "signing.macos.identity");
    JAGE_CHECK(id != nullptr && id->severity == Severity::Error && id->summary.find("no signing identity of this machine matches") != std::string::npos && !id->fix.empty());
    out = signing_of({"macos"}, true, signing_probe("macos", {development, release}, {{"JAGE_APPLE_SIGN_IDENTITY", "TEAM123456"}}));
    JAGE_CHECK(find(out, "signing.macos.identity")->severity == Severity::Error && find(out, "signing.macos.identity")->summary.find("2 identities match") != std::string::npos);
    out = signing_of({"macos"}, false, signing_probe("macos", {development, release}, {{"JAGE_APPLE_SIGN_IDENTITY", "Developer ID Application: Nobody"}}));
    JAGE_CHECK(find(out, "signing.macos.identity")->severity == Severity::Warning);
    out = signing_of({"macos"}, true, signing_probe("macos", {}, {{"JAGE_APPLE_SIGN_IDENTITY", "dry-run"}}));
    JAGE_CHECK(find(out, "signing.macos.identity")->severity == Severity::Ok && find(out, "signing.macos.identity")->summary.find("dry run") != std::string::npos);
    // a listing that fails is a warning with its reason; another system's signature is made there; Android signs with the debug key; Linux has none
    // without a variable and a named platform the identities are not listed: no security or PowerShell start in the default run
    out = signing_of({"macos", "windows"}, false, signing_probe("macos", {}, {}, false));
    JAGE_CHECK(find(out, "signing.macos.identity")->severity == Severity::Ok && find(out, "signing.macos.identity")->summary.find("jage doctor --platform macos lists") != std::string::npos &&
               find(out, "signing.macos.notary") != nullptr);
    out = signing_of({"macos"}, true, signing_probe("macos", {}, {}, false));
    JAGE_CHECK(find(out, "signing.macos.identity")->severity == Severity::Warning && find(out, "signing.macos.identity")->detail == "security did not start");
    out = signing_of({"windows", "linux", "android"}, true, signing_probe("macos", {}, {}));
    JAGE_CHECK(out.size() == 2 && find(out, "signing.windows.identity")->severity == Severity::Ok && find(out, "signing.windows.identity")->summary.find("none on this machine") != std::string::npos);
    cs::Report debug;
    debug.signer = "debug key";
    debug.steps.push_back("/home/dev/.android/debug.keystore, made at the first build");
    out = signing_of({"android"}, true, signing_probe("linux", {debug}, {}));
    JAGE_CHECK(out.size() == 1 && out[0].severity == Severity::Ok && out[0].detail == debug.steps[0]);
    // the identity forms the signing component refuses are errors with its sentence; Apple's ad hoc is a form it takes
    out = signing_of({"macos"}, true, signing_probe("macos", {release}, {{"JAGE_APPLE_SIGN_IDENTITY", "thumbprint:" + release.digest}}));
    id = find(out, "signing.macos.identity");
    JAGE_CHECK(id->severity == Severity::Error && id->summary.find("which the signing component refuses") != std::string::npos &&
               id->detail == "an Apple signature takes -, dry-run, or a certificate's name or SHA-1");
    out = signing_of({"macos"}, true, signing_probe("macos", {release}, {{"JAGE_APPLE_SIGN_IDENTITY", "-"}}));
    JAGE_CHECK(find(out, "signing.macos.identity")->severity == Severity::Ok && find(out, "signing.macos.identity")->summary.find("ad hoc") != std::string::npos);
    // Windows: jage build signs no game there, so no certificate is looked for and no variable is named, set or not
    for (const bool named : {true, false})
        for (const char* wanted : {"", "thumbprint:0011223344556677889900112233445566778899", "Contoso"}) {
            out = signing_of({"windows"}, named, signing_probe("windows", {}, {{"JAGE_WINDOWS_SIGN", wanted}}, false));
            JAGE_CHECK(out.size() == 1 && out[0].id == "signing.windows.identity" && out[0].severity == Severity::Ok && out[0].summary.find("jage build signs no Windows game") != std::string::npos &&
                       out[0].fix.empty() && (out[0].summary + out[0].detail).find("JAGE_WINDOWS_SIGN") == std::string::npos);
        }
    // the variable's text and a signer's name are shown without control characters
    out = signing_of({"macos"}, true, signing_probe("macos", {identity("Developer ID Application: \x1b[2JEvil (TEAM123456)", release.digest)}, {{"JAGE_APPLE_SIGN_IDENTITY", "Evil\x07"}}));
    JAGE_CHECK(find(out, "signing.macos.identity")->summary.find('\x1b') == std::string::npos && find(out, "signing.macos.identity")->summary.find('\x07') == std::string::npos);
}

JAGE_TEST(doctor, a_feed_token_reports_the_expiry_of_its_access_file_and_never_the_token) {
    namespace b = jage::build;
    namespace p = jage::platform;
    p::ScopedTempDir dir("doctor-feed");
    const std::int64_t now = 2000000000;
    const std::string token(64, 'c'), url = "https://feed.example.com";
    const auto write = [](const std::string& file, const std::string& text) { return p::create_private(file, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())); };
    const auto access = [&](const std::string& file, std::int64_t expires) { return write(file, b::write_feed_access(b::FeedAccess{url, token, {}, "acme", expires})); };
    const std::string valid = dir.child("valid.jageaccess"), soon = dir.child("soon.jageaccess"), expired = dir.child("expired.jageaccess"), plain = dir.child("plain.token");
    JAGE_CHECK(access(valid, now + 30 * 86400) && access(soon, now + 3 * 86400 + 60) && access(expired, now - 1) && write(plain, token + "\n"));
    // the feed client's refusals: a plain token file of blanks, over 256 bytes, with an inner space; an access file of another feed
    const std::string blank = dir.child("blank.token"), long_token = dir.child("long.token"), spaced = dir.child("spaced.token");
    JAGE_CHECK(write(blank, "  \n") && write(long_token, std::string(257, 'd') + "\n") && write(spaced, "abc def\n"));
    std::vector<b::FeedSource> sources{{"folder", dir.child("feed"), {}, {}}, {"valid", url, valid, {}}, {"soon", url, soon, {}}, {"expired", url, expired, {}}, {"plain", url, plain, {}},
                                       {"gone", url, dir.child("gone.jageaccess"), {}}, {"blank", url, blank, {}}, {"long", url, long_token, {}}, {"spaced", url, spaced, {}},
                                       {"other", "https://other.example.com", valid, {}}};
    std::vector<Finding> out;
    b::doctor::token_findings(sources, now, out);
    JAGE_CHECK(out.size() == 9 && find(out, "feed.folder.token") == nullptr && find(out, "feed.tokens") == nullptr);
    for (const char* refused : {"feed.blank.token", "feed.long.token", "feed.spaced.token"})
        JAGE_CHECK(find(out, refused)->severity == Severity::Error && find(out, refused)->detail.find("holds no access token") != std::string::npos);
    JAGE_CHECK(find(out, "feed.other.token")->severity == Severity::Error && find(out, "feed.other.token")->detail.find("its token goes to no other feed") != std::string::npos);
    JAGE_CHECK(find(out, "feed.valid.token")->severity == Severity::Ok && find(out, "feed.valid.token")->summary == "the access file of acme is valid until 2033-06-17T03:33:20Z");
    const Finding* f = find(out, "feed.soon.token");
    JAGE_CHECK(f->severity == Severity::Warning && f->summary.find("in 3 days") != std::string::npos && f->fix.find("jage export feeds add soon --access-file") != std::string::npos);
    f = find(out, "feed.expired.token");
    JAGE_CHECK(f->severity == Severity::Error && f->summary == "the token file of the feed expired is refused" &&
               f->detail == "the access file " + expired + " of acme expired on 2033-05-18T03:33:19Z: ask for a new one" && f->fix.find("--access-file") != std::string::npos);
    JAGE_CHECK(find(out, "feed.plain.token")->severity == Severity::Ok && find(out, "feed.plain.token")->summary == "a token file, which names no expiry");
    JAGE_CHECK(find(out, "feed.gone.token")->severity == Severity::Error);
#if !defined(_WIN32)
    // an access file others may read is refused by the reader's own rule
    JAGE_CHECK(access(dir.child("open.jageaccess"), now + 30 * 86400) && ::chmod(dir.child("open.jageaccess").c_str(), 0644) == 0);
    std::vector<Finding> open;
    b::doctor::token_findings({{"open", url, dir.child("open.jageaccess"), {}}}, now, open);
    JAGE_CHECK(open.size() == 1 && open[0].severity == Severity::Error && open[0].summary == "the token file of the feed open is refused");
    // a file others may read is fixed on this machine: the fix is the chmod line, a plain token file's as well
    JAGE_CHECK(open[0].fix == "chmod 600 \"" + dir.child("open.jageaccess") + "\"");
    JAGE_CHECK(write(dir.child("wide.token"), token + "\n") && ::chmod(dir.child("wide.token").c_str(), 0640) == 0);
    std::vector<Finding> wide;
    b::doctor::token_findings({{"wide", url, dir.child("wide.token"), {}}}, now, wide);
    JAGE_CHECK(wide.size() == 1 && wide[0].severity == Severity::Error && wide[0].fix == "chmod 600 \"" + dir.child("wide.token") + "\"" &&
               wide[0].detail.find("may be read by others than its owner") != std::string::npos);
    out.insert(out.end(), wide.begin(), wide.end());
    out.insert(out.end(), open.begin(), open.end());
#endif
    for (const Finding& x : out) JAGE_CHECK((x.summary + x.detail + x.fix + x.id).find(token) == std::string::npos);
    out.clear();
    b::doctor::token_findings({{"folder", dir.child("feed"), {}, {}}}, now, out);
    JAGE_CHECK(out.size() == 1 && out[0].id == "feed.tokens" && out[0].severity == Severity::Ok);
}

JAGE_TEST(doctor, outside_text_loses_its_control_characters_and_a_plugin_child_answer_is_read_as_plugin_text) {
    using jage::core::finding_text;
    JAGE_CHECK(finding_text("red\x1b[31m\x07 \xc2\x9b text\x7f") == "red[31m  text");
    JAGE_CHECK(finding_text("\xc3\xa4\xc3\xa4\xc3\xa4", 5) == "\xc3\xa4\xc3\xa4");
    JAGE_CHECK(finding_text("a\xff\xc3" "b") == "ab");
    namespace d = jage::build::doctor;
    std::vector<Finding> out;
    std::string problem;
    JAGE_CHECK(d::probe_answer("parcel", R"({"findings": [{"id": "platform.parcel.sealer", "severity": "ok", "summary": "sealer\u001b[0m", "detail": "", "fix": ""}]})", out, problem));
    JAGE_CHECK(out.size() == 1 && out[0].summary == "sealer[0m" && !out[0].runnable);
    out.clear();
    JAGE_CHECK(!d::probe_answer("parcel", "a crash dump", out, problem) && problem.find("no {\"findings\"") != std::string::npos && out.empty());
    JAGE_CHECK(!d::probe_answer("parcel", R"({"findings": [{"id": "install.engine", "severity": "ok"}]})", out, problem) && problem.find("platform.parcel.<name>") != std::string::npos);
    JAGE_CHECK(!d::probe_answer("parcel", R"({"findings": [{"id": "platform.parcel.a", "severity": "ok"}, {"id": "platform.parcel.a", "severity": "ok"}]})", out, problem) &&
               problem == "the id platform.parcel.a twice" && out.empty());
}

// The doctor and the platform hold one list: each secret variable the engine reads is withheld from every other program and empty for a plug-in's child.
JAGE_TEST(doctor, a_plugin_child_gets_every_secret_variable_of_the_engine_empty) {
    namespace d = jage::build::doctor;
    namespace p = jage::platform;
    const std::string set[] = {"PATH", "STORE_PASS", "JAGE_PACK_KEY_MAIN", "JAGE_CONTROL_TOKEN"};
    const std::vector<std::string> withheld = d::withheld_variables(set);
    const auto times = [&](std::string_view name) { return std::count(withheld.begin(), withheld.end(), name); };
    for (const std::string_view name : p::secret_variables()) {
        if (times(name) != 1 || !p::is_secret_variable(name)) std::printf("    %.*s\n", static_cast<int>(name.size()), name.data());
        JAGE_CHECK(times(name) == 1 && p::is_secret_variable(name));
    }
    for (const std::string_view name : {"BUTLER_API_KEY", "JAGE_ACCOUNT_PASSWORD", "JAGE_ADMIN_TOKEN", "JAGE_BUILD_SIGNING_KEY", "JAGE_CACHE_TLS_PASSWORD", "JAGE_CACHE_TOKEN", "JAGE_CONTROL_TOKEN",
                                        "JAGE_EXPORT_SIGNING_KEY", "JAGE_FEED_TLS_PASSWORD", "JAGE_FEED_TOKEN", "JAGE_INSTANCE_CREDENTIAL",
                                        "JAGE_PACKAGE_SIGNING_KEY", "JAGE_S3_ACCESS_KEY", "JAGE_S3_SECRET_KEY", "JAGE_S3_SESSION_TOKEN", "JAGE_TOKEN_KEY", "JAGE_ZONE_PEER_TOKEN", "JAGE_ZONE_REPORT_TOKEN"}) {
        const auto list = p::secret_variables();
        if (std::find(list.begin(), list.end(), name) == list.end()) std::printf("    not on the list: %.*s\n", static_cast<int>(name.size()), name.data());
        JAGE_CHECK(std::find(list.begin(), list.end(), name) != list.end());
    }
    JAGE_CHECK(times("JAGE_EXPORT_TOKEN") == 1 && times("JAGE_TOKEN_KEY_ID") == 1 && times("STORE_PASS") == 1 && times("JAGE_PACK_KEY_MAIN") == 1 && times("PATH") == 0);
}

JAGE_TEST(doctor, a_machine_whose_graphics_driver_is_missing_is_an_error_in_the_words_of_the_player) {
    const auto* check = jage::core::find_doctor_check("graphics");
    JAGE_CHECK(check != nullptr);
    if (check == nullptr) return;
    constexpr const char* kHide = "JAGE_RHI_NO_NATIVE_DEVICE";
    std::string had, told;
    const bool was_set = jage::platform::get_env(kHide, had);
    JAGE_CHECK(jage::platform::set_env(kHide, "1"));
    std::vector<Finding> found;
    check->check({}, found);
    const auto device = jage::rhi::create_device(jage::rhi::DeviceDesc{});
    // a release build of the engine does not hide its device
    const bool missing = device == nullptr || device->capabilities().backend == jage::rhi::Backend::Null;
    if (missing) told = jage::rhi::no_native_device_message();
    JAGE_CHECK(was_set ? jage::platform::set_env(kHide, had) : jage::platform::unset_env(kHide));
    const Finding* f = find(found, "graphics.device");
    JAGE_CHECK(f != nullptr);
    if (f == nullptr || !missing) return;
    std::printf("    %s\n    %s\n", f->summary.c_str(), f->detail.c_str());
    JAGE_CHECK(f->severity == Severity::Error && f->detail == told && !f->fix.empty());
}

JAGE_TEST(doctor, graphics_disk_and_paths_report_each_failure_with_its_fix) {
    namespace d = jage::build::doctor;
    d::GraphicsAnswer none;
    none.backend = "vulkan";
    none.error = "vkCreateInstance failed: VK_ERROR_INCOMPATIBLE_DRIVER";
    Finding f = d::graphics_finding(none);
    JAGE_CHECK(f.id == "graphics.device" && f.severity == Severity::Error && f.summary == "no graphics device of the vulkan backend" && f.detail == none.error &&
               f.fix.find("jage rhi-info") != std::string::npos);
    d::GraphicsAnswer software;
    software.made = software.software = true;
    software.device = "llvmpipe (vulkan, class vk13)";
    f = d::graphics_finding(software);
    JAGE_CHECK(f.severity == Severity::Warning && f.summary.find("llvmpipe") != std::string::npos && f.fix == "install the GPU's driver");
    constexpr std::uint64_t gib = 1024ull * 1024 * 1024;
    f = d::disk_space_finding("disk.home", "export home", "/home/dev/jage", true, gib + gib / 2);
    JAGE_CHECK(f.severity == Severity::Error && f.summary == "1.5 GiB free for the export home" && f.fix.find("full disk") != std::string::npos);
    f = d::disk_space_finding("disk.project", "project", "/work/game", true, 5 * gib);
    JAGE_CHECK(f.id == "disk.project" && f.severity == Severity::Warning && f.fix.find("several GiB") != std::string::npos);
    JAGE_CHECK(d::disk_space_finding("disk.home", "export home", "/home/dev/jage", true, 40 * gib).severity == Severity::Ok);
    f = d::disk_space_finding("disk.home", "export home", "/nowhere", false, 0);
    JAGE_CHECK(f.severity == Severity::Warning && f.summary.find("does not read") != std::string::npos && !f.fix.empty());
    const std::string at_limit = "C:/" + std::string(256, 'a') + "/b";
    f = d::path_length_finding(at_limit);
    JAGE_CHECK(f.id == "paths.length" && f.severity == Severity::Warning && f.summary.find("261 characters") != std::string::npos && f.fix.find("LongPathsEnabled") != std::string::npos);
    JAGE_CHECK(d::path_length_finding("C:/" + std::string(256, 'a')).severity == Severity::Ok);
}

// install.engine reads a file again only when it changed since it was hashed: the cache of verified files, which no row with another hash fools
JAGE_TEST(doctor, the_running_engine_is_hashed_again_only_where_a_file_changed_since_its_verification) {
    namespace p = jage::platform;
    namespace b = jage::build;
    p::ScopedTempDir dir("doctor-verified");
    const std::string folder = dir.child("engine"), cache = dir.child("cache/engine-verified/0123456789ab.json");
    const auto put = [&](const std::string& rel, const std::string& text) { return p::write_text(p::join(folder, rel), text); };
    const auto sha = [](const std::string& text) { return b::detail::hash_hex(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())); };
    JAGE_CHECK(p::create_directories(p::join(folder, "bin")) && put("bin/jage", "abc") && put("bin/tool", "12345") && put("bin/lib", "library"));
    b::ExportManifest m;
    m.components = {"engine"};
    m.files = {{"engine/bin/lib", 7, sha("library"), "engine", false}, {"engine/bin/jage", 3, sha("abc"), "engine", true}, {"engine/bin/tool", 5, sha("12345"), "engine", false}};
    std::vector<std::string> components, mismatches;
    std::string error;
    b::detail::VerifyCount count;
    const auto check = [&](bool trust) {
        mismatches.clear();
        return b::detail::check_folder_cached(m, folder, "engine/", true, cache, trust, components, mismatches, count, error);
    };
    // no cache: every file hashed and its row written; then none
    JAGE_CHECK(check(true) && mismatches.empty() && count.files == 3 && count.hashed == 3 && p::exists(cache) && p::is_owner_only(cache));
    JAGE_CHECK(check(true) && mismatches.empty() && count.hashed == 0);
    // a modification time a second past the file's own: that file is read again and still matches; an edit of the same size with a new time is found
    const std::string lib = p::join(folder, "bin/lib");
    p::FileIdentity was, moved;
    JAGE_CHECK(p::file_identity(lib, was) && p::set_modified_time(lib, was.modified_ns + 1'000'000'000) && p::file_identity(lib, moved));
    JAGE_CHECK(moved.modified_ns > was.modified_ns);
    JAGE_CHECK(check(true));
    JAGE_CHECK(mismatches.empty());
    JAGE_CHECK(count.hashed == 1);
    JAGE_CHECK(check(true) && count.hashed == 0);
    JAGE_CHECK(put("bin/tool", "54321") && check(true) && count.hashed == 1 && (mismatches == std::vector<std::string>{"engine/bin/tool does not match the manifest"}));
    JAGE_CHECK(put("bin/tool", "12345") && check(true) && mismatches.empty() && count.hashed == 1);
    // a row whose hash is not the manifest's is no row
    std::string text;
    JAGE_CHECK(p::read_text(cache, text) && text.find(sha("abc")) != std::string::npos);
    const std::size_t at = text.find(sha("abc"));
    text.replace(at, 64, sha("abd"));
    JAGE_CHECK(p::remove_file(cache) && p::create_private(cache, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())));
    JAGE_CHECK(check(true) && mismatches.empty() && count.hashed == 1);
    // jage engine verify's form hashes every file
    JAGE_CHECK(check(false) && mismatches.empty() && count.hashed == 3);
#if !defined(_WIN32)
    // a cache in a folder others may write to is not read
    JAGE_CHECK(::chmod(dir.child("cache/engine-verified").c_str(), 0777) == 0 && check(true) && count.hashed == 3);
    JAGE_CHECK(::chmod(dir.child("cache/engine-verified").c_str(), 0700) == 0);
#endif
}

// the iPhoneOS SDK of the selected Xcode's folder answers without xcodebuild -showsdks, which the folder lacking one still asks
JAGE_TEST(doctor, the_ios_sdk_is_read_from_the_selected_xcode_before_xcodebuild_is_asked) {
    namespace p = jage::platform;
    p::ScopedTempDir dir("doctor-xcode");
    const std::string developer = p::join(dir.path(), "Xcode.app/Contents/Developer"), sdk = p::join(developer, "Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS27.2.sdk");
    JAGE_CHECK(p::create_directories(sdk) && p::write_text(p::join(sdk, "SDKSettings.json"), R"({"CanonicalName": "iphoneos27.2", "Version": "27.2"})"));
    StandIn s;
    xcode_ready(s);
    s.answer("/usr/bin/xcode-select -p", 0, developer + "\n");
    m::AppleProbe probe;
    probe.call = s.call();
    probe.mac_host = true;
    probe.sdk_folders = true;
    std::vector<Finding> out;
    m::check_ios(probe, {}, out);
    JAGE_CHECK(find(out, "ios-platform") != nullptr && find(out, "ios-platform")->summary == "iOS SDK 27.2");
    JAGE_CHECK(std::find(s.calls.begin(), s.calls.end(), "/usr/bin/xcodebuild -showsdks -json") == s.calls.end());
    // an SDK below the minimum in the folder: xcodebuild's list decides
    JAGE_CHECK(p::write_text(p::join(sdk, "SDKSettings.json"), R"({"Version": "12.0"})"));
    s.calls.clear();
    out.clear();
    m::check_ios(probe, {}, out);
    JAGE_CHECK(std::find(s.calls.begin(), s.calls.end(), "/usr/bin/xcodebuild -showsdks -json") != s.calls.end() && find(out, "ios-platform")->summary == "iOS SDK 27.2");
}
