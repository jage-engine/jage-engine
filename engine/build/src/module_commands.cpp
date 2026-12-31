// jage engine module: the platform modules' tools in the tool home (manual 28, "Platform modules"); the MCP tool cli.engine is its twin.
#include <algorithm>
#include <cstdio>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jage/build/export_install.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/build/tool_home.hpp"
#include "jage/assets/packages.hpp"
#include "jage/core/command.hpp"
#include "jage/core/doctor.hpp"
#include "jage/core/json.hpp"
#include "jage/core/progress.hpp"
#include "jage/platform/file.hpp"
#include "jage/scripting/host.hpp"

namespace jage::build {

int cmd_engine_module(std::span<const std::string_view> args);

namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;
using Severity = Finding::Severity;

int usage() {
    std::fputs(core::usage_text(*core::find_command("engine")).c_str(), stdout);
    return 2;
}

int unknown(std::string_view a) {
    std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data());
    return usage();
}

std::string module_names() {
    std::string s;
    for (const PlatformModuleEntry& e : platform_module_registry.all()) s += (s.empty() ? "" : ", ") + std::string(e.platform);
    return s;
}

// The table of a named platform's module; false after printing the refusal.
bool table_of(std::string_view platform, std::string_view project, ModuleTable& table, std::string* refusal = nullptr) {
    const PlatformModule* m = find_platform_module(platform);
    std::string error;
    if (platform.starts_with("package.")) {
        std::vector<assets::GamePackage> packages;
        if (project.empty()) error = "a package tool module needs --project <dir>";
        else if (!assets::read_packages(project, packages, error)) error = "the project's packages do not read: " + error;
        else {
            const auto found = std::ranges::find(packages, platform.substr(8), &assets::GamePackage::name);
            if (found == packages.end() || found->tool_parts.type() != core::json::Type::Object) error = "the project's closure has no tool module " + std::string(platform);
            else if (!package_module_table(*found, table, error)) error = "the " + std::string(platform) + " module's pins do not read: " + error;
        }
    } else if (m == nullptr) error = "this engine has no module for " + std::string(platform) + "; its modules: " + module_names();
    else if (!module_table(*m, table, error)) error = "the " + std::string(platform) + " module's pins do not read: " + error;
    if (error.empty()) return true;
    if (refusal != nullptr) { *refusal = std::move(error); return false; }
    std::printf("%s\n", error.c_str());
    return false;
}

void print_findings(const std::vector<Finding>& findings) {
    for (const Finding& f : findings) {
        std::printf("  %-7s %s: %s\n", std::string(core::severity_name(f.severity)).c_str(), f.id.c_str(), f.summary.c_str());
        if (f.severity == Severity::Ok) continue;
        if (!f.detail.empty()) std::printf("          %s\n", f.detail.c_str());
        if (!f.fix.empty()) std::printf("          fix: %s\n", f.fix.c_str());
    }
}

Array findings_json(const std::vector<Finding>& findings) {
    Array a;
    for (const Finding& f : findings) a.push_back(core::finding_json(f));
    return a;
}

struct ModuleRow {
    std::string platform, runtime_state, state, source, where;
    std::uint64_t bytes = 0;
    std::vector<PartState> parts;
    std::vector<Finding> findings;
};

ModuleRow module_row(const PlatformModule* m, const ModuleTable& table, const std::string& home, const std::string& project, bool csharp, const std::vector<PlatformState>& runtimes) {
    ModuleRow r;
    r.platform = table.platform;
    const auto rt = std::find_if(runtimes.begin(), runtimes.end(), [&](const PlatformState& s) { return s.platform == r.platform; });
    r.runtime_state = m == nullptr ? "not applicable" : rt != runtimes.end() && rt->state == "installed" ? "installed" : "missing";
    r.parts = part_states(table, home, csharp);
    if (m != nullptr) {
        m->check(home, project, r.findings);
        for (Finding& f : r.findings) f.id = "platform." + r.platform + "." + f.id;
    }
    bool missing = false, update = false, any_installed = false, all_external = true;
    for (const PartState& p : r.parts) {
        if (p.state == "installed" || p.state == "external" || p.state == "update") { r.bytes += p.bytes; any_installed = any_installed || p.state != "update"; }
        if (!p.needed) continue;
        missing = missing || p.state == "missing" || p.state == "broken";
        update = update || p.state == "update";
        all_external = all_external && p.state == "external";
    }
    if (r.parts.empty()) {
        r.source = "environment";
        r.state = std::any_of(r.findings.begin(), r.findings.end(), [](const Finding& f) { return f.severity == Severity::Error; }) ? "missing" : "ready";
        return r;
    }
    r.source = m == nullptr ? "package" : "module";
    if (m != nullptr && (missing || update) && !any_installed && m->environment_ready(csharp, r.where)) {
        r.source = "environment";
        r.state = "ready";
    } else if (missing) r.state = "missing";
    else if (update) r.state = "update";
    else r.state = all_external ? "external" : "ready";
    return r;
}

Value part_json(const PartState& p) {
    return Value(Object{{"id", Value(p.id)}, {"title", Value(p.title)}, {"version", Value(p.version)}, {"installed_version", Value(p.installed_version)}, {"state", Value(p.state)},
                        {"bytes", Value(p.bytes)}, {"folder", Value(p.folder)}, {"licence", Value(p.licence)}, {"needed", Value(p.needed)}});
}

int cmd_list(std::span<const std::string_view> args, bool json) {
    std::string project;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--project" && i + 1 < args.size()) project = platform::normalize(args[++i]);
        else if (a != "--json") return unknown(a);
    }
    if (!project.empty() && !platform::is_directory(project)) { std::printf("no project folder %s\n", project.c_str()); return 1; }
    const std::string home = export_home();
    const bool csharp = project.empty() || scripting::project_has_code(project);
    std::vector<PlatformState> runtimes;
    std::vector<std::string> problems;
    std::string error;
    (void)platform_states(home, {}, {}, runtimes, problems, error);
    Array modules;
    for (const PlatformModuleEntry& e : platform_module_registry.all()) {
        ModuleTable table;
        if (!module_table(*e.module, table, error)) { std::printf("the %.*s module's pins do not read: %s\n", static_cast<int>(e.platform.size()), e.platform.data(), error.c_str()); return 1; }
        const ModuleRow r = module_row(e.module, table, home, project, csharp, runtimes);
        if (json) {
            Array parts;
            for (const PartState& p : r.parts) parts.push_back(part_json(p));
            modules.emplace_back(Object{{"platform", Value(r.platform)}, {"runtime_state", Value(r.runtime_state)}, {"state", Value(r.state)}, {"source", Value(r.source)}, {"where", Value(r.where)},
                                        {"bytes", Value(r.bytes)}, {"parts", Value(std::move(parts))}, {"findings", Value(findings_json(r.findings))}});
            continue;
        }
        std::printf("%s: %s, tools from the %s%s, runtime %s, %llu bytes in the tool home\n", r.platform.c_str(), r.state.c_str(), r.source.c_str(), r.where.empty() ? "" : (" (" + r.where + ")").c_str(),
                    r.runtime_state.c_str(), static_cast<unsigned long long>(r.bytes));
        for (const PartState& p : r.parts)
            std::printf("  %s %s: %s%s%s\n", p.id.c_str(), p.version.c_str(), p.state.c_str(), p.installed_version.empty() || p.installed_version == p.version ? "" : (", " + p.installed_version + " installed").c_str(),
                        p.needed ? "" : p.on_request ? ", for the builds that ask for it" : ", not needed without C#");
        print_findings(r.findings);
    }
    Array package_errors;
    const auto report = [&](const std::string& why) {
        if (json) package_errors.emplace_back(why);
        else std::printf("warning: %s\n", why.c_str());
    };
    if (!project.empty()) {
        std::vector<assets::GamePackage> packages;
        if (!assets::read_packages(project, packages, error)) {
            report("the project's packages do not read: " + error);
            packages.clear();
        }
        for (const assets::GamePackage& package : packages) {
            if (package.tool_parts.type() != core::json::Type::Object) continue;
            ModuleTable table;
            if (!package_module_table(package, table, error)) { report("package " + package.name + ": " + error); continue; }
            const ModuleRow r = module_row(nullptr, table, home, project, csharp, runtimes);
            if (json) {
                Array parts;
                for (const PartState& part : r.parts) parts.push_back(part_json(part));
                modules.emplace_back(Object{{"platform", Value(r.platform)}, {"runtime_state", Value(r.runtime_state)}, {"state", Value(r.state)}, {"source", Value(r.source)}, {"where", Value(r.where)},
                                            {"bytes", Value(r.bytes)}, {"parts", Value(std::move(parts))}, {"findings", Value(findings_json(r.findings))}});
            } else {
                std::printf("%s: %s, tools from the package, %llu bytes in the tool home\n", r.platform.c_str(), r.state.c_str(), static_cast<unsigned long long>(r.bytes));
                for (const PartState& part : r.parts)
                    std::printf("  %s %s: %s\n", part.id.c_str(), part.version.c_str(), part.state.c_str());
            }
        }
    }
    if (json) std::printf("%s", core::json::write(Value(Object{{"tool_home", Value(tool_home(home))}, {"modules", Value(std::move(modules))}, {"package_errors", Value(std::move(package_errors))}})).c_str());
    return 0;
}

int cmd_plan(std::span<const std::string_view> args, bool json) {
    if (args.empty() || args[0].starts_with("--")) return usage();
    std::string project;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--project" && i + 1 < args.size()) project = platform::normalize(args[++i]);
        else if (a != "--json") return unknown(a);
    }
    ModuleTable table;
    if (!table_of(args[0], project, table)) return 1;
    const std::string host = tool_host();
    Array parts, licences;
    for (const ToolPart& p : table.parts) {
        const ToolArchive* a = archive_for_host(p, host);
        if (a == nullptr) { std::printf("no %.*s archive of the %s module is pinned for %s\n", static_cast<int>(p.id.size()), p.id.data(), table.platform.c_str(), host.c_str()); return 1; }
        parts.emplace_back(Object{{"id", Value(p.id)}, {"title", Value(p.title)}, {"version", Value(p.version)}, {"url", Value(a->url)}, {"file", Value(a->file)}, {"size", Value(a->size)},
                                  {"sha256", Value(a->sha256)}, {"format", Value(a->format)}, {"folder", Value(p.folder)}, {"licence", Value(p.licence)}, {"csharp_only", Value(p.csharp_only)}});
    }
    for (const ToolLicence& l : table.licences)
        licences.emplace_back(Object{{"id", Value(l.id)}, {"title", Value(l.title)}, {"terms_url", Value(l.terms_url)}, {"accept", Value(l.accept)}});
    const std::string_view source = table.licence_source;
    const std::string source_file(source.substr(source.find_last_of('/') == std::string_view::npos ? 0 : source.find_last_of('/') + 1));
    if (json) {
        std::printf("%s", core::json::write(Value(Object{{"platform", Value(table.platform)}, {"host", Value(host)}, {"parts", Value(std::move(parts))}, {"licence_source", Value(table.licence_source)},
                                                         {"licence_file", Value(source_file)}, {"licences", Value(std::move(licences))}})).c_str());
        return 0;
    }
    std::printf("the %s module for %s, downloaded from each publisher's server or read from --archives <dir> by these names:\n", table.platform.c_str(), host.c_str());
    for (const ToolPart& p : table.parts) {
        const ToolArchive* a = archive_for_host(p, host);
        std::printf("  %.*s %.*s: %.*s as %.*s, %llu bytes, SHA-256 %.*s%s\n", static_cast<int>(p.id.size()), p.id.data(), static_cast<int>(p.version.size()), p.version.data(), static_cast<int>(a->url.size()), a->url.data(),
                    static_cast<int>(a->file.size()), a->file.data(), static_cast<unsigned long long>(a->size), static_cast<int>(a->sha256.size()), a->sha256.data(), p.csharp_only ? ", needed for C#" : p.on_request ? ", for the builds that ask for it" : "");
    }
    if (!table.licence_source.empty()) std::printf("  licence texts: %s as %s\n", table.licence_source.c_str(), source_file.c_str());
    return 0;
}

int cmd_licence(std::span<const std::string_view> args, bool json) {
    if (args.empty() || args[0].starts_with("--")) return usage();
    std::string archives, project;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--archives" && i + 1 < args.size()) archives = std::string(args[++i]);
        else if (a == "--project" && i + 1 < args.size()) project = platform::normalize(args[++i]);
        else if (a != "--json") return unknown(a);
    }
    ModuleTable table;
    if (!table_of(args[0], project, table)) return 1;
    std::vector<LicenceText> texts;
    std::string error;
    if (!module_licences(table, {}, archives, texts, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (json) {
        Array list;
        for (const LicenceText& t : texts)
            list.emplace_back(Object{{"id", Value(t.id)}, {"title", Value(t.title)}, {"sha256", Value(t.sha256)}, {"text", Value(t.text)}, {"source", Value(t.source)}, {"terms_url", Value(t.terms_url)},
                                     {"accepted", Value(t.accepted)}});
        std::printf("%s", core::json::write(Value(Object{{"platform", Value(table.platform)}, {"licences", Value(std::move(list))}})).c_str());
        return 0;
    }
    if (texts.empty()) std::printf("the %s module asks for no licence\n", table.platform.c_str());
    for (const LicenceText& t : texts) {
        std::printf("%s (%s), SHA-256 %s, read from %s\nthe current terms: %s\n\n%s\n\n", t.id.c_str(), t.title.c_str(), t.sha256.c_str(), t.source.c_str(), t.terms_url.c_str(), t.text.c_str());
        if (t.accepted) std::printf("%s: accepted by this user\n", t.id.c_str());
        else std::printf("to accept it: jage engine module install %s --accept-licence %s=%s\n", table.platform.c_str(), t.id.c_str(), t.sha256.substr(0, kLicencePrefixDigits).c_str());
    }
    return 0;
}

int cmd_install(std::span<const std::string_view> args, bool json) {
    if (args.empty() || args[0].starts_with("--")) return usage();
    ModuleInstallOptions o;
    std::string project;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--part" && v) o.parts.emplace_back(args[++i]);
        else if (a == "--archives" && v) o.archives = std::string(args[++i]);
        else if (a == "--project" && v) project = platform::normalize(args[++i]);
        else if (a == "--accept-licence" && v) {
            const std::string_view given = args[++i];
            const std::size_t eq = given.find('=');
            if (eq == std::string_view::npos || eq == 0) { std::printf("--accept-licence takes <licence id>=<the first hex digits of its SHA-256>, not %.*s\n", static_cast<int>(given.size()), given.data()); return usage(); }
            o.accept.emplace_back(std::string(given.substr(0, eq)), std::string(given.substr(eq + 1)));
        } else if (a != "--json" && a != "--progress") return unknown(a);
    }
    core::Progress progress(core::Progress::progress_requested(args));
    ProgressRecords sink(progress);
    o.progress = progress.on() ? &sink : nullptr;
    ModuleTable table;
    std::string error;
    std::vector<ModulePartReport> parts;
    if (table_of(args[0], project, table, &error) && !install_module(table, o, parts, error)) error = "module install failed: " + error;
    if (!error.empty()) {
        if (progress.on()) return progress.refuse(error);
        std::printf("%s\n", error.c_str());
        return 1;
    }
    const std::string tools = tool_home();
    if (json || progress.on()) {
        Array list;
        for (const ModulePartReport& p : parts)
            list.emplace_back(Object{{"id", Value(p.id)}, {"title", Value(p.title)}, {"version", Value(p.version)}, {"state", Value(p.state)}, {"folder", Value(p.folder)}, {"files", Value(p.files)}, {"bytes", Value(p.bytes)}});
        const Value v(Object{{"platform", Value(table.platform)}, {"tool_home", Value(tools)}, {"parts", Value(std::move(list))}});
        if (progress.on()) return progress.succeed(v);
        std::printf("%s", core::json::write(v).c_str());
        return 0;
    }
    std::printf("the %s module in %s:\n", table.platform.c_str(), tools.c_str());
    for (const ModulePartReport& p : parts)
        std::printf("  %s %s: %s, %llu files, %llu bytes\n", p.id.c_str(), p.version.c_str(), p.state.c_str(), static_cast<unsigned long long>(p.files), static_cast<unsigned long long>(p.bytes));
    return 0;
}

int cmd_verify(std::span<const std::string_view> args, bool json) {
    if (args.empty() || args[0].starts_with("--")) return usage();
    std::string project;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--project" && i + 1 < args.size()) project = platform::normalize(args[++i]);
        else if (a != "--json") return unknown(a);
    }
    ModuleTable table;
    if (!table_of(args[0], project, table)) return 1;
    std::vector<Finding> findings;
    std::string error;
    if (!verify_module(table, {}, findings, error)) { std::printf("module verify failed: %s\n", error.c_str()); return 1; }
    if (json) {
        std::printf("%s", core::json::write(Value(Object{{"platform", Value(table.platform)}, {"findings", Value(findings_json(findings))}})).c_str());
        return 0;
    }
    std::printf("the %s module in %s:\n", table.platform.c_str(), tool_home().c_str());
    print_findings(findings);
    return std::any_of(findings.begin(), findings.end(), [](const Finding& f) { return f.severity == Severity::Error; }) ? 1 : 0;
}

int cmd_remove(std::span<const std::string_view> args, bool json) {
    std::string project;
    if (args.empty() || args[0].starts_with("--")) return usage();
    std::vector<std::string> parts;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--part" && i + 1 < args.size()) parts.emplace_back(args[++i]);
        else if (a == "--project" && i + 1 < args.size()) project = platform::normalize(args[++i]);
        else if (a != "--json") return unknown(a);
    }
    ModuleTable table;
    if (!table_of(args[0], project, table)) return 1;
    std::vector<std::string> removed;
    std::string error;
    if (!remove_module(table, {}, parts, removed, error)) { std::printf("module remove failed: %s\n", error.c_str()); return 1; }
    if (json) {
        Array list;
        for (const std::string& r : removed) list.emplace_back(r);
        std::printf("%s", core::json::write(Value(Object{{"platform", Value(table.platform)}, {"removed", Value(std::move(list))}})).c_str());
        return 0;
    }
    if (removed.empty()) std::printf("no part of the %s module is installed\n", table.platform.c_str());
    for (const std::string& r : removed) std::printf("removed the %s part %s\n", table.platform.c_str(), r.c_str());
    return 0;
}

int cmd_needs(std::span<const std::string_view> args, bool json) {
    for (const std::string_view a : args)
        if (a != "--json") return unknown(a);
    std::vector<ToolNeed> needs;
    std::string error;
    if (!running_engine_needs(needs, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (json) {
        Array list;
        for (const ToolNeed& n : needs) list.emplace_back(Object{{"platform", Value(n.platform)}, {"id", Value(n.id)}, {"version", Value(n.version)}, {"folder", Value(n.folder)}});
        std::printf("%s", core::json::write(Value(Object{{"commit", Value(engine_commit_name())}, {"parts", Value(std::move(list))}})).c_str());
        return 0;
    }
    if (needs.empty()) std::printf("this engine pins no part of the tool home\n");
    for (const ToolNeed& n : needs) std::printf("%s %s %s: %s\n", n.platform.c_str(), n.id.c_str(), n.version.c_str(), platform::join(tool_home(), n.folder).c_str());
    return 0;
}

int cmd_prune(std::span<const std::string_view> args, bool json) {
    bool dry_run = false;
    for (const std::string_view a : args) {
        if (a == "--dry-run") dry_run = true;
        else if (a != "--json") return unknown(a);
    }
    std::vector<std::string> removed;
    std::uint64_t bytes = 0;
    std::string error;
    if (!prune_modules({}, dry_run, removed, bytes, error)) { std::printf("module prune failed: %s\n", error.c_str()); return 1; }
    if (json) {
        Array list;
        for (const std::string& r : removed) list.emplace_back(r);
        std::printf("%s", core::json::write(Value(Object{{"removed", Value(std::move(list))}, {"bytes", Value(bytes)}, {"dry_run", Value(dry_run)}})).c_str());
        return 0;
    }
    for (const std::string& r : removed) std::printf("%s %s\n", dry_run ? "would remove" : "removed", r.c_str());
    std::printf("%s %llu bytes: parts no installed engine needs\n", dry_run ? "would free" : "freed", static_cast<unsigned long long>(bytes));
    return 0;
}

int cmd_fix(std::span<const std::string_view> args, bool json) {
    if (args.empty() || args[0].starts_with("--")) return usage();
    std::string finding, project, archives;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--finding" && v) finding = std::string(args[++i]);
        else if (a == "--project" && v) project = platform::normalize(args[++i]);
        else if (a == "--archives" && v) archives = std::string(args[++i]);
        else if (a != "--json" && a != "--progress") return unknown(a);
    }
    if (finding.empty()) { std::printf("module fix takes --finding <id>: jage engine module list --json lists the findings, runnable ones marked\n"); return usage(); }
    core::Progress progress(core::Progress::progress_requested(args));
    ProgressRecords sink(progress);
    const std::string home = export_home();
    std::string error, done;
    std::vector<Finding> after;
    const PlatformModule* m = find_platform_module(args[0]);
    if (m == nullptr) error = "this engine has no module for " + std::string(args[0]) + "; its modules: " + module_names();
    else if (!project.empty() && !platform::is_directory(project)) error = "no project folder " + project;
    else if (!archives.empty() && !platform::is_directory(archives)) error = "no folder " + archives;
    else if (!run_module_fix(*m, ModuleFix{home, project, archives, progress.on() ? &sink : nullptr}, finding, done, after, error)) error = "module fix failed: " + error;
    if (!error.empty()) {
        if (progress.on()) return progress.refuse(error);
        std::printf("%s\n", error.c_str());
        return 1;
    }
    if (json || progress.on()) {
        const Value v(Object{{"platform", Value(m->platform())}, {"finding", Value(finding)}, {"done", Value(done)}, {"findings", Value(findings_json(after))}});
        if (progress.on()) return progress.succeed(v);
        std::printf("%s", core::json::write(v).c_str());
        return 0;
    }
    std::printf("%s: %s\nthe %.*s module now:\n", finding.c_str(), done.c_str(), static_cast<int>(m->platform().size()), m->platform().data());
    print_findings(after);
    return 0;
}

}  // namespace

int cmd_engine_module(std::span<const std::string_view> args) {
    if (args.empty()) return usage();
    bool json = false;
    for (const std::string_view a : args) json = json || a == "--json";
    const std::string_view sub = args[0];
    const std::span<const std::string_view> rest = args.subspan(1);
    if (sub == "list") return cmd_list(rest, json);
    if (sub == "plan") return cmd_plan(rest, json);
    if (sub == "licence") return cmd_licence(rest, json);
    if (sub == "install") return cmd_install(rest, json);
    if (sub == "verify") return cmd_verify(rest, json);
    if (sub == "remove") return cmd_remove(rest, json);
    if (sub == "needs") return cmd_needs(rest, json);
    if (sub == "prune") return cmd_prune(rest, json);
    if (sub == "fix") return cmd_fix(rest, json);
    return usage();
}

}  // namespace jage::build
