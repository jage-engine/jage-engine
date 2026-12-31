// The update of the current engine (manual 01, "Engine update"): the newest engine a feed offers, checked and equipped by its own jage, then switched.
#include <algorithm>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "json_members.hpp"
#include "package_internal.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::build {
namespace {
constexpr std::size_t kRecordLimit = std::size_t{1} << 20;

using core::json::Type;
using core::json::Value;

constexpr int kQueryLimitMs = 30000;
constexpr std::size_t kTailBytes = 2000;

#if defined(_WIN32)
constexpr std::string_view kProgram = "bin/jage.exe";
#else
constexpr std::string_view kProgram = "bin/jage";
#endif

struct Run {
    bool started = false, timed_out = false;
    int code = -1;
    std::string out, stacks;  // stacks: the file with those of a query that did not end
};

std::string tail(const std::string& s) { return s.size() <= kTailBytes ? s : s.substr(s.size() - kTailBytes); }

std::string last_line(const std::string& s) {
    std::size_t end = s.size();
    while (end > 0) {
        while (end > 0 && (s[end - 1] == '\n' || s[end - 1] == '\r' || s[end - 1] == ' ')) --end;
        const std::size_t start = s.rfind('\n', end == 0 ? 0 : end - 1);
        const std::size_t from = start == std::string::npos ? 0 : start + 1;
        if (end > from) return s.substr(from, end - from);
        if (start == std::string::npos) break;
        end = start;
    }
    return {};
}

// a query of an engine's jage: stdin closed, stdout read until it closes, ended after the limit
Run query(const std::string& program, std::span<const std::string_view> args) {
    Run r;
    platform::Process child;
    if (!child.start(platform::ProgramClass::Engine, program, args)) return r;
    r.started = true;
    child.close_stdin();
    const std::int64_t deadline = platform::wall_ns() + std::int64_t{kQueryLimitMs} * 1000000;
    while (platform::wall_ns() < deadline)
        if (!child.read(r.out, 100)) break;
    const std::int64_t left = (deadline - platform::wall_ns()) / 1000000;
    r.code = child.wait(left > 0 ? static_cast<int>(left) : 0);
    if (r.code == -1 && child.running()) {
        child.kill();
        (void)child.wait();
        r.timed_out = true;
        r.code = -1;
    } else if (!child.exited()) {
        r.code = -1;
    }
    return r;
}

// an operation of an engine's jage: the home and batch mode in its environment alone, no time limit
Run operation(const std::string& program, std::span<const std::string_view> args, const std::string& home) {
    Run r;
    const std::pair<std::string, std::string> env[] = {{"JAGE_EXPORT_HOME", home}, {"JAGE_BATCH", "1"}};
    platform::ProcessResult res;
    if (!platform::run_process(platform::ProgramClass::Engine, program, args, res, {}, env)) return r;
    r.started = true;
    r.code = res.signal != 0 ? -1 : res.exit_code;
    r.out = std::move(res.stdout_text);
    return r;
}

// a query with the same environment, ended when it runs the query limit without a step (jage writes none for a query)
Run home_query(const std::string& program, std::span<const std::string_view> args, const std::string& home) {
    Run r;
    const std::pair<std::string, std::string> env[] = {{"JAGE_EXPORT_HOME", home}, {"JAGE_BATCH", "1"}};
    platform::ProcessWatch watch;
    watch.progress_file = platform::join(platform::join(home, "locks"), "query-" + std::to_string(platform::current_process_id()) + ".progress");
    watch.stall_ms = kQueryLimitMs;
    watch.stacks_file = platform::stood_child_stacks("engine-query");
    platform::ProcessResult res;
    const bool ran = platform::run_watched(platform::ProgramClass::Engine, program, args, watch, res, {}, env);
    (void)platform::remove_file(watch.progress_file);
    if (!ran) return r;
    r.started = true;
    r.timed_out = res.stalled;
    r.stacks = std::move(res.stacks_file);
    r.code = res.stalled || res.signal != 0 ? -1 : res.exit_code;
    r.out = std::move(res.stdout_text);
    return r;
}

// an engine's jage with --progress: step records to `progress` as "<prefix>: <step>", the last record in `out`; a stop ends its tree
Run records(const std::string& program, std::span<const std::string_view> args, const std::string& home, const std::string& prefix, ProgressSink* progress, bool& stopped) {
    Run r;
    stopped = false;
    const std::pair<std::string, std::string> env[] = {{"JAGE_EXPORT_HOME", home}, {"JAGE_BATCH", "1"}};
    platform::Process child;
    if (!child.start(platform::ProgramClass::Engine, program, args, {}, false, env, platform::ProcessTree::Whole)) return r;
    r.started = true;
    child.close_stdin();
    std::string pending, last;
    for (bool open = true; open && !stopped;) {
        open = child.read(pending, 100);
        if (pending.size() > kRecordLimit && pending.find('\n') == std::string::npos) pending.clear();  // no record is that long
        for (std::size_t nl = pending.find('\n'); nl != std::string::npos && !stopped; nl = pending.find('\n')) {
            std::string line = pending.substr(0, nl);
            pending.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            last = line;
            Value v;
            core::json::ParseError perr;
            const Value* p = nullptr;
            if (!core::json::parse(line, v, perr) || v.type() != Type::Object || (p = v.find("progress")) == nullptr || p->type() != Type::Object) continue;
            const Value* done = p->find("done");
            const Value* total = p->find("total");
            const std::uint64_t d = done != nullptr && done->is_number() ? done->as_uint() : 0, t = total != nullptr && total->is_number() ? total->as_uint() : 0;
            if (progress != nullptr && !progress->report(prefix + ": " + detail::string_or_empty(*p, "step"), d, t)) stopped = true;
        }
    }
    if (stopped) child.kill();
    if (!pending.empty() && !stopped) last = pending;
    r.code = child.wait();
    if (!child.exited()) r.code = -1;
    r.out = last;
    return r;
}

std::string exit_text(const Run& r) {
    if (!r.started) return "it could not be started";
    if (r.timed_out) return "no answer within " + std::to_string(kQueryLimitMs / 1000) + " s" + (r.stacks.empty() ? std::string() : ", the stacks of its threads are in " + r.stacks);
    return "exit code " + std::to_string(r.code);
}

std::string name_of(const InstalledEngine& x) {
    const std::string& v = x.manifest.engine_version;
    return (v.find('+') == std::string::npos ? v + "+" + x.manifest.engine_commit : v);
}

// the feed's options for a child: the location itself, never a configured name, and the token file by path
std::vector<std::string> feed_args(const FeedSource& s) {
    std::vector<std::string> a{"--from", s.location};
    if (!s.token_file.empty()) { a.emplace_back("--token-file"); a.push_back(s.token_file); }
    if (!s.pin.empty()) { a.emplace_back("--pin"); a.push_back(s.pin); }
    return a;
}

std::vector<std::string_view> views(const std::vector<std::string>& v) { return {v.begin(), v.end()}; }

struct Candidate {
    FeedEntry entry;
    std::size_t source = 0;
};

// this system's full package or its core
bool own_engine(const FeedEntry& e) {
    return feed_engine_entry(e, core::build_platform());
}

// the parts the engine holds, one from before the parts told by its files
std::vector<std::string> held_parts(const InstalledEngine& x) {
    std::vector<std::string> out;
    for (const ExportFile& f : x.manifest.files) {
        const std::string part(engine_component(f.path.substr(kEngineFolder.size() + 1)));
        if (part != kKindEngine && std::find(x.components.begin(), x.components.end(), f.component) != x.components.end() && std::find(out.begin(), out.end(), part) == out.end()) out.push_back(part);
    }
    return out;
}

// the newest engine of this system in one feed's view that is newer than `current` and has the same engine modules or none
bool newest_in(const FeedView& view, const InstalledEngine& current, FeedEntry& out) {
    bool found = false;
    for (const FeedIndex& c : view.classes) {
        std::uint64_t current_seq = 0;
        bool holds_current = false;
        for (const FeedEntry& e : c.packages)
            if (own_engine(e) && e.engine_commit == current.manifest.engine_commit) { holds_current = true; current_seq = std::max(current_seq, e.sequence); }
        for (const FeedEntry& e : c.packages) {
            if (!own_engine(e) || e.engine_commit == current.manifest.engine_commit) continue;
            if (e.modules != current.manifest.modules || engine_modules_part(e.engine_commit).empty() != engine_modules_part(current.manifest.engine_commit).empty()) continue;
            bool valid = false;
            const bool not_lower = compare_engine_versions(e.engine_version, current.manifest.engine_version, valid) >= 0 && valid;
            const bool newer = not_lower && (!holds_current || e.sequence > current_seq);
            if (!newer) continue;
            if (found) {
                const int by_version = compare_engine_versions(e.engine_version, out.engine_version, valid);
                if (!valid || by_version < 0 || (by_version == 0 && e.sequence <= out.sequence)) continue;
            }
            out = e;
            found = true;
        }
    }
    return found;
}

// the engine's own jage answers the tool contract of a major this library reads for its own commit; else a refusal or a start failure, `output` the end of what it printed
bool contract_check(const InstalledEngine& x, bool& refused, std::vector<std::string>& features, std::string& error, std::string& output) {
    refused = false;
    features.clear();
    const std::string program = platform::join(x.folder, std::string(kProgram));
    const std::string_view contract_args[] = {"contract", "--json"};
    const Run r = query(program, contract_args);
    if (r.started && !r.timed_out && r.code == 0) {
        Value v;
        core::json::ParseError perr;
        const Value *c = nullptr, *e = nullptr, *major = nullptr, *minor = nullptr;
        std::string version, commit, ignored;
        if (core::json::parse(r.out, v, perr) && v.type() == Type::Object && (c = v.find("contract")) != nullptr && c->type() == Type::Object && (major = c->find("major")) != nullptr &&
            major->type() == Type::Int && (minor = c->find("minor")) != nullptr && minor->type() == Type::Int && (e = v.find("engine")) != nullptr && e->type() == Type::Object &&
            detail::string_member(*e, "version", "engine", version, ignored) && detail::string_member(*e, "commit", "engine", commit, ignored)) {
            if (major->as_int() != kUpdateContractMajor) {
                refused = true;
                error = "engine " + name_of(x) + " speaks the tool contract " + std::to_string(major->as_int()) + ", this jage reads " + std::to_string(kUpdateContractMajor) +
                        ": update with a jage of that engine's age (jage engine install --commit " + x.manifest.engine_commit + ", then jage engine use)";
                return false;
            }
            if (commit == x.manifest.engine_commit) {
                if (const Value* list = v.find("features"); list != nullptr && list->type() == Type::Array)
                    for (const Value& f : list->as_array())
                        if (f.type() == Type::String) features.push_back(f.as_string());
                return true;
            }
            output = tail(r.out);
            error = "engine " + name_of(x) + " answers the tool contract as commit " + commit + ": its jage is not the one its package installed";
            return false;
        }
        output = tail(r.out);
        error = "engine " + name_of(x) + " does not start on this system (jage contract --json printed no contract)";
        return false;
    }
    if (r.started && !r.timed_out && r.code == 2) {
        const std::string_view version_args[] = {"version"};
        if (const Run v = query(program, version_args); v.started && !v.timed_out && v.code == 0) {
            refused = true;
            error = "engine " + name_of(x) + " was made before the tool contract (contract none, this jage reads " + std::to_string(kUpdateContractMajor) +
                    "): install it with jage engine install --commit " + x.manifest.engine_commit + " and jage engine use, or take a newer engine";
            return false;
        }
    }
    output = tail(r.out);
    error = "engine " + name_of(x) + " does not start on this system (" + exit_text(r) + ")";
    return false;
}

// what `jage export available --json` of the new engine says of each platform, per feed in order
bool available_rows(const std::string& program, const FeedSource& s, const std::string& home, const std::string& commit, std::map<std::string, std::string>& states, std::string& error,
                    std::string& output) {
    std::vector<std::string> args{"export", "available"};
    for (std::string& a : feed_args(s)) args.push_back(std::move(a));
    args.emplace_back("--json");
    const Run r = home_query(program, views(args), home);
    if (r.started && r.code == 1) { error = "engine " + commit + " refused export available for " + s.location + ": " + last_line(r.out); return false; }
    Value v;
    core::json::ParseError perr;
    const Value* rows = nullptr;
    if (!r.started || r.code != 0 || !core::json::parse(r.out, v, perr) || v.type() != Type::Object || (rows = v.find("platforms")) == nullptr || rows->type() != Type::Array) {
        output = tail(r.out);
        error = "engine " + commit + " did not take `export available` (" + exit_text(r) + ")";
        return false;
    }
    for (const Value& row : rows->as_array())
        if (row.type() == Type::Object) states[detail::string_or_empty(row, "platform")] = detail::string_or_empty(row, "state");
    return true;
}

// the platforms installed for an engine: the folders of its commit beside the engine, read as names only
bool installed_platforms(const std::string& home, const std::string& commit, std::vector<std::string>& out, std::string& error) {
    std::vector<platform::FileInfo> entries;
    const std::string folder = platform::join(home, commit);
    if (!platform::list_if_there(folder, entries)) { error = "cannot read " + folder + " to its end, so the platforms the new engine needs are not known"; return false; }
    for (const platform::FileInfo& e : entries)
        if (e.directory && !e.name.starts_with(".") && e.name != kEngineFolder && detail::plain_name(e.name)) out.push_back(e.name);
    std::sort(out.begin(), out.end());
    return true;
}

// Whether the name a caller keeps means this engine: its whole name, or its commit short or long in either case, with modules (<commit>-m<hash>) or without.
bool keeps(std::string_view engine, std::string pin) {
    for (char& c : pin) if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
    return commit_pin_names(engine, pin) || commit_pin_names(engine.substr(0, engine.find('-')), pin);
}

}  // namespace

bool update_engine(const EngineUpdateOptions& o, EngineUpdateResult& out, std::string& error) {
    out = EngineUpdateResult{};
    const std::string home = detail::package_home(o.home);
    if (!detail::private_home(home, error)) return false;
    detail::EngineLock lock;
    if (!lock.acquire(home, "engine update", error) || !detail::settle_current_engine(home, false, error)) return false;

    std::vector<InstalledEngine> engines;
    std::vector<std::string> problems;
    if (!list_engines(home, engines, problems, error)) return false;
    const auto cur = std::find_if(engines.begin(), engines.end(), [](const InstalledEngine& x) { return x.current; });
    if (cur == engines.end()) {
        std::string folder, refused;
        error = !current_engine_folder(home, folder, refused) ? refused : "no engine is current in " + home + ": install one with jage engine install --from <feed> --use";
        return false;
    }
    const InstalledEngine current = *cur;
    out.previous = current.manifest.engine_commit;
    out.previous_version = current.manifest.engine_version;
    out.engine = current;

    std::vector<FeedSource> sources = o.sources;
    if (sources.empty() && !read_feed_sources(home, sources, error)) return false;
    if (sources.empty()) { error = "no feed is configured. Set one with jage export feeds add <name> <folder or URL> or run jage update --from <feed>"; return false; }
    bool have = false;
    Candidate best;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        FeedView view;
        std::string why;
        if (!read_feed_view(home, sources[i], {}, view, why)) { out.warnings.push_back("feed " + (sources[i].name.empty() ? sources[i].location : sources[i].name) + ": " + why); continue; }
        FeedEntry e;
        if (!newest_in(view, current, e)) continue;
        bool valid = false;
        if (have && !(compare_engine_versions(e.engine_version, best.entry.engine_version, valid) > 0 && valid)) continue;
        best = Candidate{e, i};
        have = true;
    }
    if (!have) {
        if (out.warnings.size() == sources.size()) { error = out.warnings.front(); return false; }
        return true;
    }
    const FeedSource& source = sources[best.source];
    out.feed = source.name.empty() ? source.location : source.name;

    // beside the current engine, not current
    const std::string folder = platform::join(platform::join(home, best.entry.engine_commit), std::string(kEngineFolder));
    const bool fresh = !platform::exists(folder);
    InstalledEngine next;
    std::vector<std::string> mismatches;
    std::string why;
    // an earlier install of that commit that still verifies is taken as it is
    if (fresh || !verify_engine(home, best.entry.engine_commit, next, mismatches, why) || !mismatches.empty()) {
        EngineInstallOptions io;
        io.commit = best.entry.engine_commit;
        if (!install_engine_from_feed(home, source, io, next, error, o.progress)) return false;
    }
    // the parts the current engine holds, so a project that builds goes on without a download
    for (const std::string& name : held_parts(current)) {
        const std::vector<EnginePart> parts = engine_parts(next);
        if (std::none_of(parts.begin(), parts.end(), [&](const EnginePart& p) { return p.name == name && !p.installed; })) continue;
        EnginePartOptions po;
        po.home = home;
        po.commit = next.manifest.engine_commit;
        po.part = name;
        po.progress = o.progress;
        EnginePartResult got;
        if (!install_engine_part(po, got, error)) {
            if (error != kProgressStopped) error += "; " + name_of(current) + " stays current";
            return false;
        }
        next.components = got.engine.components;
    }
    if (!report_progress(o.progress, "check engine " + next.manifest.engine_commit, 0, 0, error)) return false;
    bool refused = false;
    std::vector<std::string> features;
    if (!contract_check(next, refused, features, error, out.output)) {
        bool was_current = false;
        std::string ignored;
        if (refused && fresh) (void)remove_engine(home, next.manifest.engine_commit, was_current, ignored);
        return false;
    }

    // what the new engine needs of the tool home, so a prune before its first module install keeps it
    std::vector<ToolNeed> needs;
    if (!ask_engine_needs(home, next, &features, needs, why) || !write_tool_needs(home, next.manifest.engine_commit, needs, why))
        out.warnings.push_back("engine " + name_of(next) + " recorded no needs of the tool home (" + why + "): jage engine module prune asks it again");

    // the export packages of the current engine's platforms, installed by the new engine itself
    const std::string program = platform::join(next.folder, std::string(kProgram));
    std::vector<std::string> platforms;
    if (!installed_platforms(home, current.manifest.engine_commit, platforms, error)) return false;
    std::vector<std::map<std::string, std::string>> offered(platforms.empty() ? 0 : sources.size());
    for (std::size_t i = 0; i < offered.size(); ++i) {
        std::string output;
        if (!available_rows(program, sources[i], home, next.manifest.engine_commit, offered[i], why, output)) {
            if (i == best.source) { error = why; out.output = std::move(output); return false; }
            out.warnings.push_back(why);
        }
    }
    // a new engine with export.install.progress installs with step records, passed on to the sink
    const bool with_records = o.progress != nullptr && std::find(features.begin(), features.end(), "export.install.progress") != features.end();
    std::uint64_t at = 0;
    for (const std::string& name : platforms) {
        if (!report_progress(o.progress, "export package " + name, at++, platforms.size(), error)) return false;
        std::size_t from = sources.size();
        std::string seen = "not-offered";
        for (std::size_t i = 0; i < offered.size() && from == sources.size(); ++i) {
            const auto it = offered[i].find(name);
            if (it == offered[i].end()) continue;
            if (it->second == "available" || it->second == "installed") from = i;
            else if (seen == "not-offered") seen = it->second;
        }
        if (from == sources.size()) {
            out.platforms.push_back(EngineUpdateStep{name, "skipped", "no feed offers engine " + name_of(next) + " a package of " + name + " (" + seen + ")"});
            continue;
        }
        if (offered[from][name] == "installed") {
            out.platforms.push_back(EngineUpdateStep{name, "installed", platform::join(platform::join(home, next.manifest.engine_commit), name)});
            continue;
        }
        std::vector<std::string> args{"export", "install", name};
        for (std::string& a : feed_args(sources[from])) args.push_back(std::move(a));
        args.emplace_back(with_records ? "--progress" : "--json");
        bool stopped = false;
        const Run r = with_records ? records(program, views(args), home, "export package " + name, o.progress, stopped) : operation(program, views(args), home);
        if (stopped) { error = std::string(kProgressStopped); return false; }
        Value v;
        core::json::ParseError perr;
        const bool parsed = core::json::parse(r.out, v, perr) && v.type() == Type::Object;
        // with records the answer is the last one: {"ok": true, "result": {...}} or {"ok": false, "error": "<sentence>"}
        const Value* ok = parsed && with_records ? v.find("ok") : nullptr;
        if (r.started && r.code == 1) {
            std::string reason = ok != nullptr ? detail::string_or_empty(v, "error") : last_line(r.out);
            if (reason.starts_with("export install failed: ")) reason = reason.substr(23);
            error = "engine " + name_of(next) + " could not install the export package of " + name + ": " + reason + "; " + name_of(current) + " stays current";
            return false;
        }
        const Value* result = ok != nullptr && ok->type() == Type::Bool && ok->as_bool() ? v.find("result") : with_records ? nullptr : &v;
        if (!r.started || r.code != 0 || !parsed || result == nullptr || result->type() != Type::Object) {
            out.output = tail(r.out);
            error = "engine " + next.manifest.engine_commit + " did not take `export install " + name + "` (" + exit_text(r) + "), a defect of that engine and not of this machine";
            return false;
        }
        out.platforms.push_back(EngineUpdateStep{name, "installed", detail::string_or_empty(*result, "folder")});
    }

    // the last point a sink stops the update: from here the new engine is current
    if (!report_progress(o.progress, "switch to engine " + next.manifest.engine_commit, platforms.size(), platforms.size(), error)) return false;
    if (!use_engine(home, next.manifest.engine_commit, out.engine, error)) return false;
    out.updated = true;

    // all but the newest `keep`: the new engine, the one that was current, then by version and install time; never the running one or one a caller keeps
    if (!list_engines(home, engines, problems, error)) {
        out.warnings.push_back("no engine removed: " + error);
        error.clear();
        return true;
    }
    std::map<std::string, std::int64_t> installed_ns;
    for (const InstalledEngine& x : engines) {
        platform::FileInfo info;
        installed_ns[x.manifest.engine_commit] = platform::stat(platform::join(x.folder, std::string(kArchiveNames.manifest)), info) ? info.modified_ns : 0;
    }
    const auto rank = [&](const InstalledEngine& x) { return x.current ? 0 : x.manifest.engine_commit == current.manifest.engine_commit ? 1 : 2; };
    std::stable_sort(engines.begin(), engines.end(), [&](const InstalledEngine& a, const InstalledEngine& b) {
        if (rank(a) != rank(b)) return rank(a) < rank(b);
        bool valid = false;
        const int c = compare_engine_versions(a.manifest.engine_version, b.manifest.engine_version, valid);
        if (c != 0) return c > 0;
        const std::int64_t ta = installed_ns[a.manifest.engine_commit], tb = installed_ns[b.manifest.engine_commit];
        return ta != tb ? ta > tb : a.manifest.engine_commit > b.manifest.engine_commit;
    });
    const std::size_t keep = std::max<std::uint32_t>(o.keep, 1);
    for (std::size_t i = keep; i < engines.size(); ++i) {
        const InstalledEngine& x = engines[i];
        const std::string& c = x.manifest.engine_commit;
        if (x.running) { out.warnings.push_back("engine " + name_of(x) + " stays: this jage runs from it"); continue; }
        if (std::any_of(o.keep_commits.begin(), o.keep_commits.end(), [&](const std::string& pin) { return keeps(c, pin); })) { out.warnings.push_back("engine " + name_of(x) + " stays: it is kept for a project"); continue; }
        bool was_current = false;
        if (!remove_engine(home, c, was_current, why)) { out.warnings.push_back("engine " + name_of(x) + " stays: " + why + "; the next update removes it"); continue; }
        out.removed.push_back(c);
        // its export packages are bound to its commit and go with it
        const std::string packages = platform::join(home, c);
        if (platform::exists(packages) && !platform::remove_directory(packages)) out.warnings.push_back("the export packages of engine " + name_of(x) + " in " + packages + " could not all be deleted");
    }
    return true;
}

std::string tool_needs_file(std::string_view home, std::string_view commit) {
    return platform::join(platform::join(platform::join(detail::package_home(home), "tools"), "needs"), std::string(commit) + ".json");
}

bool ask_engine_needs(std::string_view home_in, const InstalledEngine& engine, const std::vector<std::string>* features, std::vector<ToolNeed>& out, std::string& error) {
    out.clear();
    const std::string home = detail::package_home(home_in), program = platform::join(engine.folder, std::string(kProgram));
    std::vector<std::string> listed;
    if (features == nullptr) {
        bool refused = false;
        std::string output;
        if (!contract_check(engine, refused, listed, error, output)) {
            // an engine made before the contract has no platform module
            if (refused && error.find("before the tool contract") != std::string::npos) { error.clear(); return true; }
            return false;
        }
        features = &listed;
    }
    if (std::find(features->begin(), features->end(), "module.needs") == features->end()) return true;
    const std::string_view args[] = {"engine", "module", "needs", "--json"};
    const Run r = home_query(program, args, home);
    Value v;
    core::json::ParseError perr;
    const Value* parts = nullptr;
    if (!r.started || r.code != 0 || !core::json::parse(r.out, v, perr) || v.type() != Type::Object || (parts = v.find("parts")) == nullptr || parts->type() != Type::Array) {
        error = "engine " + name_of(engine) + " did not answer engine module needs (" + exit_text(r) + ")";
        return false;
    }
    for (const Value& p : parts->as_array()) {
        ToolNeed n{detail::string_or_empty(p, "platform"), detail::string_or_empty(p, "id"), detail::string_or_empty(p, "version"), detail::string_or_empty(p, "folder")};
        if (n.folder.empty() || !tool_home_relative(n.folder)) { error = "engine " + name_of(engine) + " names the part folder '" + n.folder + "', which is no folder below the tool home"; return false; }
        out.push_back(std::move(n));
    }
    return true;
}

bool write_tool_needs(std::string_view home, std::string_view commit, const std::vector<ToolNeed>& needs, std::string& error) {
    const std::string file = tool_needs_file(home, commit);
    std::string text;
    Value old;
    core::json::ParseError perr;
    if (platform::read_text(file, text) && core::json::parse(text, old, perr) && old.type() == Type::Object)
        if (const Value* version = old.find("version"); version != nullptr && version->type() == Type::Int && version->as_int() > kToolFormatVersion) return true;
    core::json::Array rows;
    for (const ToolNeed& n : needs)
        rows.emplace_back(core::json::Object{{"platform", Value(n.platform)}, {"id", Value(n.id)}, {"version", Value(n.version)}, {"folder", Value(n.folder)}});
    const Value doc(core::json::Object{{"format", Value(kToolNeedsFormat)}, {"version", Value(kToolFormatVersion)}, {"commit", Value(std::string(commit))}, {"parts", Value(std::move(rows))}});
    if (!platform::create_directories(platform::parent_path(file)) || !platform::write_text(file, core::json::write(doc))) { error = "cannot write " + file; return false; }
    return true;
}

}  // namespace jage::build
