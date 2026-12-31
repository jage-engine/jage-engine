#include <algorithm>
#include <charconv>
#include <iterator>
#include <utility>

#include "crash_writer.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/crash.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

using namespace crash_text;

constexpr std::string_view kTemporary = ".new.txt.tmp";

template <typename... Names> bool one_of(std::string_view text, Names... names) { return ((text == names) || ...); }

// The lines of a text one after another, and the fields both texts begin with.
struct Reader {
    Lines lines;
    std::string_view line, f[4];
    bool next() { return lines.next(line); }
    bool field(std::string_view key, std::size_t count = 1, bool rest = false) { return next() && split(line, key, f, count, rest); }
    bool name(std::string_view key, std::string& to) {
        if (!field(key) || !token(f[0], kIdentityBytes)) return false;
        to = f[0] == "-" ? std::string() : std::string(f[0]);
        return true;
    }
    bool head(std::string_view form, CrashReport& out) {
        if (!core::valid_utf8(lines.text) || !next() || line != form) return false;
        if (!name("role", out.role) || !one_of(std::string_view(out.role), "editor", "game", "command")) return false;
        if (!name("command", out.command) || !name("build", out.build) || !name("engine", out.engine) || !name("platform", out.platform)) return false;
        if (!field("project", 1, true) || f[0].size() > kProjectBytes) return false;
        out.project = f[0] == "-" ? std::string() : std::string(f[0]);
        return field("process", 2) && number(f[0], out.process) && number(f[1], out.process_start_ms);
    }
    bool memory(CrashReport& out) const { return number(f[0], out.memory_free) && number(f[1], out.memory_used); }
};

std::string head_text(std::string_view form, const CrashReport& r) {
    std::string text(form);
    const auto add = [&](std::string_view key, std::string_view value) { ((text += '\n') += key) += value.empty() ? std::string_view("-") : value; };
    add("role ", r.role);
    add("command ", r.command);
    add("build ", r.build);
    add("engine ", r.engine);
    add("platform ", r.platform);
    add("project ", r.project);
    add("process ", std::to_string(r.process) + ' ' + std::to_string(r.process_start_ms));
    return text += '\n';
}

std::string memory_text(const CrashReport& r) { return "memory " + std::to_string(r.memory_free) + ' ' + std::to_string(r.memory_used) + '\n'; }

bool parse(std::string_view text, CrashReport& out) {
    Reader in{{text}, {}, {}};
    auto& [lines, line, f] = in;
    const auto field = [&](std::string_view key, std::size_t count = 1) { return in.field(key, count); };
    if (!in.head("jage-crash 2", out) || !field("time") || !number(f[0], out.time)) return false;
    if (!field("reason") || !one_of(f[0], "fault", "abort", "unknown")) return false;
    out.reason = f[0];
    if (out.reason == "unknown")  // no handler saw that end
        return field("memory", 2) && in.memory(out) && field("log-left-out") && number(f[0], out.lines_left_out) && in.next() && line == "end" && lines.text.empty();
    if (!field("signal", 2) || !number(f[0], out.number) || std::find(std::begin(kSignalNames), std::end(kSignalNames), f[1]) == std::end(kSignalNames)) return false;
    out.signal = f[1];
    if (!field("code") || !number(f[0], out.code) || !field("address") || !number(f[0], out.address, 16)) return false;
    if (!field("thread", 2) || !number(f[0], out.thread_id) || !token(f[1], kNameBytes - 1)) return false;
    out.thread = f[1] == "-" ? std::string() : std::string(f[1]);
    if (!lines.next(line)) return false;
    // a report whose process ended inside the handler holds what was on disk by then
    if (split(line, "memory", f, 2)) {
        if (!in.memory(out)) return false;
        if (!field("log-left-out") || !number(f[0], out.lines_left_out) || !lines.next(line)) return false;
    }
    do {
        if (!line.starts_with("module ")) break;
        std::size_t index = 0;
        if (!split(line, "module", f, 3) || !number(f[0], index) || index != out.modules.size() || index == kMaxModules || !token(f[1], kNameBytes - 1) ||
            (f[2] != "-" && (!hex_digits(f[2]) || f[2].size() % 2 != 0 || f[2].size() > 2 * kIdBytes))) return false;
        out.modules.push_back({std::string(f[1]), f[2] == "-" ? std::string() : std::string(f[2])});
    } while (lines.next(line));
    do {
        if (!line.starts_with("frame ")) break;
        CrashFrame frame;
        if (out.frames.size() == kMaxFrames || !split(line, "frame", f, 2) || !number(f[0], frame.module) || frame.module < -1 ||
            frame.module >= static_cast<std::int32_t>(out.modules.size()) || !number(f[1], frame.offset, 16)) return false;
        out.frames.push_back(frame);
    } while (lines.next(line));
    do {
        if (!line.starts_with("log ")) break;
        CrashLine l;
        if (out.lines.size() == kMaxLines || !split(line, "log", f, 4, true) || !number(f[0], l.age_ms) || !one_of(f[1], "info", "warning", "error", "fatal") || !token(f[2], kNameBytes)) return false;
        l.severity = f[1];
        l.subsystem = f[2];
        l.text = f[3];
        out.lines.push_back(std::move(l));
    } while (lines.next(line));
    return line == "end" && !out.frames.empty() && lines.text.empty();
}

// <8 digits>T<6 digits>Z-<role>-<process> and one of the two endings
bool report_name(std::string_view name) {
    const bool fresh = name.ends_with(kCrashReportNew);
    if (!fresh && !name.ends_with(kCrashReportSeen)) return false;
    name.remove_suffix(fresh ? kCrashReportNew.size() : kCrashReportSeen.size());
    if (name.size() < 18 || name[8] != 'T' || name[15] != 'Z' || name[16] != '-') return false;
    for (const std::size_t i : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 9u, 10u, 11u, 12u, 13u, 14u})
        if (name[i] < '0' || name[i] > '9') return false;
    return token(name.substr(17), kIdentityBytes);
}

}  // namespace

std::string crash_detail::run_text(const CrashReport& run) { return head_text("jage-run 1", run) + memory_text(run) + "end\n"; }

bool crash_detail::parse_run(std::string_view text, CrashReport& out) {
    Reader in{{text}, {}, {}};
    return in.head("jage-run 1", out) && in.field("memory", 2) && in.memory(out) && in.next() && in.line == "end" && in.lines.text.empty();
}

std::string crash_detail::ended_text(const CrashReport& run) {
    return head_text("jage-crash 2", run) + "time " + std::to_string(run.time) + "\nreason unknown\n" + memory_text(run) + "log-left-out 0\nend\n";
}

CrashReportStart engine_crash_start(CrashRole role, std::string_view command) {
    std::string engine(parent_path(executable_path()));
    if (const std::string_view last = file_name(engine); last == "bin" || last == "MacOS") engine = parent_path(engine);
    return {join(engine_data_directory(), "crashes"), role, command.empty() ? "-" : std::string(command), "-", std::string(core::version_string()), std::string(core::build_platform()), std::move(engine)};
}

std::string_view crash_role_name(CrashRole role) noexcept {
    switch (role) {
        case CrashRole::Editor: return "editor";
        case CrashRole::Game: return "game";
        case CrashRole::Command: return "command";
    }
    return "command";
}

bool read_crash_report(std::string_view path, CrashReport& out) {
    out = {};
    std::vector<std::uint8_t> bytes;
    if (is_link(path) || !read_file_below(parent_path(path), file_name(path), 65536, bytes)) return false;
    if (parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), out)) return true;
    out = {};
    return false;
}

std::vector<std::string> crash_reports(std::string_view folder) {
    std::vector<FileInfo> entries;
    std::vector<std::string> paths;
    if (!list_directory(folder, entries)) return paths;
    for (auto e = entries.rbegin(); e != entries.rend(); ++e)
        if (!e->directory && !e->link && report_name(e->name)) paths.push_back(join(folder, e->name));
    return paths;
}

void trim_crash_reports(std::string_view folder, std::size_t keep) {
    std::vector<FileInfo> entries;
    if (!list_directory(folder, entries)) return;
    std::vector<std::pair<std::string_view, std::size_t>> seen;  // per role: twenty commands leave the editor's reports where they are
    const auto over = [&](std::string_view name) {
        const std::string_view role = name.substr(17, name.find('-', 17) - 17);
        auto at = std::find_if(seen.begin(), seen.end(), [&](const auto& s) { return s.first == role; });
        if (at == seen.end()) at = seen.insert(at, {role, 0});
        return ++at->second > keep;
    };
    for (auto e = entries.rbegin(); e != entries.rend(); ++e) {
        if (e->directory || e->link) continue;
        const std::string_view name = e->name;
        // a write in progress ends within the handler's five seconds
        const bool left = name.ends_with(kTemporary) && report_name(name.substr(0, name.size() - 4)) && wall_ns() - e->modified_ns > 60'000'000'000;
        if (left || (report_name(name) && over(name))) (void)remove_file(join(folder, name));
    }
}

}  // namespace jage::platform
