// `jage crash` and what it shares with the editor's commands: the reports of this machine, read and shown, never changed (manual 04, "Reading a report").
#include "jage/platform/crash_view.hpp"

#include <algorithm>
#include <cstdio>
#include <optional>

#include "jage/core/apple_system.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::int64_t kSecond = 1'000'000'000;

std::string own_folder() { return engine_crash_start(CrashRole::Command, "-").folder; }

// the engine's own folder is open to an MCP call for reading, any other stays held to the call's folders
void open_own(std::optional<EngineRootAccess>& access, std::string_view folder) {
    if (folder == own_folder()) access.emplace(EngineRoot::Crashes, folder, false);
}

// the reports of every folder, newest first: a name starts with its time
std::vector<std::string> all_reports(std::span<const std::string> folders) {
    std::vector<std::string> out;
    for (const std::string& folder : folders) {
        std::optional<EngineRootAccess> access;
        open_own(access, folder);
        for (std::string& path : crash_reports(folder)) out.push_back(std::move(path));
    }
    std::stable_sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) { return file_name(a) > file_name(b); });
    return out;
}

std::string utc(std::uint64_t seconds) {
    char out[21];
    format_utc(static_cast<std::int64_t>(seconds) * kSecond, out);
    return out;
}

std::string address(std::uint64_t v) {
    char out[24];
    std::snprintf(out, sizeof out, "0x%llx", static_cast<unsigned long long>(v));
    return out;
}

// "editor", "game", or the command as it is typed
std::string who(const CrashReport& r) { return r.role == "command" ? "jage " + r.command : r.role; }

Object head_json(std::string_view path, const CrashReport& r) {
    return {{"name", Value(file_name(path))},   {"path", Value(path)},           {"time", Value(utc(r.time))},  {"role", Value(r.role)},
            {"command", Value(r.command)},      {"project", Value(r.project)},   {"reason", Value(r.reason)},   {"signal", Value(r.signal)},
            {"build", Value(r.build)},          {"engine", Value(r.engine)},     {"platform", Value(r.platform)}};
}

std::string frame_text(const CrashReport& r, std::size_t i, std::span<const std::string> names) {
    const CrashFrame& f = r.frames[i];
    if (f.module < 0) return address(f.offset) + "  no module: C# code compiled at run time, or an address that is none";
    const std::string& module = r.modules[static_cast<std::size_t>(f.module)].name;
    return i < names.size() && !names[i].empty() ? names[i] + "  (" + module + ")" : module + " + " + address(f.offset);
}

void print_report(std::string_view path, const CrashReport& r, std::span<const std::string> names) {
    char when[20];
    format_local(static_cast<std::int64_t>(r.time) * kSecond, when);
    when[10] = ' ';
    std::printf("%s, %s\n", who(r).c_str(), when);
    std::printf("  project   %s\n  engine    %s, %s\n", r.project.empty() ? "none" : r.project.c_str(), r.engine.c_str(), r.platform.c_str());
    if (!r.build.empty()) std::printf("  build     %s\n", r.build.c_str());
    if (r.reason == "unknown") std::printf("  ended by  nothing the program saw: stopped from outside, out of memory or a power cut\n");
    else std::printf("  ended by  %s (%s) at %s in thread %s\n", r.signal.c_str(), r.reason.c_str(), address(r.address).c_str(), r.thread.c_str());
    std::printf("  memory    %llu MB free on the machine, %llu MB used by the program\n", static_cast<unsigned long long>(r.memory_free >> 20), static_cast<unsigned long long>(r.memory_used >> 20));
    if (!r.frames.empty()) std::printf("stack\n");
    for (std::size_t i = 0; i < r.frames.size(); ++i) std::printf("  %2zu  %s\n", i, frame_text(r, i, names).c_str());
    if (!r.lines.empty()) std::printf("last lines\n");
    for (const CrashLine& l : r.lines)
        std::printf("  %9.3f s  %-7s  %s: %s\n", -static_cast<double>(l.age_ms) / 1000.0, l.severity.c_str(), l.subsystem.c_str(), l.text.c_str());
    if (r.lines_left_out != 0) std::printf("  %llu more came from the game's own code and are not kept\n", static_cast<unsigned long long>(r.lines_left_out));
    std::printf("file\n  %.*s\n", static_cast<int>(path.size()), path.data());
}

int fail(const std::string& why, int code) {
    core::emit(core::Severity::Error, "platform", "jage crash: " + why);
    return code;
}

int cmd_crash(std::span<const std::string_view> args) {
    std::string_view what, which;
    std::string game, folder, error, path;
    std::vector<std::string> symbols;
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--json") json = true;
        else if (a == "--game" || a == "--folder" || a == "--symbols") {
            if (++i == args.size() || args[i].empty()) return fail(std::string(a) + " takes a value", 2);
            if (a == "--game") game = args[i];
            else if (a == "--folder") folder = args[i];
            else symbols.push_back(absolute_path(args[i]));
        } else if (a.starts_with("-")) return fail("unknown option " + std::string(a), 2);
        else if (what.empty()) what = a;
        else if (which.empty()) which = a;
        else return fail("one report at a time, not also " + std::string(a), 2);
    }
    if (what != "list" && what != "show" && what != "reveal") return fail("it takes list, show or reveal", 2);
    if (what == "list" && !which.empty()) return fail("list takes no report", 2);
    if (what == "show" && which.empty()) return fail("show takes a report's name, its file or last", 2);
    if (!symbols.empty() && what != "show") return fail("--symbols belongs to show", 2);
    if (!game.empty() && !folder.empty()) return fail("--game and --folder both name the reports' folder", 2);
    for (const std::string& s : symbols) if (!exists(s)) return fail("nothing at " + s, 1);

    std::vector<std::string> folders;
    if (folder.empty()) {
        if (!crash_folders(game, folders, error)) return fail(error, 1);
    } else {
        folder = absolute_path(folder);
        if (!is_directory(folder)) return fail("no folder " + folder, 1);
        const std::string below = join(folder, "crashes");
        folders.push_back(is_directory(below) ? below : folder);
    }
    if (what == "list") {
        const Value list = crash_list_json(folders);
        if (json) { std::printf("%s", core::json::write(list).c_str()); return 0; }
        for (const Value& v : list.find("reports")->as_array()) {
            const std::string& name = v.find("name")->as_string();
            CrashReport r;
            if (!read_found_report(v.find("path")->as_string(), r)) std::printf("%s  damaged, or of another version\n", name.c_str());
            else std::printf("%s  %s, project %s, %s\n", name.c_str(), who(r).c_str(), r.project.empty() ? "none" : r.project.c_str(), r.reason == "unknown" ? "no reason known" : r.signal.c_str());
        }
        if (list.find("reports")->as_array().empty()) std::printf("no crash reports%s\n", game.empty() ? "" : (" of " + game).c_str());
        return 0;
    }
    const bool typed = which.find_first_of("/\\") != std::string_view::npos;  // a file of the caller's, not a report's name
    if (typed) path = absolute_path(which);
    else if (!find_crash_report(folders, which.empty() ? "last" : which, path, error)) return fail(error, 1);
    if (what == "reveal") {
        if (typed && !exists(path)) return fail("no report at " + path, 1);
        const bool open = !batch_mode() && !core::mcp_call();
        if (open && !reveal_in_file_manager(path, error)) return fail(error, 1);
        if (json) std::printf("%s", core::json::write(Value(Object{{"path", Value(path)}, {"opened", Value(open)}})).c_str());
        else std::printf("%s\n", path.c_str());
        return 0;
    }
    CrashReport report;
    if (!(typed ? read_crash_report(path, report) : read_found_report(path, report))) return fail(path + " is no crash report this version reads", 1);
    const std::vector<std::string> names = name_crash_frames(report, symbols);
    if (json) std::printf("%s", core::json::write(crash_report_json(path, report, names)).c_str());
    else print_report(path, report, names);
    return 0;
}

}  // namespace

bool crash_folders(std::string_view product, std::vector<std::string>& out, std::string& error) {
    out.clear();
    if (product.empty()) { out.push_back(own_folder()); return true; }
    std::vector<std::string> bases{std::string(parent_path(role_data_directory(product)))};
#if JAGE_OS_MACOS
    // a finished game's log lies where Console looks
    if (user_data_root_override().empty() && game_data_root_override().empty())
        bases.push_back(join(join(std::string(parent_path(parent_path(user_data_directory(product)))), "Logs"), product));
#endif
    for (const std::string& base : bases) {
        std::vector<FileInfo> roles;
        if (!list_directory(base, roles)) {
            if (!refused_by_confinement()) continue;
            error = "the crash reports of a finished game lie in the player's data folder, which an MCP call does not reach: jage crash list --game \"" + std::string(product) + "\" in a terminal reads them";
            return false;
        }
        if (const std::string own = join(base, "crashes"); is_directory(own)) out.push_back(own);
        for (const FileInfo& role : roles) {
            if (!role.directory || role.link) continue;
            if (std::string below = join(join(base, role.name), "crashes"); is_directory(below)) out.push_back(std::move(below));
        }
    }
    return true;
}

bool read_found_report(const std::string& path, CrashReport& out) {
    std::optional<EngineRootAccess> access;
    open_own(access, parent_path(path));
    return read_crash_report(path, out);
}

bool find_crash_report(std::span<const std::string> folders, std::string_view which, std::string& path, std::string& error) {
    std::vector<std::string> all = all_reports(folders);
    if (all.empty()) { error = "there are no crash reports"; return false; }
    const auto found = which == "last" ? all.begin() : std::find_if(all.begin(), all.end(), [&](const std::string& p) { return file_name(p) == which; });
    if (found == all.end()) { error = "no crash report " + std::string(which) + "; jage crash list names them"; return false; }
    path = std::move(*found);
    return true;
}

Value crash_list_json(std::span<const std::string> folders) {
    Array reports, where;
    for (const std::string& path : all_reports(folders)) {
        CrashReport r;
        if (read_found_report(path, r)) reports.emplace_back(Value(head_json(path, r)));
        else reports.emplace_back(Value(Object{{"name", Value(file_name(path))}, {"path", Value(path)}, {"error", Value("damaged, or of another version")}}));
    }
    for (const std::string& f : folders) where.emplace_back(f);
    return Value(Object{{"folders", Value(std::move(where))}, {"reports", Value(std::move(reports))}});
}

Value crash_report_json(std::string_view path, const CrashReport& r, std::span<const std::string> names) {
    Object out = head_json(path, r);
    out.emplace_back("code", Value(r.code));
    out.emplace_back("address", Value(address(r.address)));
    out.emplace_back("thread", Value(r.thread));
    out.emplace_back("process", Value(r.process));
    out.emplace_back("memory_free", Value(r.memory_free));
    out.emplace_back("memory_used", Value(r.memory_used));
    Array frames, lines;
    for (std::size_t i = 0; i < r.frames.size(); ++i) {
        const CrashFrame& f = r.frames[i];
        Object frame{{"offset", Value(address(f.offset))}};
        if (f.module >= 0) {
            const CrashModule& m = r.modules[static_cast<std::size_t>(f.module)];
            frame.emplace_back("module", Value(m.name));
            frame.emplace_back("id", Value(m.id));
        }
        if (i < names.size() && !names[i].empty()) frame.emplace_back("function", Value(names[i]));
        frames.emplace_back(Value(std::move(frame)));
    }
    for (const CrashLine& l : r.lines)
        lines.emplace_back(Value(Object{{"age_ms", Value(l.age_ms)}, {"severity", Value(l.severity)}, {"subsystem", Value(l.subsystem)}, {"text", Value(l.text)}}));
    out.emplace_back("stack", Value(std::move(frames)));
    out.emplace_back("lines", Value(std::move(lines)));
    out.emplace_back("lines_left_out", Value(r.lines_left_out));
    return Value(std::move(out));
}

}  // namespace jage::platform

JAGE_COMMAND("crash", "platform", "list, show or reveal the crash reports of the editor, of jage commands or of a finished game on this machine",
             "list | show <report|file|last> [--symbols <dir>]... | reveal [<report|last>] [--game <product name>] [--folder <dir>] [--json]", &jage::platform::cmd_crash, None,
             {.values = "game", .paths = "symbols folder", .flags = "json"});
