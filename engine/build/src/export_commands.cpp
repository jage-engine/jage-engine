// jage export: pack, install, list, remove, verify, add to a feed, the feeds this user reads and what they offer (manual 28); the MCP tool cli.export is its twin.
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include "package_internal.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/feed.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/secret.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

std::string mib(std::uint64_t bytes) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f MiB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return buf;
}

std::uint64_t total(const ExportManifest& m) {
    std::uint64_t n = 0;
    for (const ExportFile& f : m.files) n += f.size;
    return n;
}

std::string joined(const std::vector<std::string>& list) {
    std::string s;
    for (const std::string& x : list) s += (s.empty() ? "" : ", ") + x;
    return s;
}

// the systems the package's exporter plug-in has a module for, empty where the engine builds the platform itself
std::string plugin_hosts(const ExportManifest& m) {
    std::vector<std::string> hosts;
    for (const auto& [host, path] : m.plugins) hosts.push_back(host);
    return joined(hosts);
}

Value manifest_json(const ExportManifest& m, std::string_view signing) {
    Array hosts, tools;
    for (const std::string& h : m.hosts) hosts.emplace_back(h);
    for (const HostTool& t : m.tools) tools.emplace_back(Object{{"name", Value(t.name)}, {"version", Value(t.version)}, {"purpose", Value(t.purpose)}});
    return Value(Object{{"platform", Value(m.platform)}, {"display_name", Value(m.display_name)}, {"family", Value(m.family)}, {"graphics", Value(m.graphics)},
                        {"engine", Value(m.engine_version)}, {"commit", Value(m.engine_commit)}, {"compatible", Value(m.compatible_from.empty() ? std::string() : m.compatible_from + ".." + m.compatible_below)},
                        {"class", Value(m.access)}, {"signing", Value(signing)}, {"hosts", Value(std::move(hosts))}, {"tools", Value(std::move(tools))},
                        {"files", Value(static_cast<std::uint64_t>(m.files.size()))}, {"bytes", Value(total(m))}, {"exporter_plugin", Value(plugin_hosts(m))}});
}

std::string binding(const ExportManifest& m) { return m.compatible_from.empty() ? "bound to its commit" : "for " + m.compatible_from + " up to below " + m.compatible_below; }

std::string line(const ExportManifest& m, std::string_view signing) {
    return m.platform + " (" + m.display_name + ") engine " + m.engine_version + "+" + m.engine_commit + ", " + binding(m) + ", class " +
           m.access + ", " + vouched_by(signing) + ", builds on " + joined(m.hosts) + (m.plugins.empty() ? std::string() : ", exporter plug-in for " + plugin_hosts(m)) + ", " +
           std::to_string(m.files.size()) + " files, " + mib(total(m));
}

void print_tools(const ExportManifest& m) {
    for (const HostTool& t : m.tools) std::printf("  needs %s%s: %s\n", t.name.c_str(), t.version.empty() ? "" : (" " + t.version).c_str(), t.purpose.c_str());
}

int usage() {
    std::fputs(core::usage_text(*core::find_command("export")).c_str(), stdout);
    return 2;
}

bool keep_count(std::string_view text, std::uint32_t& out) {
    if (text.empty() || text.size() > 6 || text.find_first_not_of("0123456789") != std::string_view::npos) return false;
    out = 0;
    for (const char c : text) out = out * 10 + static_cast<std::uint32_t>(c - '0');
    return out > 0;
}

Value feed_entry_json(const FeedEntry& e) {
    return Value(Object{{"file", Value(e.file)}, {"kind", Value(e.kind)}, {"platform", Value(e.platform)}, {"class", Value(e.access)}, {"engine", Value(e.engine_version)},
                        {"commit", Value(e.engine_commit)}, {"compatible", Value(e.compatible_from.empty() ? std::string() : e.compatible_from + ".." + e.compatible_below)},
                        {"sequence", Value(e.sequence)}, {"size", Value(e.size)}, {"sha256", Value(e.sha256)}});
}

std::string feed_entry_line(const FeedEntry& e) {
    return e.file + ": " + e.kind + " " + e.platform + " engine " + e.engine_version + "+" + e.engine_commit + ", " +
           (e.compatible_from.empty() ? std::string("bound to its commit") : "for " + e.compatible_from + " up to below " + e.compatible_below) + ", class " + e.access + ", " + mib(e.size) +
           ", number " + std::to_string(e.sequence);
}

int cmd_pack(std::span<const std::string_view> args, bool json) {
    ExportPackOptions o;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--runtime" && v) o.runtime = std::string(args[++i]);
        else if (a == "--out" && v) o.out = std::string(args[++i]);
        else if (a == "--feed" && v) o.feed = std::string(args[++i]);
        else if (a == "--class" && v) o.access = std::string(args[++i]);
        else if (a == "--compatible" && v) o.compatible = std::string(args[++i]);
        else if (a == "--host" && v) o.hosts.emplace_back(args[++i]);
        else if (a == "--keep" && v) { if (!keep_count(args[++i], o.keep)) { std::printf("--keep is a number of 1 or more\n"); return 2; } }
        else if (a == "--keep-commit" && v) {
            if (!feed_keep_commit_valid(args[++i])) { std::printf("--keep-commit is a commit of 7 to 40 lower-case hex digits, with engine modules -m and 12 more\n"); return 2; }
            o.keep_commits.emplace_back(args[i]);
        }
        else if (a == "--exporter" && v) o.exporter = std::string(args[++i]);
        else if (a == "--listed" && v) o.listed = std::string(args[++i]);
        else if (a == "--address" && v) o.address = std::string(args[++i]);
        else if (a == "--json") continue;
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    if (o.runtime.empty()) return usage();
    ExportPackResult r;
    std::string error;
    if (!pack_export(o, r, error)) { std::printf("export pack failed: %s\n", error.c_str()); return 1; }
    if (json) {
        Value v = manifest_json(r.manifest, r.signing);
        v.as_object().emplace_back("archive", Value(r.archive));
        v.as_object().emplace_back("size", Value(r.size));
        v.as_object().emplace_back("sha256", Value(r.sha256));
        if (!o.feed.empty()) detail::add_pruned_json(v.as_object(), r.pruned);
        std::printf("%s", core::json::write(v).c_str());
        return 0;
    }
    std::printf("packed %s\n  %s, %s, SHA-256 %s\n", line(r.manifest, r.signing).c_str(), r.archive.c_str(), mib(r.size).c_str(), r.sha256.c_str());
    print_tools(r.manifest);
    for (const std::string& l : detail::pruned_lines(r.pruned)) std::printf("%s\n", l.c_str());
    return 0;
}

int cmd_install(std::span<const std::string_view> args, bool json) {
    ExportInstallOptions o;
    std::string token_file, pin;
    std::vector<std::string> key_files;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--from" && v) o.from = std::string(args[++i]);
        else if (a == "--key-file" && v) key_files.emplace_back(args[++i]);
        else if (a == "--token-file" && v) token_file = std::string(args[++i]);
        else if (a == "--pin" && v) pin = std::string(args[++i]);
        else if (a == "--json" || a == "--progress") continue;
        else if (!a.starts_with("--") && o.platform.empty()) o.platform = std::string(a);
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    if (o.from.empty() && o.platform.empty()) return usage();
    core::Progress progress(core::Progress::progress_requested(args));
    ProgressRecords records(progress);
    ProgressSink* const sink = progress.on() ? &records : nullptr;
    if (!key_files.empty()) o.key_file = key_files.front();
    InstalledExport x;
    std::vector<InstalledExport> more;
    std::string error;
    bool installed = false, listed = false;
    const bool archive = !o.from.empty() && !is_feed_url(o.from) && ((platform::exists(o.from) && !platform::is_directory(o.from)) || export_archive_name(o.from));
    if (archive && key_files.size() > 1) { std::printf("an archive is of one class: one --key-file\n"); return 2; }
    if (archive) {
        installed = report_progress(sink, "install " + o.from, 0, 0, error) && install_export(o, x, error);
    } else if (!o.from.empty()) {
        FeedSource source;
        installed = resolve_feed({}, o.from, token_file, pin, source, error) && install_export_from_feed({}, source, o.platform, key_files, x, error, nullptr, sink);
    } else {
        // the players of this engine's own release first: for Android those the project in this folder asks for
        installed = install_listed_players({}, o.platform, android::project_abis(platform::current_directory()), more, listed, error, sink);
        if (installed) { x = std::move(more.front()); more.erase(more.begin()); }
        else if (!listed) installed = install_export_from_feeds({}, o.platform, key_files, x, error, sink);
    }
    if (!installed) {
        if (progress.on()) return progress.refuse("export install failed: " + error);
        std::printf("export install failed: %s\n", error.c_str());
        return 1;
    }
    if (json || progress.on()) {
        Value v = manifest_json(x.manifest, x.signing);
        v.as_object().emplace_back("folder", Value(x.folder));
        if (!more.empty()) {
            Array also;
            for (const InstalledExport& m : more) {
                also.push_back(manifest_json(m.manifest, m.signing));
                also.back().as_object().emplace_back("folder", Value(m.folder));
            }
            v.as_object().emplace_back("also", Value(std::move(also)));
        }
        if (progress.on()) return progress.succeed(v);
        std::printf("%s", core::json::write(v).c_str());
        return 0;
    }
    std::printf("installed %s\n  in %s\n", line(x.manifest, x.signing).c_str(), x.folder.c_str());
    for (const InstalledExport& m : more) std::printf("installed %s\n  in %s\n", line(m.manifest, m.signing).c_str(), m.folder.c_str());
    print_tools(x.manifest);
    return 0;
}

int cmd_list(std::span<const std::string_view> args, bool json) {
    std::string feed, token_file, pin;
    std::vector<std::string> key_files;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--from" && v) feed = std::string(args[++i]);
        else if (a == "--key-file" && v) key_files.emplace_back(args[++i]);
        else if (a == "--token-file" && v) token_file = std::string(args[++i]);
        else if (a == "--pin" && v) pin = std::string(args[++i]);
        else if (a == "--json") continue;
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    std::string error;
    if (!feed.empty()) {
        FeedSource source;
        FeedView view;
        if (!resolve_feed({}, feed, token_file, pin, source, error) || !read_feed_view({}, source, key_files, view, error)) { std::printf("%s\n", error.c_str()); return 1; }
        Array out, keys;
        std::size_t n = 0;
        for (const FeedIndex& c : view.classes)
            for (const FeedEntry& e : c.packages) {
                if (e.kind != kKindExport) continue;
                ++n;
                if (json) out.push_back(feed_entry_json(e));
                else std::printf("%s\n", feed_entry_line(e).c_str());
            }
        for (const std::string& k : view.needs_key) {
            if (json) keys.emplace_back(k);
            else std::printf("class %s: this user holds no key of it (--key-file, or install a package of it with its key file)\n", k.c_str());
        }
        if (json) std::printf("%s", core::json::write(Value(Object{{"feed", Value(source.location)}, {"packages", Value(std::move(out))}, {"needs_key", Value(std::move(keys))}})).c_str());
        else if (n == 0 && view.needs_key.empty()) std::printf("the feed %s offers no export package\n", source.location.c_str());
        return 0;
    }
    std::vector<InstalledExport> list;
    std::vector<std::string> problems;
    if (!list_exports({}, list, problems, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (json) {
        Array out, bad;
        for (const InstalledExport& x : list) {
            Value v = manifest_json(x.manifest, x.signing);
            v.as_object().emplace_back("folder", Value(x.folder));
            out.push_back(std::move(v));
        }
        for (const std::string& p : problems) bad.emplace_back(p);
        std::printf("%s", core::json::write(Value(Object{{"home", Value(export_home())}, {"engine", Value(engine_full_name())}, {"packages", Value(std::move(out))}, {"refused", Value(std::move(bad))}})).c_str());
        return 0;
    }
    for (const InstalledExport& x : list) std::printf("%s\n", line(x.manifest, x.signing).c_str());
    for (const std::string& p : problems) std::printf("refused %s\n", p.c_str());
    if (list.empty() && problems.empty()) std::printf("no export package is installed for engine %s in %s\n", engine_full_name().c_str(), export_home().c_str());
    return problems.empty() ? 0 : 1;
}

int cmd_remove(std::span<const std::string_view> args, bool json) {
    std::string platform_name, key;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--key" && i + 1 < args.size()) key = std::string(args[++i]);
        else if (a == "--json") continue;
        else if (!a.starts_with("--") && platform_name.empty()) platform_name = std::string(a);
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    if (platform_name.empty() == key.empty()) return usage();
    std::string error;
    if (!key.empty()) {
        if (!remove_export_key({}, key, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (json) std::printf("%s", core::json::write(Value(Object{{"key", Value(key)}})).c_str());
        else std::printf("removed the key of %s\n", key.c_str());
        return 0;
    }
    std::string removed;
    if (!remove_export({}, platform_name, removed, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (json) std::printf("%s", core::json::write(Value(Object{{"platform", Value(platform_name)}, {"removed", Value(removed)}})).c_str());
    else std::printf("removed the export package of %s for engine %s\n", platform_name.c_str(), engine_full_name().c_str());
    return 0;
}

int cmd_verify(std::span<const std::string_view> args, bool json) {
    std::string target, key_file;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--key-file" && i + 1 < args.size()) key_file = std::string(args[++i]);
        else if (a == "--json") continue;
        else if (!a.starts_with("--") && target.empty()) target = std::string(a);
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    if (target.empty()) return usage();
    InstalledExport x;
    std::vector<std::string> mismatches;
    std::string error;
    // a file is an archive checked as an install checks it; a name is an installed package
    const bool archive = export_archive_name(target) || target.find('/') != std::string::npos;
    if (!archive && !key_file.empty()) { std::printf("--key-file goes with an archive: an installed package's key was kept at its install\n"); return 2; }
    const bool ok = archive ? verify_export_archive(target, key_file, {}, x, mismatches, error) : verify_export({}, target, x, mismatches, error);
    if (!ok) { std::printf("%s\n", error.c_str()); return 1; }
    if (json) {
        Value v = manifest_json(x.manifest, x.signing);
        Array mm;
        for (const std::string& m : mismatches) mm.emplace_back(m);
        v.as_object().emplace_back("mismatches", Value(std::move(mm)));
        std::printf("%s", core::json::write(v).c_str());
        return 0;
    }
    for (const std::string& m : mismatches) std::printf("%s\n", m.c_str());
    std::printf("%s %s: %s\n", target.c_str(), mismatches.empty() ? "verifies" : "does not verify", line(x.manifest, x.signing).c_str());
    return mismatches.empty() ? 0 : 1;
}

int cmd_add(std::span<const std::string_view> args, bool json) {
    std::string feed, key_file;
    std::uint32_t keep = 0;
    std::vector<std::string> archives, keep_commits;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--feed" && v) feed = std::string(args[++i]);
        else if (a == "--key-file" && v) key_file = std::string(args[++i]);
        else if (a == "--keep" && v) { if (!keep_count(args[++i], keep)) { std::printf("--keep is a number of 1 or more\n"); return 2; } }
        else if (a == "--keep-commit" && v) {
            if (!feed_keep_commit_valid(args[++i])) { std::printf("--keep-commit is a commit of 7 to 40 lower-case hex digits, with engine modules -m and 12 more\n"); return 2; }
            keep_commits.emplace_back(args[i]);
        }
        else if (a == "--json") continue;
        else if (!a.starts_with("--")) archives.emplace_back(a);
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    if (feed.empty() || archives.empty()) return usage();
    std::vector<FeedEntry> added;
    FeedPruned pruned;
    std::string error;
    if (!add_to_feed(feed, archives, key_file, keep, added, error, keep_commits, &pruned)) { std::printf("export add failed: %s\n", error.c_str()); return 1; }
    if (json) {
        Array out;
        for (const FeedEntry& e : added) out.push_back(feed_entry_json(e));
        Object o{{"feed", Value(feed)}, {"added", Value(std::move(out))}};
        detail::add_pruned_json(o, pruned);
        std::printf("%s", core::json::write(Value(std::move(o))).c_str());
        return 0;
    }
    for (const FeedEntry& e : added) std::printf("added %s\n", feed_entry_line(e).c_str());
    for (const std::string& l : detail::pruned_lines(pruned)) std::printf("%s\n", l.c_str());
    return 0;
}

Value state_json(const PlatformState& r) {
    return Value(Object{{"platform", Value(r.platform)}, {"display_name", Value(r.display_name)}, {"state", Value(r.state)}, {"class", Value(r.access)}, {"feed", Value(r.feed)},
                        {"file", Value(r.file)}, {"size", Value(r.size)}, {"release", Value(r.listed)}, {"detail", Value(r.detail)}});
}

int cmd_available(std::span<const std::string_view> args, bool json) {
    std::string feed, token_file, pin;
    std::vector<std::string> key_files;
    bool local = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--from" && v) feed = std::string(args[++i]);
        else if (a == "--local") local = true;
        else if (a == "--key-file" && v) key_files.emplace_back(args[++i]);
        else if (a == "--token-file" && v) token_file = std::string(args[++i]);
        else if (a == "--pin" && v) pin = std::string(args[++i]);
        else if (a == "--json") continue;
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    std::vector<FeedSource> sources;
    std::string error;
    if (local && !feed.empty()) { std::printf("--local reads no feed: it goes without --from\n"); return 2; }
    if (!feed.empty()) {
        FeedSource one;
        if (!resolve_feed({}, feed, token_file, pin, one, error)) { std::printf("%s\n", error.c_str()); return 1; }
        sources.push_back(std::move(one));
    } else if (!local && !read_feed_sources({}, sources, error)) {
        std::printf("%s\n", error.c_str());
        return 1;
    }
    std::vector<PlatformState> rows;
    std::vector<std::string> problems;
    if (!platform_states({}, sources, key_files, rows, problems, error, android::project_abis(platform::current_directory()))) { std::printf("%s\n", error.c_str()); return 1; }
    if (json) {
        Array out, bad;
        for (const PlatformState& r : rows) out.push_back(state_json(r));
        for (const std::string& pr : problems) bad.emplace_back(pr);
        std::printf("%s", core::json::write(Value(Object{{"engine", Value(engine_full_name())}, {"platforms", Value(std::move(out))}, {"problems", Value(std::move(bad))}})).c_str());
        return 0;
    }
    for (const PlatformState& r : rows) {
        if (r.platform.empty()) { std::printf("class %s from %s: %s, %s\n", r.access.c_str(), r.feed.c_str(), r.state.c_str(), r.detail.c_str()); continue; }
        std::printf("%s (%s): %s", r.platform.c_str(), r.display_name.empty() ? r.platform.c_str() : r.display_name.c_str(), r.state.c_str());
        if (!r.access.empty()) std::printf(", class %s", r.access.c_str());
        if (!r.feed.empty()) std::printf(", from %s", r.feed.c_str());
        if (r.listed) std::printf(", %s", download_size(r.size).c_str());
        if (!r.detail.empty()) std::printf(", %s", r.detail.c_str());
        std::printf("\n");
    }
    for (const std::string& pr : problems) std::printf("problem: %s\n", pr.c_str());
    if (sources.empty() && !local && std::ranges::none_of(rows, [](const PlatformState& r) { return r.listed; })) std::printf("no feed is configured: jage export feeds add <name> <folder or URL>\n");
    return problems.empty() ? 0 : 1;
}

int cmd_feeds(std::span<const std::string_view> args, bool json) {
    if (args.empty()) return usage();
    const std::string_view sub = args[0];
    FeedSource s;
    std::string access_file;
    std::vector<std::string> positional;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--token-file" && v) s.token_file = std::string(args[++i]);
        else if (a == "--pin" && v) s.pin = std::string(args[++i]);
        else if (a == "--access-file" && v) access_file = std::string(args[++i]);
        else if (a == "--json") continue;
        else if (!a.starts_with("--")) positional.emplace_back(a);
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    std::string error;
    if (sub == "add" && positional.size() == 1 && !access_file.empty()) {
        // the access file names the service and the pin; it is referenced where it lies and read at each use
        if (!s.token_file.empty() || !s.pin.empty()) { std::printf("--access-file names the token and the pin itself\n"); return 2; }
        if (!feed_source_from_access(access_file, positional[0], s, error) || !add_feed_source({}, s, error)) { std::printf("export feeds add failed: %s\n", error.c_str()); return 1; }
        std::printf("added the feed %s: %s, its token and pin read from %s\n", s.name.c_str(), s.location.c_str(), s.token_file.c_str());
        return 0;
    }
    if (sub == "add" && positional.size() == 2 && access_file.empty()) {
        s.name = positional[0];
        s.location = positional[1];
        if (!add_feed_source({}, s, error)) { std::printf("export feeds add failed: %s\n", error.c_str()); return 1; }
        std::printf("added the feed %s: %s\n", s.name.c_str(), positional[1].c_str());
        return 0;
    }
    if (sub == "remove" && positional.size() == 1) {
        if (!remove_feed_source({}, positional[0], error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("removed the feed %s\n", positional[0].c_str());
        return 0;
    }
    if (sub == "forget" && positional.size() == 1) {
        // a configured feed's name, a folder or a URL; nothing remembered for it is an error, never a silent success
        std::string location = is_feed_url(positional[0]) ? positional[0] : platform::normalize(positional[0]);
        std::vector<FeedSource> list;
        if (!read_feed_sources({}, list, error)) { std::printf("%s\n", error.c_str()); return 1; }
        for (const FeedSource& f : list)
            if (f.name == positional[0]) location = f.location;
        std::size_t forgotten = 0;
        if (!forget_feed_generations({}, location, error, &forgotten)) { std::printf("%s\n", error.c_str()); return 1; }
        if (forgotten == 0) { std::printf("no generation is remembered for %s (jage export feeds list names the configured feeds)\n", feed_location(location).c_str()); return 1; }
        std::printf("forgot the index generations read from %s\n", feed_location(location).c_str());
        return 0;
    }
    if (sub == "list" && positional.empty()) {
        std::vector<FeedSource> list;
        if (!read_feed_sources({}, list, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (json) {
            Array out;
            for (const FeedSource& f : list) out.emplace_back(Object{{"name", Value(f.name)}, {"location", Value(f.location)}, {"token_file", Value(f.token_file)}, {"pin", Value(f.pin)}});
            std::printf("%s", core::json::write(Value(Object{{"feeds", Value(std::move(out))}})).c_str());
            return 0;
        }
        for (const FeedSource& f : list) std::printf("%s: %s%s%s\n", f.name.c_str(), f.location.c_str(), f.token_file.empty() ? "" : (", token in " + f.token_file).c_str(), f.pin.empty() ? "" : ", pinned");
        if (list.empty()) std::printf("no feed is configured\n");
        return 0;
    }
    return usage();
}

int cmd_export(std::span<const std::string_view> args) {
    if (args.empty()) return usage();
    bool json = false;
    for (const std::string_view a : args) json = json || a == "--json";
    const std::string_view sub = args[0];
    const std::span<const std::string_view> rest = args.subspan(1);
    if (sub == "pack") return cmd_pack(rest, json);
    if (sub == "install") return cmd_install(rest, json);
    if (sub == "list") return cmd_list(rest, json);
    if (sub == "remove") return cmd_remove(rest, json);
    if (sub == "verify") return cmd_verify(rest, json);
    if (sub == "add") return cmd_add(rest, json);
    if (sub == "available") return cmd_available(rest, json);
    if (sub == "feeds") return cmd_feeds(rest, json);
    return usage();
}

}  // namespace
}  // namespace jage::build

JAGE_COMMAND("export", "build",
             "export packages: a platform's player runtime packed into one signed archive per platform and engine commit (access class public, licensed or nda:<vendor>), with the platform's exporter as a plug-in where the engine does not build it, "
             "bound to the engine commit it was built with unless it states a range, installed per user from an archive, a folder feed or a feed service and verified at install and at every jage build that takes it; list, remove and verify the installed ones; "
             "add archives packed elsewhere, export or engine packages, to the folder feed of their class, which with --keep keeps the newest of each kind and platform, every released version and every commit --keep-commit or the feed's keep-commits.txt names; the feeds this user reads, and every platform's state for this user (installed, available, needs-licence, needs-key, not-offered)",
             "pack --runtime <dir> (--out <file> | --feed <dir> [--keep <n> [--keep-commit <commit>]...]) [--listed <players.json> --address <URL>] [--exporter <descriptor>] [--class public|licensed|nda:<vendor>] [--compatible <from>..<below>] [--host <platform>]... [--json] | "
             "install (--from <archive> [--key-file <file>] | <platform> [--from <feed dir, URL or name>] [--token-file <file>] [--pin <sha256>] [--key-file <file>]...) [--json | --progress] | "
             "list [--from <feed dir, URL or name> [--token-file <file>] [--pin <sha256>] [--key-file <file>]...] [--json] | remove (<platform> | --key nda:<vendor>) [--json] | "
             "verify (<platform> | <archive> [--key-file <file>]) [--json] | add <archive>... --feed <dir> [--keep <n> [--keep-commit <commit>]...] [--key-file <file>] [--json] | "
             "available [--local | --from <feed dir, URL or name> [--token-file <file>] [--pin <sha256>]] [--key-file <file>]... [--json] | "
             "feeds (add <name> <folder or URL> [--token-file <file>] [--pin <sha256>] | add <name> --access-file <file> | list [--json] | remove <name> | forget <name, folder or URL>)",
             &jage::build::cmd_export, None,
             {.values = "keep keep-commit class compatible host pin key address",
              .paths = "runtime out feed listed exporter from key-file token-file access-file",
              .flags = "json progress local"});
