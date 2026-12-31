// `jage doctor`: the findings of every check for this machine, the platforms and a project, and the fix of a runnable one (manual 01, "jage doctor").
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#if defined(__linux__)
#include <sys/prctl.h>
#endif

#include "doctor_checks.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/core/command.hpp"
#include "jage/core/doctor.hpp"
#include "jage/core/json.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

// `done`: what a --fix did, a member of its own under --json
void print_findings(const std::vector<Finding>& findings, const std::string& done, bool json) {
    if (json) {
        Array list;
        for (const Finding& f : findings) list.push_back(core::finding_json(f));
        Object o;
        if (!done.empty()) o.emplace_back("done", Value(done));
        o.emplace_back("findings", Value(std::move(list)));
        std::printf("%s", core::json::write(Value(std::move(o))).c_str());
        return;
    }
    for (const Finding& f : findings) {
        std::printf("%-7s %s: %s\n", std::string(core::severity_name(f.severity)).c_str(), f.id.c_str(), f.summary.c_str());
        if (f.severity == Finding::Severity::Ok) continue;
        if (!f.detail.empty()) std::printf("        %s\n", f.detail.c_str());
        if (!f.fix.empty()) std::printf("        fix: %s%s\n", f.fix.c_str(), f.runnable ? (" (jage doctor --fix " + f.id + ")").c_str() : "");
    }
}

int cmd_doctor(std::span<const std::string_view> args) {
    std::vector<std::string> platforms;
    std::string project, fix, probe;
    bool json = false, offline = false, list = false, times = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--platform" && v) platforms.emplace_back(args[++i]);
        else if (a == "--project" && v) project = std::string(args[++i]);
        else if (a == "--fix" && v) fix = std::string(args[++i]);
        else if (a == "--probe-plugin" && v) probe = std::string(args[++i]);
        else if (a == "--list-checks") list = true;
        else if (a == "--times") times = true;
        else if (a == "--offline") offline = true;
        else if (a == "--json") json = true;
        else {
            std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data());
            std::fputs(core::usage_text(*core::find_command("doctor")).c_str(), stdout);
            return 2;
        }
    }
    if (times && (json || !fix.empty() || list)) {
        std::printf("--times goes with the text form of a run, not with --json, --fix or --list-checks\n");
        std::fputs(core::usage_text(*core::find_command("doctor")).c_str(), stdout);
        return 2;
    }
    if (list) {
        for (const core::DoctorCheck& c : core::doctor_checks()) std::printf("%.*s\n", static_cast<int>(c.id.size()), c.id.data());
        return 0;
    }
    const core::DoctorScope scope = doctor_scope(platforms, project, offline);
    // the child of one exporter plug-in's check: the plug-in loads here, and the parent reads this one JSON value
    if (!probe.empty()) {
#if defined(__linux__)
        (void)::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);  // no core dump holds the answer pipe open after a crash
#endif
        std::printf("%s", core::json::write_line(doctor::probe_plugin(scope, probe)).c_str());
        return 0;
    }
    std::string done;
    if (!fix.empty()) {
        std::string error;
        if (!core::run_doctor_fix(scope, fix, done, error)) { std::printf("doctor --fix %s failed: %s\n", fix.c_str(), error.c_str()); return 1; }
        if (!json) std::printf("%s\n", done.c_str());
    }
    std::vector<Finding> findings;
    std::vector<core::CheckTime> took;
    core::run_doctor(scope, findings, times ? &took : nullptr);
    print_findings(findings, done, json);
    // the wall time of each check, after the findings
    for (const core::CheckTime& t : took)
        std::printf("time    %.*s: %lld.%03lld ms\n", static_cast<int>(t.id.size()), t.id.data(), static_cast<long long>(t.microseconds / 1000),
                     static_cast<long long>(t.microseconds % 1000));
    if (json) return 0;
    for (const Finding& f : findings)
        if (f.severity == Finding::Severity::Error) return 1;
    return 0;
}

}  // namespace
}  // namespace jage::build

JAGE_COMMAND("doctor", "build",
             "what this machine needs for the engine, each platform and a project: one finding per check (ok, warning or error) with its fix, the running engine, export packages and feeds, "
             "the expiry of feed access files, the C# toolchain, the graphics device, each platform's tools and signing identities, paths, disk and the project; without --platform every platform this engine builds, where what a platform lacks is a warning; "
             "--fix runs the fix of a runnable finding, then checks again; text exits 1 when a finding is an error, --json exits 0 whenever it printed the findings",
             "[--platform <platform>]... [--project <dir>] [--offline] [--fix <finding id>] [--json] [--times] | --list-checks | --probe-plugin <platform> [--project <dir>] (internal: the child jage doctor runs "
             "for one exporter plug-in's check)", &jage::build::cmd_doctor, None,
             {.values = "platform fix probe-plugin", .paths = "project", .flags = "offline json times list-checks"});
