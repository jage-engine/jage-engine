// jage doctor's checks of this machine: the running engine, export packages and feeds, feed tokens, the C# toolchain, the graphics device, each platform's tools and
// signatures, paths, disk and the project (manual 01, "jage doctor").
#include <algorithm>
#include <cstdint>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/build/editor_packages.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/http.hpp"
#include "jage/assets/packages.hpp"
#include "jage/build/codesign.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/build/engine_selection.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/export_lookup.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/feed.hpp"
#include "doctor_checks.hpp"
#include "exporter_plugin.hpp"
#include "package_internal.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/build/tool_home.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/doctor.hpp"
#include "jage/core/engine_pin.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/tls.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scripting/host.hpp"

namespace jage::build {
namespace {

using core::DoctorScope;
using Severity = Finding::Severity;

constexpr std::uint64_t kGiB = 1024ull * 1024 * 1024;
constexpr std::uint64_t kDiskError = 2 * kGiB, kDiskWarning = 10 * kGiB;
constexpr std::size_t kWindowsPathLimit = 260;
constexpr std::int64_t kTokenWarningSeconds = 14 * 24 * 3600;
constexpr std::int64_t kPluginProbeSeconds = 5;
constexpr std::size_t kMaxProbeAnswerBytes = 1 << 20;

Finding make(std::string id, Severity severity, std::string summary, std::string detail = {}, std::string fix = {}, bool runnable = false) {
    Finding f;
    f.id = std::move(id);
    f.severity = severity;
    f.summary = std::move(summary);
    f.detail = std::move(detail);
    f.fix = std::move(fix);
    f.runnable = runnable;
    return f;
}

std::string gib(std::uint64_t bytes) {
    const std::uint64_t tenths = bytes * 10 / kGiB;
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " GiB";
}

// the runtime.json of the platform's installed export package, an empty object without one
core::json::Value installed_runtime_json(const std::string& home, std::string_view platform_name) {
    InstalledExport x;
    bool found = false;
    std::string error, text;
    core::json::Value v;
    core::json::ParseError perr;
    if (installed_runtime(home, platform_name, x, found, error) && platform::read_text(platform::join(x.runtime, "runtime.json"), text) && core::json::parse(text, v, perr) &&
        v.type() == core::json::Type::Object)
        return v;
    return core::json::Value(core::json::Object{});
}

std::string utc_text(std::int64_t seconds) {
    constexpr std::int64_t kMaxSeconds = 9000000000LL;  // the year 2255: the nanoseconds below do not overflow
    char buf[21];
    platform::format_utc(std::clamp(seconds, -kMaxSeconds, kMaxSeconds) * 1000000000LL, buf);
    return buf;
}

bool in_scope(const DoctorScope& s, std::string_view platform) {
    return std::any_of(s.platforms.begin(), s.platforms.end(), [&](const std::string& p) { return platform == p || platform.starts_with(p + "-"); });
}

std::string joined(const std::vector<std::string>& list, std::size_t at_most) {
    std::string out;
    for (std::size_t i = 0; i < list.size() && i < at_most; ++i) out += (i == 0 ? "" : "; ") + list[i];
    return out;
}

bool same_path(std::string_view a, std::string_view b) noexcept {
#if defined(_WIN32)
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [&](char x, char y) { return lower(x) == lower(y); });
#else
    return a == b;
#endif
}

// install: the engine this jage runs from, the engines of the home and its current one, the jage a terminal starts
void check_install(const DoctorScope& s, std::vector<Finding>& out) {
    InstalledEngine engine;
    std::vector<std::string> mismatches;
    bool packaged = false;
    std::string error;
    std::size_t hashed = 0, files = 0;
    const std::string app = engine_app(engine_root_directory());
    // through the cache of verified files: only a file that changed since it was hashed is read again
    if (!check_running_engine(engine, mismatches, packaged, hashed, files, error)) out.push_back(make("install.engine", Severity::Error, "the running engine does not verify", error, app.empty() ? "jage engine verify names what differs" : detail::app_repair(app)));
    else if (!packaged) out.push_back(make("install.engine", Severity::Ok, engine_in_build_tree() ? "runs from a build tree" : "runs from an uninstalled engine folder", engine_root_directory()));
    else if (!mismatches.empty())
        out.push_back(make("install.engine", Severity::Error, std::to_string(mismatches.size()) + " files of the running engine differ from its signed manifest", joined(mismatches, 5),
                           detail::repair_advice(detail::package_home(s.home), engine, mismatches)));
    else if (!engine.app.empty())
        out.push_back(make("install.engine", Severity::Ok, "engine " + engine.manifest.engine_version + "+" + engine.manifest.engine_commit + " verifies by its app's signature", engine.app + ", signed by " + engine.signing));
    else
        out.push_back(make("install.engine", Severity::Ok, "engine " + engine.manifest.engine_version + "+" + engine.manifest.engine_commit + " verifies",
                           engine.folder + "; " + std::to_string(hashed) + " of " + std::to_string(files) +
                               " files hashed, the others unchanged since they were hashed; a same-size edit that leaves size, times and identity as the row has them (within one tick of a coarse file system clock, or by this user, who may write the cache) is jage engine verify's to find"));
    if (packaged) {
        std::vector<std::string> lacking;
        std::uint64_t bytes = 0;
        for (const EnginePart& p : engine_parts(engine)) {
            if (p.installed) continue;
            lacking.push_back(p.name + " (" + std::string(engine_part_purpose(p.name)) + ", " + download_size(p.download) + ")");
            bytes += p.download;
        }
        out.push_back(lacking.empty() ? make("install.parts", Severity::Ok, "the engine holds all its parts", engine.folder)
                                      : make("install.parts", Severity::Ok, std::to_string(lacking.size()) + " parts are fetched when something needs them, " + download_size(bytes) + " in all", joined(lacking, lacking.size()),
                                             "before work without a network: jage engine part install <part>"));
    }
    if (const platform::TlsMissing lack = platform::tls_missing(); lack.any())
        out.push_back(make("install.downloads", Severity::Warning, "engine packages, exports, packages and tools do not download over https: " + lack.what,
                           "files fetched with a browser install without it (manual chapter 28, \"Downloads on Linux\")", lack.fix));
    else if (const std::string library = platform::tls_library(); !library.empty())
        out.push_back(make("install.downloads", Severity::Ok, "downloads over https use the system's " + library, {}));
    std::vector<InstalledEngine> engines;
    std::vector<std::string> problems;
    if (!list_engines(s.home, engines, problems, error)) out.push_back(make("install.engines", Severity::Error, "the installed engines do not read", error, "check the folder JAGE_EXPORT_HOME names"));
    else {
        if (!problems.empty())
            out.push_back(make("install.engines", Severity::Warning, std::to_string(problems.size()) + " installed engines do not read", joined(problems, 5),
                               "jage engine remove <commit>, or install it again: jage engine install --commit <commit>"));
        else out.push_back(make("install.engines", Severity::Ok, std::to_string(engines.size()) + " engines installed in the home", s.home));
        const auto current = std::find_if(engines.begin(), engines.end(), [](const InstalledEngine& e) { return e.current; });
        if (engines.empty()) out.push_back(make("install.current", Severity::Ok, "no engine is installed in the home, so none is current", s.home));
        else if (std::string folder, refused; current == engines.end() && !current_engine_folder(s.home, folder, refused))
            out.push_back(make("install.current", Severity::Warning, "the selection of the current engine is refused", refused, "jage engine use <commit>"));
        else if (current == engines.end()) out.push_back(make("install.current", Severity::Warning, "no installed engine is current", s.home, "jage engine use <commit>"));
        else out.push_back(make("install.current", Severity::Ok, "the current engine is " + current->manifest.engine_version + "+" + current->manifest.engine_commit, current->folder));
    }
    out.push_back(doctor::install_launcher_finding(s.home));
    std::string path;
    (void)platform::get_env("PATH", path);
    out.push_back(doctor::install_path_finding(path, platform::executable_path()));
}

// exports: the configured feeds, then each platform's runtime, from the engine itself or an export package
void check_exports(const DoctorScope& s, std::vector<Finding>& out) {
    std::vector<FeedSource> sources;
    std::string error, ignored;
    PlayerList own;
    const bool lists_players = own_player_list(own, ignored) && !own.players.empty();
    if (s.offline) out.push_back(make("exports.feeds", Severity::Ok, "no feed read: --offline"));
    else if (!read_feed_sources(s.home, sources, error)) out.push_back(make("exports.feeds", Severity::Error, "the configured feeds do not read", error, "jage export feeds list"));
    else if (sources.empty() && lists_players)
        out.push_back(make("exports.feeds", Severity::Ok, "no feed is configured: the release of this engine has the players of other platforms"));
    else if (sources.empty())
        out.push_back(make("exports.feeds", Severity::Warning, "no feed is configured: a platform without the engine's own runtime gets none", s.home, "jage export feeds add <name> <folder or URL>"));
    else {
        std::vector<std::string> names;
        for (const FeedSource& f : sources) names.push_back(f.name.empty() ? f.location : f.name);
        out.push_back(make("exports.feeds", Severity::Ok, std::to_string(sources.size()) + " feeds configured", joined(names, names.size())));
    }
    std::vector<PlatformState> rows;
    std::vector<std::string> problems;
    if (!platform_states(s.home, sources, {}, rows, problems, error, android::project_abis(s.project))) { out.push_back(make("exports.home", Severity::Error, "the export home does not read", error, "check the folder JAGE_EXPORT_HOME names")); return; }
    doctor::export_findings(s, !sources.empty(), rows, problems, out);
}

bool fix_exports(const DoctorScope& s, std::string_view id, std::string& done, std::string& error) {
    const std::string platform(id.substr(id.find('.') + 1));
    InstalledExport x;
    std::vector<InstalledExport> own;
    bool listed = false;
    if (install_listed_players(s.home, platform, android::project_abis(s.project), own, listed, error)) x = own.back();
    else if (listed || !install_export_from_feeds(s.home, platform, {}, x, error)) return false;
    done = "installed the export package " + x.manifest.platform + " " + x.manifest.engine_version + "+" + x.manifest.engine_commit + " in " + x.folder;
    return true;
}

// dotnet: the engine's C# toolchain with the .NET SDK of its pin
void check_dotnet(const DoctorScope&, std::vector<Finding>& out) {
    scripting::Toolchain t;
    std::string error;
    if (scripting::find_toolchain(t, error)) out.push_back(make("dotnet.sdk", Severity::Ok, ".NET SDK " + t.sdk_version + (t.machine_sdk ? " of this machine" : ""), t.dotnet_home));
    else if (EnginePart part; scripting::built_with_csharp() && running_engine_lacks(kPartDotnet, part))
        out.push_back(make("dotnet.sdk", Severity::Ok, "the .NET SDK comes with the first C# this engine compiles, a download of " + download_size(part.download), "no .NET SDK " + t.pinned_sdk + " or a later patch of it is on this machine",
                           "before work without a network: jage engine part install dotnet"));
    else if (!scripting::built_with_csharp()) out.push_back(make("dotnet.sdk", Severity::Ok, "this engine was built without C#", error));
    else out.push_back(make("dotnet.sdk", Severity::Error, "the engine's C# toolchain is incomplete", error, part_repair(kPartDotnet) + "; or set JAGE_DOTNET_ROOT to a .NET SDK of the pinned version"));
}

// graphics: a device of this machine's own backend, as jage rhi-info makes it
void check_graphics(const DoctorScope&, std::vector<Finding>& out) {
    const core::ThreadErrorScope errors;
    const std::unique_ptr<rhi::Device> dev = rhi::create_device(rhi::DeviceDesc{});
    doctor::GraphicsAnswer a;
    a.backend = rhi::backend_name(rhi::native_backend());
    // where no driver answers, the null device stands in
    a.made = dev != nullptr && (dev->capabilities().backend != rhi::Backend::Null || rhi::native_backend() == rhi::Backend::Null);
    a.error = errors.first_error();
    if (!a.made && a.error.empty()) a.error = rhi::no_native_device_message();
    if (dev != nullptr) {
        const rhi::Capabilities& c = dev->capabilities();
        a.device = c.device_name + " (" + std::string(rhi::backend_name(c.backend)) + ", class " + std::string(rhi::device_class_name(c.device_class)) + ")";
        a.software = c.software;
    }
    out.push_back(doctor::graphics_finding(a));
}

// platform: per platform, its exporter, whether C# games for it build here, and its module's checks; a platform nobody named has no error
// One platform's findings in this process: its exporter, whether C# games for it build here, and its module's or its exporter's own check.
void platform_findings(const DoctorScope& s, const std::string& p, std::vector<Finding>& out) {
    const bool code = !s.project.empty() && scripting::project_has_code(s.project);
    const std::string prefix = "platform." + p + ".";
    std::string error;
    const Exporter* e = exporter_for(p, error);
    if (e == nullptr) {
        out.push_back(make(prefix + "exporter", Severity::Error, "this engine builds no " + p, error, "jage export available lists what the configured feeds offer"));
        return;
    }
    const std::string display(e->display_name());
    if (s.project.empty() || code) {
        if (p == "web")
            out.push_back(make(prefix + "csharp", code ? Severity::Error : Severity::Warning, e->csharp_refused(host_platform()), {},
                               "link the C++ game with JAGE_WEB_GAME when building the web-game runtime"));
        else if (const std::string refused = native_client_refused(*e, host_platform()); !refused.empty() && ships_il_client(*e))
            out.push_back(make(prefix + "csharp", Severity::Warning, "a C# game for " + display + " builds on this machine as a test build only", refused,
                               "jage build --platform " + p + " --development --coreclr here, the release build on the system the detail names"));
        else if (!refused.empty())
            out.push_back(make(prefix + "csharp", code ? Severity::Error : Severity::Warning, "a C# game for " + display + " does not build on this machine", refused,
                               "build the C# game for " + display + " on the system the detail names, or ship its game code as a C++ module"));
        else out.push_back(make(prefix + "csharp", Severity::Ok, "a C# game for " + display + " can be built on this system, with the tools below"));
    }
    const PlatformModule* m = find_platform_module(p);
    std::vector<Finding> found;
    if (m != nullptr) m->check(s.home, s.project, found);
    else if (!e->probe_host(installed_runtime_json(s.home, p), found)) {
        out.push_back(make(prefix + "tools", Severity::Ok, display + " has no check of this machine's tools: no check",
                           detail::plugin_exporter(p) ? "its exporter plug-in implements no probe_host (interface version 1, or 2 without the hook)" : std::string()));
        return;
    }
    for (Finding& f : found) {
        f.id = prefix + f.id;
        out.push_back(std::move(f));
    }
}

// The module of the platform's exporter plug-in for this host, when the platform's exporter is a plug-in; empty for an exporter of the engine.
std::string plugin_module(const DoctorScope& s, const std::string& p) {
    if (find_exporter(p) != nullptr && !detail::plugin_exporter(p)) return {};
    InstalledExport x;
    bool found = false;
    std::string error;
    if (!installed_runtime(s.home, p, x, found, error)) return {};
    for (const auto& [host, module] : x.manifest.plugins)
        if (host == host_platform()) return platform::join(x.folder, module);
    return {};
}

// A plug-in's probe in a child jage (jage doctor --probe-plugin): started with the others, read until it ends or its time is up.
struct PluginChild {
    std::string platform_name, module;
    platform::Process process;
    std::string out, err;
    bool started = false, open = false, oversized = false;
};

void check_platforms(const DoctorScope& s, std::vector<Finding>& out) {
    const std::size_t first = out.size();
    std::vector<std::vector<Finding>> per(s.platforms.size());
    std::vector<std::unique_ptr<PluginChild>> children(s.platforms.size());
    std::vector<std::pair<std::string, std::string>> env{{"JAGE_EXPORT_HOME", s.home}, {"JAGE_BATCH", "1"}};
    for (std::string& name : doctor::withheld_variables(platform::environment_names())) env.emplace_back(std::move(name), std::string());
    for (std::size_t i = 0; i < s.platforms.size(); ++i) {
        const std::string module = plugin_module(s, s.platforms[i]);
        if (module.empty()) continue;
        auto c = std::make_unique<PluginChild>();
        c->platform_name = s.platforms[i];
        c->module = module;
        std::vector<std::string_view> args{"doctor", "--probe-plugin", c->platform_name};
        if (!s.project.empty()) { args.emplace_back("--project"); args.emplace_back(s.project); }
        c->started = c->process.start(platform::ProgramClass::Engine, platform::executable_path(), args, {}, true, env, platform::ProcessTree::Whole);
        c->open = c->started;
        children[i] = std::move(c);
    }
    const std::int64_t deadline = platform::monotonic_ns() + kPluginProbeSeconds * 1000000000LL;
    // the platforms of this process side by side: their tool runs (xcrun, xcodebuild, security) wait on the disk, not on each other
    struct InProcess {
        const DoctorScope* scope = nullptr;
        const std::string* platform_name = nullptr;
        std::vector<Finding>* out = nullptr;
        platform::ThreadHandle thread;
    };
    std::vector<InProcess> runs;
    runs.reserve(s.platforms.size());
    for (std::size_t i = 0; i < s.platforms.size(); ++i)
        if (children[i] == nullptr) runs.push_back(InProcess{&s, &s.platforms[i], &per[i], {}});
    const auto run = [](void* arg) {
        auto* r = static_cast<InProcess*>(arg);
        platform_findings(*r->scope, *r->platform_name, *r->out);
    };
    for (InProcess& r : runs)
        if (!platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, run, &r, r.thread)) run(&r);
    for (InProcess& r : runs)
        if (r.thread.joinable) platform::join_thread(r.thread);
    for (bool any = true; any && platform::monotonic_ns() < deadline;) {
        any = false;
        for (const auto& c : children) {
            if (c == nullptr || !c->open) continue;
            (void)c->process.read_stderr(c->err, 0);
            if (!c->process.read(c->out, 20)) c->open = false;
            if (c->out.size() > kMaxProbeAnswerBytes) {
                c->open = false;
                c->oversized = true;
                c->process.kill();
            }
            if (c->err.size() > kMaxProbeAnswerBytes) c->err.erase(0, c->err.size() - kMaxProbeAnswerBytes);
            any = any || c->open;
        }
    }
    for (std::size_t i = 0; i < children.size(); ++i) {
        const auto& c = children[i];
        if (c == nullptr) continue;
        const std::string module = core::finding_text(c->module);
        const std::string id = "platform." + c->platform_name + ".tools", fix = "update or remove the export package of " + c->platform_name + ": jage export remove " + c->platform_name;
        if (!c->started) { per[i].push_back(make(id, Severity::Error, "the plug-in's check did not start", module, fix)); continue; }
        if (c->oversized) {
            (void)c->process.wait(2000);
            per[i].push_back(make(id, Severity::Error, "the plug-in's check answered more than " + std::to_string(kMaxProbeAnswerBytes >> 20) + " MiB and was ended", module, fix));
            continue;
        }
        if (c->open) {
            c->process.kill();
            (void)c->process.wait(2000);
            per[i].push_back(make(id, Severity::Error, "the plug-in did not answer within " + std::to_string(kPluginProbeSeconds) + " s", module, fix));
            continue;
        }
        const int code = c->process.wait(2000);
        if (!c->process.exited() || c->process.term_signal() != 0 || code != 0) {
            const std::string how = c->process.term_signal() != 0 ? "signal " + std::to_string(c->process.term_signal()) : c->process.exited() ? "exit code " + std::to_string(code) : "no exit code";
            per[i].push_back(make(id, Severity::Error, "the plug-in's check ended with " + how, module, fix));
            continue;
        }
        std::string problem;
        if (!doctor::probe_answer(c->platform_name, c->out, per[i], problem)) per[i].push_back(make(id, Severity::Error, "the plug-in's check answered nothing jage doctor reads", module + ": " + problem, fix));
    }
    for (std::vector<Finding>& list : per)
        for (Finding& f : list) out.push_back(std::move(f));
    if (!s.platforms_named)
        for (std::size_t i = first; i < out.size(); ++i)
            if (out[i].severity == Severity::Error) out[i].severity = Severity::Warning;
}

bool fix_platform(const DoctorScope& s, std::string_view id, std::string& done, std::string& error) {
    const std::string_view rest = id.substr(id.find('.') + 1);
    const std::size_t dot = rest.find('.');
    const PlatformModule* m = dot == std::string_view::npos ? nullptr : find_platform_module(rest.substr(0, dot));
    if (m == nullptr) { error = "no platform module runs " + std::string(id); return false; }
    return m->fix(ModuleFix{s.home, s.project, {}, nullptr}, rest.substr(dot + 1), done, error);
}

// signing: each platform's signing identities as the signing component lists them
void check_signing(const DoctorScope& s, std::vector<Finding>& out) {
    doctor::SigningProbe probe;
    probe.host = host_platform();
    probe.identities = &codesign::identities;
    probe.env = [](std::string_view name) {
        std::string value;
        return platform::get_env(std::string(name), value) ? value : std::string();
    };
    doctor::signing_findings(s, probe, out);
}

// feed: the expiry of each configured feed's access file, a local read whether or not --offline
void check_feed(const DoctorScope& s, std::vector<Finding>& out) {
    std::vector<FeedSource> sources;
    std::string error;
    if (!read_feed_sources(s.home, sources, error)) { out.push_back(make("feed.sources", Severity::Error, "the configured feeds do not read", error, "jage export feeds list")); return; }
    doctor::token_findings(sources, platform::wall_ns() / 1000000000LL, out);
}

// paths: the longest path below the export home against Windows' limit of 260 characters for tools that do not use extended-length paths
void longest_path(const std::string& dir, std::size_t depth, std::string& longest) {
    std::vector<platform::FileInfo> entries;
    if (depth > 32 || !platform::list_directory(dir, entries)) return;
    for (const platform::FileInfo& e : entries) {
        const std::string path = platform::join(dir, e.name);
        if (doctor::windows_path_units(path) > doctor::windows_path_units(longest)) longest = path;
        if (e.directory && !platform::is_link(path)) longest_path(path, depth + 1, longest);
    }
}

void check_paths(const DoctorScope& s, std::vector<Finding>& out) {
    if (host_platform() != "windows") {
        out.push_back(make("paths.length", Severity::Ok, "no path length limit on " + host_platform()));
        return;
    }
    std::string longest;
    longest_path(s.home, 0, longest);
    out.push_back(doctor::path_length_finding(longest));
}

// disk: the space left where packages, engines and the project's builds go
void disk_finding(std::string id, std::string_view what, std::string folder, std::vector<Finding>& out) {
    while (!folder.empty() && !platform::is_directory(folder)) {
        const std::string parent(platform::parent_path(folder));
        if (parent == folder) break;
        folder = parent;
    }
    std::uint64_t free = 0;
    const bool read = !folder.empty() && platform::free_disk_bytes(folder, free);
    out.push_back(doctor::disk_space_finding(std::move(id), what, folder, read, free));
}

void check_disk(const DoctorScope& s, std::vector<Finding>& out) {
    disk_finding("disk.home", "export home", s.home, out);
    if (!s.project.empty()) disk_finding("disk.project", "project", s.project, out);
}

// project: its project.json
void check_project(const DoctorScope& s, std::vector<Finding>& out) {
    if (s.project.empty()) return;
    const std::string file = platform::join(s.project, "project.json");
    std::string text;
    core::json::Value doc;
    core::json::ParseError perr;
    if (!platform::read_text(file, text)) { out.push_back(make("project.file", Severity::Error, "no project.json in " + s.project, file, "name a project folder: jage new <name> makes one")); return; }
    if (!core::json::parse(text, doc, perr) || doc.type() != core::json::Type::Object) {
        out.push_back(make("project.file", Severity::Error, "project.json is no JSON object", file + ": " + perr.message, "repair project.json"));
        return;
    }
    const core::json::Value* name = doc.find("name");
    out.push_back(make("project.file", Severity::Ok, "project " + (name != nullptr && name->type() == core::json::Type::String ? name->as_string() : std::string("without a name")),
                       std::string(file) + (scripting::project_has_code(s.project) ? ", C# in source/" : "")));
    if (const auto* settings = doc.find("settings"); settings && settings->find("editor_extensions")) {
        const auto tools = editor_packages(*settings, false);
        if (!tools.error.empty()) out.push_back(make("project.extensions", Severity::Error, tools.error, file, "Repair settings.editor_extensions in project.json."));
        std::string problems, fixes;
        for (const auto& r : tools.required) if (!r.problem.empty()) {
            if (!problems.empty()) { problems += ". "; fixes += " "; }
            problems += r.problem + " (" + r.purpose + ")";
            fixes += "Run " + r.install() + ".";
        }
        if (!problems.empty()) out.push_back(make("project.extensions", Severity::Error, problems, file, fixes));
        else if (tools.error.empty()) out.push_back(make("project.extensions", Severity::Ok, "The required editor packages are installed."));
    }
    core::EnginePin pin;
    std::string pin_error;
    if (!core::parse_engine_pin(doc, pin, pin_error)) {
        out.push_back(make("project.engine", Severity::Error, "project.json names its engine in a form this engine does not read", pin_error, "repair the engine member in project.json"));
        return;
    }
    const core::EnginePinCheck chk = platform::engine_pin_state(pin, "<command>", s.home);
    if (chk.state == core::EnginePinState::Unpinned) out.push_back(make("project.engine", Severity::Ok, "the project names no engine", "jage project update names this one"));
    else if (chk.allowed()) out.push_back(make("project.engine", Severity::Ok, "the project's engine " + core::engine_pin_label(pin) + " takes this one"));
    else out.push_back(make("project.engine", Severity::Error, "the project needs JAGE " + core::engine_pin_label(pin) + ", this is " + std::string(core::version_string()), chk.message, chk.fix));
    if (platform::exists(platform::join(s.project, "cache/index.json"))) {
        assets::Database db(s.project);
        db.only_reads();
        if (db.open()) {
            const auto paths = db.missing_intermediates();
            if (!paths.empty()) out.push_back(make("project.intermediates", Severity::Warning, std::to_string(paths.size()) + (paths.size() == 1 ? " asset has" : " assets have") + " missing intermediate files",
                                                  joined(paths, 5), assets::listing_command(s.project)));
        }
    }
    std::vector<assets::GamePackage> packages;
    std::string error;
    if (!assets::read_packages(s.project, packages, error)) {
        out.push_back(make("project.packages", Severity::Error, "the package closure does not read", error, "jage package restore --project " + s.project));
        return;
    }
    for (const assets::GamePackage& package : packages) {
        if (package.tool_parts.type() != core::json::Type::Object) continue;
        ModuleTable table;
        if (!package_module_table(package, table, error)) {
            out.push_back(make("package." + package.name + ".parts", Severity::Error, "the package's tool pins do not read", error));
            continue;
        }
        for (const PartState& part : part_states(table, s.home, scripting::project_has_code(s.project))) {
            const bool missing = part.state != "installed";
            out.push_back(make("package." + package.name + ".part." + part.id, missing && part.needed ? Severity::Error : Severity::Ok,
                               missing ? std::string(part.needed ? "missing " : "optional, missing ") + part.title + " " + part.version : part.title + " " + part.version + " is installed",
                               part.folder, "jage engine module install package." + package.name + " --project " + s.project));
        }
    }
}

}  // namespace

namespace doctor {

Finding install_launcher_finding(std::string_view home) {
#if defined(_WIN32)
    const std::string suffix = ".exe";
#else
    const std::string suffix;
#endif
    const std::string h = detail::package_home(home), current = platform::join(h, std::string(kEngineCurrent));
    const std::string launcher = platform::join(platform::join(current, "bin"), "jage" + suffix);
    if (platform::is_link(current)) return make("install.launcher", Severity::Warning, "the current engine is a link of an earlier engine, with no launcher", current, "jage engine use <commit>");
    std::string folder, refused;
    if (!current_engine_folder(h, folder, refused) || folder.empty()) return make("install.launcher", Severity::Ok, "no engine is current, so the launcher starts none", launcher);
    const std::string commit(platform::file_name(platform::parent_path(folder))), shipped = platform::join(platform::join(folder, "bin"), std::string(kEngineLauncher) + suffix);
    std::vector<std::uint8_t> there, want;
    if (!platform::is_regular_file(launcher) || !platform::read_file(launcher, there))
        return make("install.launcher", Severity::Warning, "no launcher in the home: a terminal finds no jage in " + std::string(platform::parent_path(launcher)), launcher, "jage engine use " + commit);
    if (!platform::read_file(shipped, want)) return make("install.launcher", Severity::Ok, "the current engine ships no launcher to compare with", launcher);
    if (there != want)
        return make("install.launcher", Severity::Warning, "the launcher differs from the one the current engine ships", launcher + " against " + shipped, "jage engine use " + commit);
    return make("install.launcher", Severity::Ok, "the launcher is the one the current engine ships", launcher);
}

Finding install_path_finding(std::string_view path_env, std::string_view self_path) {
#if defined(_WIN32)
    const char separator = ';';
    const std::string_view program = "jage.exe";
#else
    const char separator = ':';
    const std::string_view program = "jage";
#endif
    const std::string self = platform::resolved_path(self_path);
    std::string first;
    for (std::size_t at = 0; at <= path_env.size() && first.empty();) {
        const std::size_t end = std::min(path_env.find(separator, at), path_env.size());
        const std::string candidate = platform::join(path_env.substr(at, end - at), program);
        if (end > at && platform::exists(candidate) && !platform::is_directory(candidate)) first = platform::resolved_path(launched_program(candidate));
        at = end + 1;
    }
    if (first.empty()) return make("install.path", Severity::Ok, "no jage on PATH: a terminal starts this engine by its path", self);
    if (same_path(first, self)) return make("install.path", Severity::Ok, "PATH starts this engine", self);
    return make("install.path", Severity::Warning, "the jage on PATH is another engine", first + ", this one is " + self, "put " + std::string(platform::parent_path(self)) + " first on PATH");
}

void export_findings(const DoctorScope& s, bool feeds_configured, const std::vector<PlatformState>& rows, const std::vector<std::string>& problems, std::vector<Finding>& out) {
    std::vector<Finding> classes;
    for (const PlatformState& r : rows) {
        if (r.platform.empty()) {
            const std::string id = "exports.class." + r.access;
            const auto known = std::find_if(classes.begin(), classes.end(), [&](const Finding& f) { return f.id == id; });
            if (known != classes.end()) { known->detail += "; " + r.feed + ": " + r.detail; continue; }
            classes.push_back(make(id, Severity::Warning, "a feed offers the class " + r.access + ", whose key this user does not hold", r.feed + ": " + r.detail,
                                   "jage export install <platform> --key-file <the key file that came with the entitlement>"));
            continue;
        }
        if (!in_scope(s, r.platform)) continue;
        const std::string id = "exports." + r.platform;
        const std::string install = "jage export install " + r.platform;
        if (r.state == "installed" && r.access.empty()) { out.push_back(make(id, Severity::Ok, "the engine's own runtime", r.detail)); continue; }
        if (r.state == "installed") {
            InstalledExport x;
            std::vector<std::string> mismatches;
            std::string why;
            const bool verified = verify_export(s.home, r.platform, x, mismatches, why);
            if (why.empty() && !mismatches.empty()) why = std::to_string(mismatches.size()) + " files differ, the first " + mismatches.front();
            if (!verified || !mismatches.empty()) out.push_back(make(id, Severity::Error, "the installed export package does not verify", why, install, feeds_configured));
            else out.push_back(make(id, Severity::Ok, "export package " + x.manifest.engine_version + "+" + x.manifest.engine_commit + ", class " + x.manifest.access, x.folder));
        } else if (r.listed) out.push_back(make(id, Severity::Warning, "not installed: " + r.feed + " has it, " + download_size(r.size), r.file, install, !s.offline));
        else if (r.state == "available") out.push_back(make(id, Severity::Warning, "not installed: the feed " + r.feed + " offers it", r.file, install, true));
        else if (r.state == "needs-licence")
            out.push_back(make(id, Severity::Warning, "the feed " + r.feed + " offers it to licensed accounts", r.detail, "ask the engine's vendor for the licensed class, then " + install));
        else out.push_back(make(id, Severity::Warning, "no runtime: neither the engine's own nor an export package, and no configured feed offers one", r.detail,
                                "add a feed that offers " + r.platform + " (jage export feeds add <name> <folder or URL>), then " + install));
    }
    for (Finding& f : classes) out.push_back(std::move(f));
    if (!problems.empty())
        out.push_back(make("exports.problems", Severity::Warning, std::to_string(problems.size()) + " feeds or packages did not read", joined(problems, problems.size()), "jage export available names them"));
}

bool secret_name(std::string_view name) {
    std::string upper(name);
    for (char& ch : upper) ch = ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch;
    if (upper.starts_with("JAGE_PACK_KEY_")) return true;
    for (const std::string_view part : {"TOKEN", "PASS", "SECRET", "CREDENTIAL", "_KEY"})
        if (upper.find(part) != std::string::npos) return true;
    return false;
}

std::vector<std::string> withheld_variables(std::span<const std::string> set) {
    std::vector<std::string> out{"JAGE_EXPORT_TOKEN", "JAGE_TOKEN_KEY_ID"};
    for (const std::string_view name : platform::secret_variables()) out.emplace_back(name);
    for (const std::string& name : set)
        if (secret_name(name) && std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
    return out;
}

bool probe_answer(const std::string& platform_name, std::string_view answer, std::vector<Finding>& out, std::string& problem) {
    core::json::Value v;
    core::json::ParseError perr;
    const core::json::Value* list = nullptr;
    if (!core::json::parse(answer, v, perr) || v.type() != core::json::Type::Object || (list = v.find("findings")) == nullptr || list->type() != core::json::Type::Array) {
        problem = "no {\"findings\": [...]}: " + core::finding_text(answer, 200);
        return false;
    }
    if (list->as_array().size() > detail::kMaxPluginFindings + 3) { problem = std::to_string(list->as_array().size()) + " findings"; return false; }
    const std::string prefix = "platform." + platform_name + ".";
    std::vector<Finding> read;
    std::set<std::string> ids;
    for (const core::json::Value& f : list->as_array()) {
        const auto member = [&](const char* k) { const core::json::Value* m = f.type() == core::json::Type::Object ? f.find(k) : nullptr; return m != nullptr && m->type() == core::json::Type::String ? m->as_string() : std::string(); };
        const std::string id = member("id"), severity = member("severity");
        const std::string_view name = std::string_view(id).substr(std::min(id.size(), prefix.size()));
        const bool plain = id.starts_with(prefix) && !name.empty() && name.size() <= 64 &&
                           std::all_of(name.begin(), name.end(), [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-'; });
        if (!plain || (severity != "ok" && severity != "warning" && severity != "error")) { problem = "a finding without an id of " + prefix + "<name> and a severity: " + core::finding_text(core::json::write_line(f), 200); return false; }
        if (!ids.insert(id).second) { problem = "the id " + id + " twice"; return false; }
        read.push_back(make(id, severity == "ok" ? Severity::Ok : severity == "warning" ? Severity::Warning : Severity::Error, core::finding_text(member("summary")), core::finding_text(member("detail")),
                            core::finding_text(member("fix"))));
    }
    for (Finding& f : read) out.push_back(std::move(f));
    return true;
}

core::json::Value probe_plugin(const DoctorScope& s, const std::string& platform_name) {
    std::vector<Finding> found;
    platform_findings(s, platform_name, found);
    core::json::Array list;
    for (const Finding& f : found) list.push_back(core::finding_json(f));
    return core::json::Value(core::json::Object{{"findings", core::json::Value(std::move(list))}});
}

void signing_findings(const DoctorScope& s, const SigningProbe& probe, std::vector<Finding>& out) {
    struct Signed {
        std::string_view platform, display, host;
        codesign::Kind kind;
    };
    constexpr Signed kSigned[] = {{"macos", "macOS", "macos", codesign::Kind::AppleBundle},
                                  {"windows", "Windows", "windows", codesign::Kind::WindowsImage},
                                  {"android", "Android", {}, codesign::Kind::AndroidPackage}};
    const std::size_t first = out.size();
    for (const Signed& p : kSigned) {
        if (std::find(s.platforms.begin(), s.platforms.end(), p.platform) == s.platforms.end()) continue;
        const std::string id = "signing." + std::string(p.platform) + ".identity", display(p.display);
        if (!p.host.empty() && probe.host != p.host) {
            out.push_back(make(id, Severity::Ok, display + " signatures are made on " + display + ": none on this machine", "this machine is " + probe.host));
            continue;
        }
        if (p.kind == codesign::Kind::WindowsImage) {
            out.push_back(make(id, Severity::Ok, "jage build signs no Windows game; sign the built game's .exe with your own tools", "manual 28, \"Platform signatures\""));
            continue;
        }
        if (p.kind == codesign::Kind::AppleBundle) {
            const std::string notary(codesign::notary_profile_variable());
            const std::string profile = probe.env ? probe.env(notary) : std::string();
            const std::string keychain = probe.env ? probe.env(std::string(codesign::notary_keychain_variable())) : std::string();
            if (profile.empty()) out.push_back(make("signing.macos.notary", Severity::Ok, notary + " names no notary profile: nothing is notarised"));
            else out.push_back(make("signing.macos.notary", Severity::Ok, notary + " names the notary profile " + core::finding_text(profile, 256) +
                                    (keychain.empty() ? std::string() : " in keychain " + core::finding_text(keychain, 256)) + "; its credential stays in the keychain, unread"));
        }
        const std::string variable(codesign::identity_variable(p.kind));
        const std::string wanted = probe.env ? probe.env(variable) : std::string();
        const std::string shown = core::finding_text(wanted, 256);
        const std::string set_one = "set " + variable + " to the SHA-1 or the exact name of one identity (manual 28, \"Platform signatures\")";
        codesign::Request form;
        form.kind = p.kind;
        form.identity = wanted;
        std::string refused;
        // the form first, which needs no listing; the listing (a start of security) only where it answers something
        if (!wanted.empty() && !codesign::check_identity_form(form, refused)) {
            out.push_back(make(id, Severity::Error, variable + " names " + shown + ", which the signing component refuses", core::finding_text(refused), set_one));
            continue;
        }
        if (p.kind != codesign::Kind::AndroidPackage && wanted.empty() && !s.platforms_named) {
            out.push_back(make(id, Severity::Ok, variable + " names no release identity; jage doctor --platform " + std::string(p.platform) + " lists the identities of this machine"));
            continue;
        }
        std::vector<codesign::Report> all;
        std::string error;
        if (!probe.identities || !probe.identities(p.kind, all, error)) {
            out.push_back(make(id, Severity::Warning, "the " + display + " signing identities do not list", error, "manual 28, \"Platform signatures\", names what lists them"));
            continue;
        }
        if (p.kind == codesign::Kind::AndroidPackage) {
            const std::string where = all.empty() || all.front().steps.empty() ? std::string() : all.front().steps.front();
            out.push_back(make(id, Severity::Ok, "Android builds without --keystore are signed with the debug key", where));
            continue;
        }
        if (wanted == codesign::kDryRun) out.push_back(make(id, Severity::Ok, variable + " names the dry run: every step but the vendor's signature"));
        else if (wanted == codesign::kAdHoc) out.push_back(make(id, Severity::Ok, variable + " names the ad hoc signature, which only this Mac trusts"));
        else if (!wanted.empty()) {
            const std::vector<codesign::Report> hits = codesign::match_identity(all, wanted);
            if (hits.size() == 1) out.push_back(make(id, Severity::Ok, variable + " names " + core::finding_text(hits.front().signer, 256), hits.front().digest));
            else
                out.push_back(make(id, Severity::Error,
                                   variable + " names " + shown + ", which " + (hits.empty() ? std::string("no signing identity of this machine matches") : std::to_string(hits.size()) + " identities match"),
                                   std::to_string(all.size()) + " " + display + " signing identities on this machine", set_one));
        } else {
            std::size_t release = 0;
            for (const codesign::Report& r : all) release += r.signer.starts_with("Developer ID Application:") ? 1 : 0;
            const std::string what = "Developer ID Application identities";
            if (release > 0) out.push_back(make(id, Severity::Ok, std::to_string(release) + " " + what + "; " + variable + " names none, so a release signature has none to use"));
            else
                out.push_back(make(id, Severity::Warning, "no " + what + ": a release signature of " + display + " has none to use",
                                   "a build is signed ad hoc, which only this Mac trusts",
                                   "install the certificate the release is signed with, then set " + variable + " to its name or SHA-1 (manual 28, \"Platform signatures\")"));
        }
    }
    if (!s.platforms_named)
        for (std::size_t i = first; i < out.size(); ++i)
            if (out[i].severity == Severity::Error) out[i].severity = Severity::Warning;
}

void token_findings(const std::vector<FeedSource>& sources, std::int64_t now, std::vector<Finding>& out) {
    std::size_t checked = 0;
    for (const FeedSource& f : sources) {
        if (f.token_file.empty()) continue;
        ++checked;
        const std::string id = "feed." + f.name + ".token";
        const std::string renew = "ask the feed's operator for a new access file, then jage export feeds remove " + f.name + " and jage export feeds add " + f.name + " --access-file <the new file>";
        // the feed client's own read: the same refusals as every request, the token held only for this call
        std::string token, pin, error;
        FeedAccess access;
        const bool read = read_feed_token(f, now, token, pin, &access, error);
        std::fill(token.begin(), token.end(), '\0');
        // a file others may read, or a link, is fixed on this machine; an expired one or one for another feed needs a new file
        const std::string remedy = feed_token_remedy(f.token_file);
        if (!read) { out.push_back(make(id, Severity::Error, "the token file of the feed " + f.name + " is refused", core::finding_text(error), remedy.empty() ? renew : remedy)); continue; }
        if (access.feed.empty()) { out.push_back(make(id, Severity::Ok, "a token file, which names no expiry", f.token_file)); continue; }
        const std::string until = utc_text(access.expires);
        if (access.expires - now < kTokenWarningSeconds)
            out.push_back(make(id, Severity::Warning, "the access file of " + access.account + " expires on " + until + ", in " + std::to_string((access.expires - now) / 86400) + " days", f.token_file, renew));
        else out.push_back(make(id, Severity::Ok, "the access file of " + access.account + " is valid until " + until, f.token_file));
    }
    if (checked == 0) out.push_back(make("feed.tokens", Severity::Ok, "no configured feed takes a token"));
}

Finding graphics_finding(const GraphicsAnswer& a) {
    if (!a.made) return make("graphics.device", Severity::Error, "no graphics device of the " + a.backend + " backend", a.error, "update the graphics driver; jage rhi-info names the backends");
    if (a.software) return make("graphics.device", Severity::Warning, "a software rasteriser stands in for a GPU: " + a.device, {}, "install the GPU's driver");
    return make("graphics.device", Severity::Ok, a.device);
}

Finding disk_space_finding(std::string id, std::string_view what, const std::string& folder, bool read, std::uint64_t free) {
    if (!read) return make(std::move(id), Severity::Warning, "the free space of the " + std::string(what) + "'s volume does not read", folder, "check that the folder exists and can be read");
    const std::string text = gib(free) + " free for the " + std::string(what);
    if (free < kDiskError) return make(std::move(id), Severity::Error, text, folder, "free space on that volume: an install or a build stops on a full disk");
    if (free < kDiskWarning) return make(std::move(id), Severity::Warning, text, folder, "free space on that volume: a platform's tools and a build take several GiB");
    return make(std::move(id), Severity::Ok, text, folder);
}

Finding path_length_finding(const std::string& longest) {
    const std::size_t units = windows_path_units(longest);
    if (units < kWindowsPathLimit) return make("paths.length", Severity::Ok, "the longest path below the export home has " + std::to_string(units) + " characters", longest);
    return make("paths.length", Severity::Warning, "a path below the export home has " + std::to_string(units) + " characters, past the 260 tools without long paths read", longest,
                "a shorter JAGE_EXPORT_HOME, or LongPathsEnabled on this machine (an administrator sets it)");
}

std::size_t windows_path_units(std::string_view utf8) noexcept {
    std::size_t units = 0;
    for (const char c : utf8) {
        const auto b = static_cast<unsigned char>(c);
        if ((b & 0xC0) != 0x80) ++units;      // a lead byte starts a code point
        if ((b & 0xF8) == 0xF0) ++units;      // past U+FFFF: a surrogate pair
    }
    return units;
}

}  // namespace doctor

JAGE_DOCTOR_CHECK("disk", "build", &check_disk, nullptr);
JAGE_DOCTOR_CHECK("dotnet", "build", &check_dotnet, nullptr);
JAGE_DOCTOR_CHECK("exports", "build", &check_exports, &fix_exports);
JAGE_DOCTOR_CHECK("feed", "build", &check_feed, nullptr);
JAGE_DOCTOR_CHECK("graphics", "build", &check_graphics, nullptr);
JAGE_DOCTOR_CHECK("install", "build", &check_install, nullptr);
JAGE_DOCTOR_CHECK("paths", "build", &check_paths, nullptr);
JAGE_DOCTOR_CHECK("platform", "build", &check_platforms, &fix_platform);
JAGE_DOCTOR_CHECK("project", "build", &check_project, nullptr);
JAGE_DOCTOR_CHECK("signing", "build", &check_signing, nullptr);

}  // namespace jage::build
