// jage engine: pack, install, list, use, remove and verify engine packages (manual 01, "Engine packages"), part of part_commands.cpp, module of module_commands.cpp, devices of device_cli.cpp; the MCP tool cli.engine is its twin.
#include <algorithm>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include "package_internal.hpp"
#include "jage/build/build.hpp"
#include "jage/build/engine_app.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/metal_library.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {

int cmd_engine_module(std::span<const std::string_view> args);
int cmd_engine_part(std::span<const std::string_view> args);
int cmd_engine_devices(std::span<const std::string_view> args);

namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

std::string mib(std::uint64_t bytes) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f MiB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return buf;
}

std::string joined(const std::vector<std::string>& list) {
    std::string s;
    for (const std::string& x : list) s += (s.empty() ? "" : ", ") + x;
    return s;
}

std::uint64_t bytes_of(const ExportManifest& m, const std::vector<std::string>& components) { return component_bytes(m, components); }

// "<version>+<commit>"; a version that already carries its commit keeps it once
std::string with_commit(const std::string& version, const std::string& commit) { return version.find('+') == std::string::npos ? version + "+" + commit : version; }

std::string line(const InstalledEngine& x) {
    return with_commit(x.manifest.engine_version, x.manifest.engine_commit) + " " + x.manifest.system + ", class " + x.manifest.access + ", " + x.signing + " signed, components " + joined(x.components) +
           (x.app.empty() ? ", " + mib(bytes_of(x.manifest, x.components)) : ", complete in " + x.app) + (x.current ? ", current" : "") + (x.running ? ", running" : "");
}

// the folder a shell finds the current engine's jage in
std::string path_hint() { return platform::join(platform::join(export_home(), std::string(kEngineCurrent)), "bin"); }

int usage(std::string_view command = "engine") {
    std::fputs(core::usage_text(*core::find_command(command)).c_str(), stdout);
    return 2;
}

bool keep_count(std::string_view text, std::uint32_t& out) {
    if (text.empty() || text.size() > 6 || text.find_first_not_of("0123456789") != std::string_view::npos) return false;
    out = 0;
    for (const char c : text) out = out * 10 + static_cast<std::uint32_t>(c - '0');
    return out > 0;
}

bool exporter_names(std::string_view platform, std::string& display_name, std::string& family) {
    const Exporter* e = find_exporter(platform);
    if (e == nullptr) return false;
    display_name = std::string(e->display_name());
    family = std::string(e->family());
    return true;
}

int cmd_pack(std::span<const std::string_view> args, bool json) {
    EnginePackOptions o;
    o.platform_names = &exporter_names;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--root" && v) o.root = std::string(args[++i]);
        else if (a == "--out" && v) o.out = std::string(args[++i]);
        else if (a == "--feed" && v) o.feed = std::string(args[++i]);
        else if (a == "--symbols" && v) o.symbols = std::string(args[++i]);
        else if (a == "--class" && v) o.access = std::string(args[++i]);
        else if (a == "--keep" && v) { if (!keep_count(args[++i], o.keep)) { std::printf("--keep is a number of 1 or more\n"); return 2; } }
        else if (a == "--keep-commit" && v) {
            if (!feed_keep_commit_valid(args[++i])) { std::printf("--keep-commit is a commit of 7 to 40 lower-case hex digits, with engine modules -m and 12 more\n"); return 2; }
            o.keep_commits.emplace_back(args[i]);
        }
        else if (a == "--json") continue;
        else { std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data()); return 2; }
    }
    if (o.out.empty() && o.feed.empty()) return usage();
    ExportPackResult r;
    std::string error;
    std::vector<EngineArchive> archives;
    if (!pack_engine(o, r, error, &archives)) { std::printf("engine pack failed: %s\n", error.c_str()); return 1; }
    InstalledEngine x;
    x.manifest = r.manifest;
    x.signing = r.signing;
    x.components = r.manifest.components;
    if (json) {
        Value v = engine_json(x);
        Object sizes;
        for (const std::string& c : r.manifest.components) sizes.emplace_back(c, Value(bytes_of(r.manifest, {c})));
        v.as_object().emplace_back("component_bytes", Value(std::move(sizes)));
        v.as_object().emplace_back("archive", Value(r.archive));
        v.as_object().emplace_back("size", Value(r.size));
        v.as_object().emplace_back("sha256", Value(r.sha256));
        Array files;
        for (const EngineArchive& a : archives) files.emplace_back(Object{{"part", Value(a.part)}, {"file", Value(a.file)}, {"size", Value(a.size)}, {"sha256", Value(a.sha256)}});
        v.as_object().emplace_back("archives", Value(std::move(files)));
        if (!o.feed.empty()) detail::add_pruned_json(v.as_object(), r.pruned);
        std::printf("%s", core::json::write(v).c_str());
        return 0;
    }
    std::printf("packed the engine %s\n  %s, %s, SHA-256 %s\n", line(x).c_str(), r.archive.c_str(), mib(r.size).c_str(), r.sha256.c_str());
    for (const std::string& c : r.manifest.components) std::printf("  component %s: %s\n", c.c_str(), mib(bytes_of(r.manifest, {c})).c_str());
    for (const EngineArchive& a : archives)
        if (!a.part.empty()) std::printf("  %s: %s, %s\n", a.part.c_str(), a.file.c_str(), download_size(a.size).c_str());
    for (const std::string& l : detail::pruned_lines(r.pruned)) std::printf("%s\n", l.c_str());
    return 0;
}

int cmd_install(std::span<const std::string_view> args, bool json) {
    EngineInstallOptions o;
    std::string token_file, pin;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--from" && v) o.from = std::string(args[++i]);
        else if (a == "--token-file" && v) token_file = std::string(args[++i]);
        else if (a == "--pin" && v) pin = std::string(args[++i]);
        else if (a == "--commit" && v) o.commit = std::string(args[++i]);
        else if (a == "--version" && v) o.version = std::string(args[++i]);
        else if ((a == "--component" || a == "--part") && v) o.components.emplace_back(args[++i]);
        else if (a == "--full") o.full = true;
        else if (a == "--use") o.use = true;
        else if (a == "--json" || a == "--progress") continue;
        else { std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data()); return 2; }
    }
    const bool configured = o.from.empty() && (!o.commit.empty() || !o.version.empty()) && token_file.empty() && pin.empty();
    if (o.from.empty() && !configured) return usage();
    core::Progress progress(core::Progress::progress_requested(args));
    ProgressRecords sink(progress);
    InstalledEngine x;
    std::string error;
    // an archive file, else a folder feed, a feed service's URL or the name of a configured feed; a commit or version alone: every configured feed
    const bool archive = !configured && ((platform::exists(o.from) && !platform::is_directory(o.from)) || export_archive_name(o.from));
    FeedSource source;
    bool installed = false;
    if (configured) installed = install_engine_from_feeds({}, o, x, error, progress.on() ? &sink : nullptr);
    else if (archive) installed = report_progress(progress.on() ? &sink : nullptr, "install " + o.from, 0, 0, error) && install_engine(o, x, error);
    else installed = resolve_feed({}, o.from, token_file, pin, source, error) && install_engine_from_feed({}, source, o, x, error, progress.on() ? &sink : nullptr);
    if (!installed) {
        if (progress.on()) return progress.refuse("engine install failed: " + error);
        std::printf("engine install failed: %s\n", error.c_str());
        return 1;
    }
    // what the new engine needs of the tool home; one that does not answer is asked again by jage engine module prune
    std::vector<ToolNeed> needs;
    std::string unanswered;
    if (ask_engine_needs({}, x, nullptr, needs, unanswered)) (void)write_tool_needs({}, x.manifest.engine_commit, needs, unanswered);
    if (json || progress.on()) {
        Value v = engine_json(x);
        v.as_object().emplace_back("path", Value(path_hint()));
        if (progress.on()) return progress.succeed(v);
        std::printf("%s", core::json::write(v).c_str());
        return 0;
    }
    std::printf("installed the engine %s\n  in %s\n", line(x).c_str(), x.folder.c_str());
    for (const EnginePart& p : engine_parts(x))
        if (!p.installed) std::printf("  part %s, %s, comes when a project needs it: %s\n", p.name.c_str(), download_size(p.download).c_str(), std::string(engine_part_purpose(p.name)).c_str());
    if (x.current) std::printf("  it is the current engine: %s holds its jage, put that folder on your PATH once\n", path_hint().c_str());
    else std::printf("  jage engine use %s makes it the current engine\n", x.manifest.engine_commit.c_str());
    return 0;
}

int cmd_list(std::span<const std::string_view> args, bool json) {
    std::string feed, token_file, pin;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--from" && v) feed = std::string(args[++i]);
        else if (a == "--token-file" && v) token_file = std::string(args[++i]);
        else if (a == "--pin" && v) pin = std::string(args[++i]);
        else if (a == "--json") continue;
        else { std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data()); return 2; }
    }
    std::string error;
    if (!feed.empty()) {
        FeedSource source;
        FeedView view;
        if (!resolve_feed({}, feed, token_file, pin, source, error) || !read_feed_view({}, source, {}, view, error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::vector<FeedEntry> entries;
        for (const FeedIndex& c : view.classes) entries.insert(entries.end(), c.packages.begin(), c.packages.end());
        Array out;
        std::size_t n = 0;
        for (const FeedEntry& e : entries) {
            if (e.kind != kKindEngine || !e.part.empty()) continue;
            ++n;
            // the same engine's core and parts, by the system before the part's name
            Array parts;
            std::uint64_t core = 0;
            for (const FeedEntry& p : entries) {
                if (p.kind != kKindEngine || p.part.empty() || p.engine_commit != e.engine_commit || p.platform != e.platform + "-" + p.part) continue;
                if (p.part == kEngineCore) core = p.size;
                parts.emplace_back(Object{{"name", Value(p.part)}, {"file", Value(p.file)}, {"size", Value(p.size)}, {"sha256", Value(p.sha256)}});
            }
            if (json) out.emplace_back(Object{{"file", Value(e.file)}, {"system", Value(e.platform)}, {"commit", Value(e.engine_commit)}, {"version", Value(e.engine_version)}, {"class", Value(e.access)},
                                              {"sequence", Value(e.sequence)}, {"size", Value(e.size)}, {"sha256", Value(e.sha256)}, {"parts", Value(std::move(parts))}});
            else std::printf("%s: %s %s, class %s, %s%s, number %llu\n", e.file.c_str(), with_commit(e.engine_version, e.engine_commit).c_str(), e.platform.c_str(), e.access.c_str(), mib(e.size).c_str(),
                             core == 0 ? "" : (", its core " + download_size(core)).c_str(), static_cast<unsigned long long>(e.sequence));
        }
        if (json) std::printf("%s", core::json::write(Value(Object{{"feed", Value(feed)}, {"engines", Value(std::move(out))}})).c_str());
        else if (n == 0) std::printf("the feed %s holds no engine package\n", feed.c_str());
        return 0;
    }
    std::vector<InstalledEngine> list;
    std::vector<std::string> problems;
    if (!list_engines({}, list, problems, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (std::string folder, refused; !current_engine_folder({}, folder, refused)) problems.push_back("the current engine: " + refused);
    if (json) {
        Array out, bad;
        for (const InstalledEngine& x : list) out.push_back(engine_json(x));
        for (const std::string& p : problems) bad.emplace_back(p);
        std::printf("%s", core::json::write(Value(Object{{"home", Value(export_home())}, {"running", Value(engine_full_name())}, {"path", Value(path_hint())},
                                                         {"engines", Value(std::move(out))}, {"refused", Value(std::move(bad))}})).c_str());
        return 0;
    }
    for (const InstalledEngine& x : list) std::printf("%s\n", line(x).c_str());
    for (const std::string& p : problems) std::printf("refused %s\n", p.c_str());
    if (list.empty() && problems.empty()) std::printf("no engine is installed in %s\n", export_home().c_str());
    return problems.empty() ? 0 : 1;
}

int cmd_use(std::span<const std::string_view> args, bool json) {
    std::string commit;
    for (const std::string_view a : args) {
        if (a == "--json") continue;
        if (!a.starts_with("--") && commit.empty()) commit = std::string(a);
        else { std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data()); return 2; }
    }
    if (commit.empty()) return usage();
    InstalledEngine x;
    std::string error;
    if (!use_engine({}, commit, x, error)) { std::printf("engine use failed: %s\n", error.c_str()); return 1; }
    if (json) {
        Value v = engine_json(x);
        v.as_object().emplace_back("path", Value(path_hint()));
        std::printf("%s", core::json::write(v).c_str());
        return 0;
    }
    std::printf("the current engine is %s\n  %s holds its jage: put it on PATH once\n", line(x).c_str(), path_hint().c_str());
    return 0;
}

int cmd_remove(std::span<const std::string_view> args) {
    std::string commit;
    for (const std::string_view a : args) {
        if (!a.starts_with("--") && commit.empty()) commit = std::string(a);
        else { std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data()); return 2; }
    }
    if (commit.empty()) return usage();
    bool was_current = false;
    std::string error;
    if (!remove_engine({}, commit, was_current, error)) { std::printf("%s\n", error.c_str()); return 1; }
    std::printf("removed the engine %s%s\n", commit.c_str(), was_current ? "; it was the current engine, and none is now: jage engine use <commit> selects one" : "");
    return 0;
}

int cmd_verify(std::span<const std::string_view> args, bool json) {
    std::string target;
    for (const std::string_view a : args) {
        if (a == "--json") continue;
        if (!a.starts_with("--") && target.empty()) target = std::string(a);
        else { std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data()); return 2; }
    }
    InstalledEngine x;
    std::vector<std::string> mismatches;
    std::string error;
    bool ok = false;
    const bool archive = export_archive_name(target) || target.find('/') != std::string::npos || target.find('\\') != std::string::npos;
    std::string what = target;
    if (target.empty()) {
        bool packaged = false;
        ok = verify_running_engine(x, mismatches, packaged, error);
        what = "this engine's installation " + x.folder;
        if (ok && !packaged) {
            error = "this jage runs from " + x.folder + ", which no engine package installed: there is no signed manifest to verify it against";
            ok = false;
        }
    } else if (archive) {
        ok = verify_engine_archive(target, x, mismatches, error);
    } else {
        ok = verify_engine({}, target, x, mismatches, error);
    }
    if (!ok) {
        std::printf("%s\n", error.c_str());
        if (!x.app.empty()) std::printf("%s\n", detail::app_repair(x.app).c_str());
        return 1;
    }
    if (json) {
        Value v = engine_json(x);
        Array mm;
        for (const std::string& m : mismatches) mm.emplace_back(m);
        v.as_object().emplace_back("mismatches", Value(std::move(mm)));
        std::printf("%s", core::json::write(v).c_str());
        return 0;
    }
    for (const std::string& m : mismatches) std::printf("%s\n", m.c_str());
    std::printf("%s %s: %s\n", what.c_str(), mismatches.empty() ? "verifies" : "does not verify", line(x).c_str());
    if (!mismatches.empty() && !archive) std::printf("%s\n", detail::repair_advice(detail::package_home({}), x, mismatches).c_str());
    return mismatches.empty() ? 0 : 1;
}

// A commit's first digits or all of them, or the name of an engine with modules, which goes on after them.
bool keep_name(std::string_view name) {
    const std::size_t digits = std::min(name.find_first_not_of("0123456789abcdef"), name.size());
    return digits >= 7 && digits <= 40 && (digits == name.size() || engine_commit_name(name));
}

int cmd_update(std::span<const std::string_view> args) {
    EngineUpdateOptions o;
    std::string from, token_file, pin;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--from" && v) from = std::string(args[++i]);
        else if (a == "--token-file" && v) token_file = std::string(args[++i]);
        else if (a == "--pin" && v) pin = std::string(args[++i]);
        else if (a == "--keep" && v) { if (!keep_count(args[++i], o.keep)) { std::printf("--keep is a number of 1 or more\n"); return 2; } }
        else if (a == "--keep-commit" && v) {
            const std::string_view keep_commit = args[++i];
            if (!keep_name(keep_commit)) { std::printf("--keep-commit is a commit of 7 to 40 lower-case hex digits, or an engine's whole name (<commit>-m<hash>)\n"); return 2; }
            o.keep_commits.emplace_back(keep_commit);
        }
        else if (a == "--json" || a == "--progress") continue;
        else { std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data()); return 2; }
    }
    if (from.empty() && (!token_file.empty() || !pin.empty())) return usage("update");
    core::Progress progress(core::Progress::progress_requested(args));
    ProgressRecords sink(progress);
    if (progress.on()) o.progress = &sink;
    std::string error;
    if (!from.empty()) {
        FeedSource source;
        if (!resolve_feed({}, from, token_file, pin, source, error)) {
            if (progress.on()) return progress.refuse("engine update failed: " + error);
            std::printf("engine update failed: %s\n", error.c_str());
            return 1;
        }
        o.sources.push_back(std::move(source));
    }
    EngineUpdateResult r;
    if (!update_engine(o, r, error)) {
        if (progress.on()) return progress.refuse("engine update failed: " + error);
        // the new engine's own output first, so the last line is the sentence
        if (!r.output.empty()) std::printf("%s%s", r.output.c_str(), r.output.back() == '\n' ? "" : "\n");
        std::printf("engine update failed: %s\n", error.c_str());
        return 1;
    }
    if (std::ranges::find(args, "--json") != args.end() || progress.on()) {
        Array platforms, removed, warnings;
        for (const EngineUpdateStep& s : r.platforms) platforms.emplace_back(Object{{"platform", Value(s.platform)}, {"state", Value(s.state)}, {"detail", Value(s.detail)}});
        for (const std::string& c : r.removed) removed.emplace_back(c);
        for (const std::string& w : r.warnings) warnings.emplace_back(w);
        const Value doc(Object{{"updated", Value(r.updated)}, {"previous", Value(r.previous)}, {"engine", engine_json(r.engine)}, {"feed", Value(r.feed)},
                               {"platforms", Value(std::move(platforms))}, {"removed", Value(std::move(removed))}, {"warnings", Value(std::move(warnings))}, {"path", Value(path_hint())}});
        if (progress.on()) return progress.succeed(doc);
        std::printf("%s", core::json::write(doc).c_str());
        return 0;
    }
    if (r.updated) std::printf("current engine %s\n  from the feed %s\n", line(r.engine).c_str(), r.feed.c_str());
    for (const EngineUpdateStep& s : r.platforms) std::printf("  export package %s: %s, %s\n", s.platform.c_str(), s.state.c_str(), s.detail.c_str());
    for (const std::string& c : r.removed) std::printf("  removed the engine %s\n", c.c_str());
    for (const std::string& w : r.warnings) std::printf("  %s\n", w.c_str());
    if (!r.updated) {
        std::printf("the current engine %s is the newest the feeds offer. Nothing changed.\n", line(r.engine).c_str());
        return 0;
    }
    const bool removed = std::ranges::find(r.removed, r.previous) != r.removed.end();
    const std::string back = removed ? "jage engine install --from <feed> --commit " + r.previous + " --use" : "jage engine use " + r.previous;
    std::printf("updated the command line, editor and player from %s to %s. To go back, run %s\n",
                with_commit(r.previous_version, r.previous).c_str(), with_commit(r.engine.manifest.engine_version, r.engine.manifest.engine_commit).c_str(), back.c_str());
    return 0;
}

int cmd_metal_set(std::span<const std::string_view> args) {
    std::vector<std::string> caches;
    std::string out;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--out" && i + 1 < args.size()) out = args[++i];
        else if (!args[i].starts_with("-")) caches.push_back(platform::join(args[i], "cache/build/shaders-macos"));
        else return usage();
    }
    if (caches.empty() || out.empty()) return usage();
    MetalToolchain toolchain;
    std::string error;
    std::size_t libraries = 0;
    if (!find_metal_toolchain("/usr/bin/xcrun", {}, toolchain, error) || !write_metal_set(caches, toolchain.identity, out, libraries, error)) {
        std::printf("engine metal-set failed: %s\n", error.c_str());
        return 1;
    }
    // read back as a build reads it: what was written is a set this engine takes
    MetalSet set;
    std::string unread;
    if (!read_metal_set(out, set, &unread) || set.libraries.size() != libraries) {
        std::printf("engine metal-set failed: the written set does not read back (%s)\n", unread.c_str());
        return 1;
    }
    std::uint64_t whole = 0;
    for (const auto& [key, library] : set.libraries)
        for (const core::ChunkRange& r : library.chunks) whole += r.size;
    std::printf("wrote %zu Metal libraries of %s into %s: %llu bytes of libraries as a store of %llu bytes\n", libraries, toolchain.identity.c_str(), out.c_str(), static_cast<unsigned long long>(whole),
                static_cast<unsigned long long>(set.store_bytes));
    return 0;
}

int cmd_app(std::span<const std::string_view> args) {
    if (args.size() != 2 || args[0] != "--out" || args[1].empty()) return usage();
    std::string made, error;
    if (!make_engine_app(engine_root_directory(), args[1], made, error)) { std::printf("engine app failed: %s\n", error.c_str()); return 1; }
    std::printf("made %s\n", made.c_str());
    return 0;
}

int cmd_exec(std::span<const std::string_view> args) {
    if (args.size() < 2) return usage();
    const std::string_view commit = args[0];
    const std::span<const std::string_view> forward = args.subspan(1);
    int code = 1;
    std::string error;
    if (!exec_engine({}, commit, forward, code, error)) {
        std::printf("engine exec failed: %s\n", error.c_str());
        return 1;
    }
    return code;
}

int cmd_engine(std::span<const std::string_view> args) {
    if (args.empty()) return usage();
    const std::string_view sub = args[0];
    const std::span<const std::string_view> rest = args.subspan(1);
    if (sub == "exec") return cmd_exec(rest);
    if (sub == "update") return cmd_update(rest);
    bool json = false;
    for (const std::string_view a : args) json = json || a == "--json";
    if (sub == "pack") return cmd_pack(rest, json);
    if (sub == "install") return cmd_install(rest, json);
    if (sub == "list") return cmd_list(rest, json);
    if (sub == "use") return cmd_use(rest, json);
    if (sub == "remove") return cmd_remove(rest);
    if (sub == "verify") return cmd_verify(rest, json);
    if (sub == "part") return cmd_engine_part(rest);
    if (sub == "metal-set") return cmd_metal_set(rest);
    if (sub == "app") return cmd_app(rest);
    if (sub == "module") return cmd_engine_module(rest);
    if (sub == "devices") return cmd_engine_devices(rest);
    return usage();
}

std::string engine_help(std::span<const std::string_view> args) {
    if (!args.empty() && args.front() == "update") return core::usage_text(*core::find_command("update"));
    return {};
}

}  // namespace
}  // namespace jage::build

#define JAGE_ENGINE_UPDATE_OPTIONS "[--from <feed dir, URL or name> [--token-file <file>] [--pin <sha256>]] [--keep <n>] [--keep-commit <commit>]... [--json | --progress]"
#define JAGE_ENGINE_CODE_USE None

JAGE_COMMAND_HELP("engine", "build",
             "engine packages: the folder cmake --install writes packed into one signed archive per system and engine commit (class public or licensed), into a feed also as its core and each "
             "part apart (dotnet, aot, player, character, fonts-cjk); installed per user beside other versions from an archive, a folder feed or a feed service, from a feed the core alone "
             "unless --full or --part names more, one of them made current through the link current that a shell's PATH names; exec runs another installed engine's jage on this shell's streams without touching current; "
             "part lists the parts of the engine this jage runs from or --commit names with the size of each, installs one from another installed engine, the engine's feed or --from, "
             "checked against the engine's signed manifest, or removes it; a command that needs a part fetches it once by itself; "
             "verify checks an installed engine, an archive or, without an argument, the installation this jage runs from, which every install checks first; "
             "update installs the newest engine the feeds offer beside the current one, has its own jage check it and install the export packages of the current engine's platforms, "
             "then switches and removes all but the newest --keep (2) engines, never the running one or a --keep-commit; "
             "metal-set writes the Metal libraries the last macOS builds of the named projects used into the folder an engine ships them from (share/jage/metal) as one store of chunks and set.json, so a Mac without Xcode builds a game of these shaders; "
             "app makes the running engine one thing to double-click, JAGE.app on macOS and the folder JAGE with JAGE.exe on Windows (manual 01); "
             "module manages the tools of other publishers a platform needs in the tool home every installed engine shares (manual 28, \"Platform modules\"): "
             "list shows each platform's state, plan the archives an install reads, licence the texts a user accepts before an install, install downloads or reads them from --archives, "
             "checks size and SHA-256, unpacks and checks each part, verify counts each part's files, remove deletes parts, needs prints every part this engine pins, "
             "prune deletes the parts no installed engine needs; "
             "devices lists a platform's connected devices (android when --platform is absent), each with its state; an Android device is asked for its version and ABIs, and whether a build of the project "
             "installs on it, only when --device or ANDROID_SERIAL names it; the adb is --sdk's, else ANDROID_HOME's, else the module's (manual 28, \"Devices and Build & Run\")",
             "pack [--root <install dir>] (--out <file> | --feed <dir> [--keep <n> [--keep-commit <commit>]...]) [--symbols <dir>] [--class public|licensed] [--json] | "
             "install (--from <archive> | --from <feed dir, URL or name> [--commit <commit>] [--version <version>] [--token-file <file>] [--pin <sha256>] [--full] | --commit <commit> | --version <version>) [(--part | --component) <name>]... [--use] [--json | --progress] | "
             "list [--from <feed dir, URL or name> [--token-file <file>] [--pin <sha256>]] [--json] | "
             "use <commit> [--json] | exec <commit> <command...> | remove <commit> | verify [<commit> | <archive>] [--json] | "
             "update " JAGE_ENGINE_UPDATE_OPTIONS " | "
             "part list [--commit <commit>] [--json] | part install <part>... [--commit <commit>] [--from <archive, feed dir, URL or name> [--token-file <file>] [--pin <sha256>] | --access-file <file>] [--json | --progress] | "
             "part remove <part>... [--commit <commit>] [--json] | "
             "metal-set <project>... --out <dir> | app --out <dir> | "
             "module list [--project <dir>] [--json] | module plan <platform|package.name> [--project <dir>] [--json] | module licence <platform|package.name> [--project <dir>] [--archives <dir>] [--json] | "
             "module install <platform|package.name> [--project <dir>] [--part <id>]... [--archives <dir>] [--accept-licence <id>=<sha256 prefix>]... [--json | --progress] | "
             "module verify <platform|package.name> [--project <dir>] [--json] | module remove <platform|package.name> [--project <dir>] [--part <id>]... [--json] | module needs [--json] | module prune [--dry-run] [--json] | "
             "module fix <platform> --finding <id> [--project <dir>] [--archives <dir>] [--json | --progress] | "
             "devices [--platform <platform>] [--project <dir>] [--sdk <dir>] [--device <serial|name>] [--json]",
             &jage::build::cmd_engine, &jage::build::engine_help, JAGE_ENGINE_CODE_USE,
             {.values = "keep keep-commit class commit version pin part accept-licence finding platform device component",
              .paths = "root out feed symbols from token-file access-file project archives sdk",
              .flags = "json full use progress dry-run"});

JAGE_COMMAND("update", "build",
             "update the command line, editor and player (jage engine update). Install the newest engine the feeds offer, check it and carry over export packages before switching. "
             "Keep the newest --keep (2) engines, the running engine and any --keep-commit",
             JAGE_ENGINE_UPDATE_OPTIONS, &jage::build::cmd_update, JAGE_ENGINE_CODE_USE,
             {.values = "pin keep keep-commit", .paths = "from token-file", .flags = "json progress"});

#undef JAGE_ENGINE_CODE_USE
#undef JAGE_ENGINE_UPDATE_OPTIONS
