#include "jage/assets/assets.hpp"
#include "jage/assets/packages.hpp"
#include "jage/build/build.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/package_archive.hpp"
#include "jage/build/package_feed.hpp"
#include "jage/build/package_git.hpp"
#include "jage/build/package_resolve.hpp"
#include "jage/core/command.hpp"
#include "jage/core/project_json.hpp"
#include "jage/core/semver.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "package_internal.hpp"
#include "package_steps.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project_lock.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>

namespace jage::build {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
using Mode = assets::ProjectPackages::Mode;

std::string text_of(const Value& v, std::string_view key) {
    const Value* x = v.find(key);
    return x != nullptr && x->type() == Type::String ? x->as_string() : std::string();
}
// How a command answers: text, one JSON value, or with --progress the records of manual 02's progress form, the answer the last.
struct Reply {
    bool json = false, progress = false;
    core::Progress* records = nullptr;
};
// package_command_json's answer: the JSON value and the sentence land here instead of on stdout.
struct Capture {
    Value* value = nullptr;
    std::string* sentence = nullptr;
};
constinit thread_local Capture* t_capture = nullptr;
int refuse(const Reply& reply, const std::string& sentence) {
    if (t_capture != nullptr) { *t_capture->sentence = sentence; return 1; }
    if (reply.progress && reply.records != nullptr) return reply.records->refuse(sentence);
    std::printf("%s\n", sentence.c_str());
    return 1;
}
int usage(const std::string& why) {
    if (t_capture != nullptr) { *t_capture->sentence = why; return 2; }
    std::printf("%s\n", why.c_str());
    std::fputs(core::usage_text(*core::find_command("package")).c_str(), stdout);
    return 2;
}
// One writer per project across processes (scene::ProjectLock): a second writing command is refused naming the first's command and process.
struct ProjectWriteLock {
    scene::ProjectLock lock;
    bool acquire(const std::string& project, std::string_view action, std::string& refusal) {
        if (lock.acquire(project, "jage package " + std::string(action), refusal)) return true;
        if (lock.busy()) refusal = "another writer of the project runs on " + project + ": " + lock.holder() + "; run this again when it ends";
        return false;
    }
};
Value range_value(const assets::PackageRange& r) { return Value(Object{{"from", Value(r.from)}, {"below", Value(r.below)}}); }
bool relative_folder(std::string_view s) {
    return !s.empty() && !platform::is_absolute(s, platform::PathForm::Windows) && s.find('\\') == std::string_view::npos && s.find(':') == std::string_view::npos;
}

// The top folders of the game's own assets, which a package prefix may only meet through declared overrides.
std::vector<std::string> game_folders(const std::string& project) {
    std::vector<std::string> out;
    std::vector<platform::FileInfo> entries;
    if (platform::list_directory(platform::join(project, "assets"), entries))
        for (const platform::FileInfo& e : entries) if (e.directory) out.push_back(e.name);
    std::ranges::sort(out);
    return out;
}

// The bytes of the regular files below a folder, links not followed; 0 when it is not there.
std::int64_t folder_bytes(const std::string& folder) {
    std::int64_t total = 0;
    std::vector<std::string> queued{folder};
    while (!queued.empty()) {
        const std::string at = std::move(queued.back());
        queued.pop_back();
        std::vector<platform::FileInfo> entries;
        if (!platform::list_directory(at, entries)) continue;
        for (const platform::FileInfo& e : entries) {
            if (e.link) continue;
            if (e.directory) queued.push_back(platform::join(at, e.name));
            else total += static_cast<std::int64_t>(e.size);
        }
    }
    return total;
}

// The previous lock's row of a git dependency when it was locked from the same URL, rev and subfolder.
const assets::LockedPackage* git_kept(const assets::PackageLock* previous, const Value& row) {
    const assets::LockedPackage* l = previous != nullptr ? assets::locked_package(*previous, text_of(row, "name")) : nullptr;
    if (l == nullptr || l->source != "git" || l->git != text_of(row, "git") || l->rev != text_of(row, "rev") || l->subfolder != text_of(row, "subfolder")) return nullptr;
    return l;
}

// The resolver's view of the rows: a path row's folder read as it is, a git row as this command fetched it or the previous lock holds it.
bool roots_of(const std::string& project, const Value& rows, const assets::PackageLock* previous, const std::map<std::string, assets::LockedPackage>& fetched,
              std::vector<PackageRoot>& out, std::string& refusal) {
    out.clear();
    for (const Value& row : rows.as_array()) {
        PackageRoot r;
        r.name = text_of(row, "name");
        r.feed = text_of(row, "feed");
        r.prefix = text_of(row, "prefix");
        if (const Value* o = row.find("overrides")) for (const Value& x : o->as_array()) r.overrides.push_back(x.as_string());
        if (const Value* range = row.find("range")) {
            r.source = "range";
            r.range = {text_of(*range, "from"), text_of(*range, "below")};
        } else if (row.find("path") != nullptr) {
            r.source = "path";
            assets::PackageDescriptor d;
            const std::string path = text_of(row, "path");
            if (!assets::read_package_descriptor(platform::normalize(platform::join(project, path)), d, refusal)) return false;
            if (d.name != r.name) { refusal = "dependency " + r.name + " names the folder " + path + ", which holds the package " + d.name; return false; }
            r.fixed = assets::LockedPackage{};
            r.fixed.name = d.name; r.fixed.version = d.version; r.fixed.source = "path"; r.fixed.path = path; r.fixed.prefix = d.prefix;
            r.fixed.has_engine = d.has_engine; r.fixed.engine = d.engine; r.fixed.dependencies = d.dependencies; r.fixed.tool_files = d.tool_files;
        } else {
            r.source = "git";
            if (const auto got = fetched.find(r.name); got != fetched.end()) r.fixed = got->second;
            else if (const assets::LockedPackage* locked = git_kept(previous, row)) r.fixed = *locked;
            else { refusal = "dependency " + r.name + " names the git source " + text_of(row, "git") + ", which was not fetched"; return false; }
        }
        out.push_back(std::move(r));
    }
    return true;
}

// One package as list and every command's result show it; `folder` replaces the locked one for a row of before.
Value package_entry(const std::string& project, const assets::LockedPackage& l, const Value* row, const std::vector<std::string>& dependents, const std::string& state_hint,
                    const std::string& folder_of_before = {}, const assets::PackageLink* link = nullptr) {
    assets::PackageDescriptor d;
    std::string why;
    const std::string folder = link != nullptr ? link->folder : !folder_of_before.empty() ? folder_of_before : assets::locked_package_folder(project, l);
    const assets::DescriptorRead how = !folder_of_before.empty() ? assets::DescriptorRead::RowOfBefore : l.source == "feed" ? assets::DescriptorRead::StoreEntry : assets::DescriptorRead::Source;
    const bool present = !folder.empty() && platform::is_directory(folder);
    const bool readable = present && assets::read_package_descriptor(folder, d, why, how) && (link != nullptr ? d.name == l.name : d.version == l.version);
    const std::string row_prefix = row != nullptr ? text_of(*row, "prefix") : std::string();
    Array deps, needed_by, parts;
    for (const assets::PackageRequirement& r : l.dependencies) deps.emplace_back(Object{{"name", Value(r.name)}, {"range", range_value(r.range)}});
    for (const std::string& n : dependents) needed_by.emplace_back(n);
    for (const std::string& p : d.parts) parts.emplace_back(p);
    assets::PackageRange range;
    if (row != nullptr && row->find("range") != nullptr) range = {text_of(*row->find("range"), "from"), text_of(*row->find("range"), "below")};
    const std::string location = l.source == "path" ? l.path : l.source == "git" ? l.git : l.location;
    // a feed package names the key that signed its store entry; a linked one runs the linked folder's code, which nothing signed
    std::string signing = l.source == "feed" && link == nullptr ? "unverified" : "unsigned";
    if (const std::string entry = assets::locked_package_folder(project, l); signing == "unverified" && !entry.empty() && !platform::is_link(entry) && platform::is_directory(entry)) {
        PackageManifest m;
        std::string key, ignored;
        if (store_entry_signing(entry, {}, m, key, ignored) && m.name == l.name && m.version == l.version && m.access == l.cls && package_tree_hash(m.files) == l.tree)
            signing = key;
    }
    return Value(Object{{"name", Value(l.name)}, {"version", Value(l.version)}, {"display_name", Value(d.display_name)}, {"source", Value(l.source)}, {"class", Value(l.cls)},
                        {"signing", Value(signing)}, {"location", Value(location)},
                        {"prefix", Value(!row_prefix.empty() ? row_prefix : !l.prefix.empty() ? l.prefix : l.name)}, {"direct", Value(row != nullptr)},
                        {"state", Value(!state_hint.empty() ? state_hint : link != nullptr ? (readable ? "linked" : "missing") : readable ? "ok" : "missing")},
                        {"linked_version", Value(link != nullptr && readable ? d.version : std::string())}, {"yanked", Value(false)},
                        {"range", range_value(range)}, {"dependencies", Value(std::move(deps))}, {"dependents", Value(std::move(needed_by))}, {"parts", Value(std::move(parts))},
                        {"bytes", Value(present ? folder_bytes(folder) : std::int64_t{0})}});
}

struct Result {
    std::string lock_state, stale_reason;
    Array packages, changed, notes;
};

const Value* row_named(const Value& rows, std::string_view name) {
    if (rows.type() != Type::Array) return nullptr;
    for (const Value& r : rows.as_array()) if (text_of(r, "name") == name) return &r;
    return nullptr;
}

void fill_from_lock(const std::string& project, const Value& rows, const assets::PackageLock& lock, Result& out) {
    std::vector<assets::PackageLink> links;
    std::string why;
    if (!assets::read_package_links(project, links, why)) out.notes.emplace_back(why);
    for (const assets::PackageLink& link : links)
        if (assets::locked_package(lock, link.name) == nullptr) out.notes.emplace_back("package " + link.name + " is linked, and packages.lock.json does not hold it: jage package unlink " + link.name);
    for (const std::string& name : lock.order) {
        const assets::LockedPackage* l = assets::locked_package(lock, name);
        std::vector<std::string> dependents;
        for (const assets::LockedPackage& other : lock.packages)
            if (std::ranges::find(other.dependencies, name, &assets::PackageRequirement::name) != other.dependencies.end()) dependents.push_back(other.name);
        const auto link = std::ranges::find(links, name, &assets::PackageLink::name);
        out.packages.push_back(package_entry(project, *l, row_named(rows, name), dependents, {}, {}, link != links.end() ? &*link : nullptr));
    }
}

// What the project declares and whether its lock is current, as list prints it.
bool describe(const std::string& project, Result& out, std::string& refusal) {
    assets::ProjectPackages declared;
    if (!assets::read_project_packages(project, declared, refusal)) return false;
    if (declared.mode == Mode::Legacy) {
        out.lock_state = "legacy";
        std::vector<assets::GamePackage> packages;
        if (!assets::read_packages(project, declared.rows, packages, refusal)) return false;
        for (const assets::GamePackage& p : packages) {
            assets::LockedPackage l;
            l.name = p.name; l.version = p.version; l.source = "path"; l.path = text_of(*row_named(declared.rows, p.name), "path"); l.prefix = p.prefix;
            l.dependencies = p.dependencies;
            Value entry = package_entry(project, l, row_named(declared.rows, p.name), {}, "legacy", p.folder);
            entry.set("source", Value("legacy"));
            entry.set("location", Value(l.path.empty() ? p.folder : l.path));
            out.packages.push_back(std::move(entry));
        }
        out.notes.emplace_back("project.json declares packages rows: jage package migrate moves them into dependencies with a lock");
        return true;
    }
    if (declared.mode == Mode::None || (!declared.has_lock && declared.lock_error.empty() && declared.rows.as_array().empty())) { out.lock_state = "current"; return true; }
    if (!declared.has_lock) {
        out.lock_state = declared.lock_error.empty() ? "missing" : "stale";
        out.stale_reason = (declared.lock_error.empty() ? std::string("the project has no packages.lock.json") : declared.lock_error) + ": run jage package resolve";
        for (const Value& row : declared.rows.as_array()) {
            assets::LockedPackage l;
            l.name = text_of(row, "name");
            l.source = row.find("range") != nullptr ? "feed" : row.find("git") != nullptr ? "git" : "path";
            l.path = text_of(row, "path"); l.git = text_of(row, "git"); l.location = text_of(row, "feed");
            out.packages.push_back(package_entry(project, l, &row, {}, "missing"));
        }
        return true;
    }
    std::string reason;
    const bool current = assets::package_lock_current(project, declared.rows, declared.lock, assets::running_package_engine(), reason);
    out.lock_state = current ? "current" : "stale";
    if (!current) out.stale_reason = reason + ": run jage package resolve";
    fill_from_lock(project, declared.rows, declared.lock, out);
    return true;
}

void print(const std::string& project, const Result& r, const Reply& reply, bool tree) {
    if (reply.json || reply.progress) {
        Value doc(Object{{"project", Value(project)}, {"engine", Value(assets::running_package_engine().version)}, {"lock", Value(r.lock_state)}, {"stale_reason", Value(r.stale_reason)},
                         {"packages", Value(r.packages)}, {"changed", Value(r.changed)}, {"notes", Value(r.notes)}});
        if (t_capture != nullptr) *t_capture->value = std::move(doc);
        else if (reply.progress && reply.records != nullptr) (void)reply.records->succeed(doc);
        else std::fputs(core::json::write(doc).c_str(), stdout);
        return;
    }
    std::printf("lock %s%s\n", r.lock_state.c_str(), r.stale_reason.empty() ? "" : (": " + r.stale_reason).c_str());
    const auto line = [](const Value& p, int depth) {
        // a lock names no folder outside the repository, so the text says it in words
        const std::string location = text_of(p, "location");
        const std::string at = !location.empty() ? location : text_of(p, "source") == "feed" ? std::string("a folder feed outside the project's repository") : std::string("no recorded location");
        std::printf("%*s%s %s %s %s prefix %s at %s\n", depth * 2, "", text_of(p, "name").c_str(), text_of(p, "version").c_str(), text_of(p, "source").c_str(), text_of(p, "state").c_str(),
                    text_of(p, "prefix").c_str(), at.c_str());
    };
    if (!tree) for (const Value& p : r.packages) line(p, 0);
    else {
        std::map<std::string, const Value*> by_name;
        for (const Value& p : r.packages) by_name[text_of(p, "name")] = &p;
        std::set<std::string> above;
        std::function<void(const Value&, int)> walk = [&](const Value& p, int depth) {
            line(p, depth);
            if (!above.insert(text_of(p, "name")).second) return;
            if (const Value* deps = p.find("dependencies"))
                for (const Value& d : deps->as_array())
                    if (const auto at = by_name.find(text_of(d, "name")); at != by_name.end() && !above.contains(at->first)) walk(*at->second, depth + 1);
            above.erase(text_of(p, "name"));
        };
        for (const Value& p : r.packages) if (const Value* direct = p.find("direct"); direct != nullptr && direct->as_bool()) walk(p, 0);
    }
    for (const Value& c : r.changed) std::printf("changed %s %s -> %s\n", text_of(c, "name").c_str(), text_of(c, "from").c_str(), text_of(c, "to").c_str());
    for (const Value& n : r.notes) std::printf("note %s\n", n.as_string().c_str());
}

Array changes(const assets::PackageLock* before, const assets::PackageLock& after) {
    std::map<std::string, std::pair<std::string, std::string>> moves;
    if (before != nullptr) for (const assets::LockedPackage& p : before->packages) moves[p.name].first = p.version;
    for (const assets::LockedPackage& p : after.packages) moves[p.name].second = p.version;
    Array out;
    for (const auto& [name, m] : moves)
        if (m.first != m.second) out.emplace_back(Object{{"name", Value(name)}, {"from", Value(m.first)}, {"to", Value(m.second)}});
    return out;
}

// The project files below source/, none when it is missing or behind a link this caller may not read; false when its names are not all known.
bool project_files(const std::string& project, std::vector<std::string>& out, std::string& refusal) {
    std::vector<platform::FileInfo> files;
    const std::string source = platform::join(project, "source");
    std::string closed;  // the listing has said it
    if (!platform::list_if_there(source, files) && platform::confinement_admits_read(source, closed)) { refusal = "cannot read " + source + " to its end, and the project files there name the packages"; return false; }
    for (const platform::FileInfo& f : files)
        if (!f.directory && f.name.ends_with(".csproj")) out.push_back(platform::join(source, f.name));
    return true;
}

// The game's project files and the props file from what the project declares, then the asset scan; scan issues become notes.
bool refresh_project(const std::string& project, core::Progress* progress, Array& notes, std::string& refusal) {
    std::vector<std::string> files;
    if (!project_files(project, files, refusal)) return false;
    for (const std::string& file : files)
        if (!assets::write_package_references(project, file, refusal)) return false;
    if (!assets::write_package_props(project, refusal)) return false;
    if (progress != nullptr && !progress->step("scan assets", 0, 0)) { refusal = std::string(kProgressStopped); return false; }
    assets::Database db(project);
    if (!db.open()) { refusal = "cannot open the project's assets"; return false; }
    db.scan();
    for (const assets::Issue& issue : db.issues()) notes.emplace_back("asset " + issue.path + ": " + issue.reason);
    if (!db.save()) { refusal = "cannot save the project's assets"; return false; }
    return true;
}
// Writes project.json when its rows changed and the lock, then refreshes the project.
bool write_project(const std::string& project, Value document, const Value* rows, const assets::PackageLock& lock, core::Progress* progress, Array& notes, std::string& refusal) {
    if (rows != nullptr) {
        document.erase("packages");
        core::set_project_dependencies(document, *rows);
        if (!platform::write_text(platform::join(project, "project.json"), core::json::write(document) + "\n")) { refusal = "cannot write project.json"; return false; }
    }
    if (!platform::write_text(platform::join(project, assets::kPackageLockFile), assets::write_package_lock(lock))) { refusal = "cannot write packages.lock.json"; return false; }
    return refresh_project(project, progress, notes, refusal);
}

constexpr std::int64_t kDefaultFeedTimeout = 60;   // seconds for a search, outdated or info run without --timeout
constexpr std::int64_t kMaxFeedTimeout = 3600;

struct Options {
    std::string action, project, value, prefix, out, cls, key_file, feed, to, reason, git, rev, subfolder;
    std::string token_file, pin;         // for a --from URL
    bool git_given = false;
    std::vector<std::string> values;     // update's names, publish's archives
    std::vector<std::string> from;       // --from: feeds read beside the configured ones
    std::vector<std::string> key_files;  // --key-file: one per vendor class
    std::vector<std::string> overrides;
    bool dry_run = false, tree = false, offline = false, all_engines = false, undo = false;
    std::int64_t timeout_seconds = 0;    // --timeout of search, outdated and info: the run's one bound over every feed
    std::int64_t deadline_ns = 0;        // platform::monotonic_ns() by which every feed service has answered; 0: each read has its own bound
    core::Progress* progress = nullptr;  // --progress: the step records of the long steps
};
// One step record under --progress; false with the refusal once nothing reads the records any more.
bool step(const Options& o, std::string_view what, std::uint64_t done, std::uint64_t total, std::string& refusal) {
    if (o.progress == nullptr || o.progress->step(what, done, total)) return true;
    refusal = std::string(kProgressStopped);
    return false;
}
// The step `fetch <url>` before each fetch from a git source.
GitFetchStep git_step(const Options& o) {
    return [&o](std::string_view url, std::string& refusal) { return step(o, "fetch " + std::string(url), 0, 0, refusal); };
}

void print_json(const Value& doc) {
    if (t_capture != nullptr) *t_capture->value = doc;
    else std::fputs(core::json::write(doc).c_str(), stdout);
}
std::string absolute(const std::string& path) { return platform::normalize(platform::is_absolute(path) ? path : platform::join(platform::current_directory(), path)); }
Value engine_json(const build::PackageManifest& m) {
    Array layouts;
    for (const std::string& l : m.abi_layouts) layouts.emplace_back(l);
    return Value(Object{{"compatible", Value(Object{{"from", Value(m.compatible.from)}, {"below", Value(m.compatible.below)}})}, {"abi_layouts", Value(std::move(layouts))}});
}
Value strings(const std::vector<std::string>& items) {
    Array a;
    for (const std::string& s : items) a.emplace_back(s);
    return Value(std::move(a));
}
// What an argument names: an archive by its ending, a folder that is there, else a package of the project; a bare name that is both
// a folder and a package of the project's lock is unclear, and ./<name> names the folder.
enum class Target : std::uint8_t { Archive, Folder, Name, Unclear };
Target target_of(const Options& o, const std::string& value) {
    if (build::package_archive_name(value)) return Target::Archive;
    if (value.empty() || !platform::is_directory(absolute(value))) return Target::Name;
    if (value.find_first_of("/\\") != std::string::npos) return Target::Folder;
    assets::ProjectPackages declared;
    std::string ignored;
    const std::string project = absolute(o.project);
    const bool locked = platform::exists(platform::join(project, "project.json")) && assets::read_project_packages(project, declared, ignored) && declared.has_lock &&
                        assets::locked_package(declared.lock, value) != nullptr;
    return locked ? Target::Unclear : Target::Folder;
}
std::string unclear(const std::string& value) { return value + " is both a folder here and a package of the project's lock: write ./" + value + " for the folder"; }

// The next major of a version, the next minor for a 0.x version: the `below` add and migrate write.
std::string next_major(std::string_view version) {
    core::SemVer v;
    if (!core::parse_semver(version, v)) return {};
    return v.numbers[0] == 0 ? "0." + std::to_string(v.numbers[1] + 1) + ".0" : std::to_string(v.numbers[0] + 1) + ".0.0";
}
bool prerelease(std::string_view version) { return version.find('-') != std::string_view::npos; }

// The folder whose files a project commits: the nearest folder above it with .git, else the project itself.
std::string repository_root(const std::string& project) {
    std::string at = project;
    for (;;) {
        if (platform::exists(platform::join(at, ".git"))) return at;
        const std::string up(platform::parent_path(at));
        if (up.empty() || up == at) return project;
        at = up;
    }
}
// `target` written relative to `base`, both canonical folders, with forward slashes.
std::string relative_to(const std::string& base, const std::string& target) {
    const auto parts = [](const std::string& s) {
        std::vector<std::string> out;
        std::size_t at = 0;
        while (at <= s.size()) {
            const std::size_t end = std::min(s.find('/', at), s.size());
            if (end > at) out.push_back(s.substr(at, end - at));
            at = end + 1;
        }
        return out;
    };
    const std::vector<std::string> a = parts(base), b = parts(target);
    std::size_t common = 0;
    while (common < a.size() && common < b.size() && a[common] == b[common]) ++common;
    std::string out;
    for (std::size_t i = common; i < a.size(); ++i) out += out.empty() ? ".." : "/..";
    for (std::size_t i = common; i < b.size(); ++i) out += (out.empty() ? "" : "/") + b[i];
    return out.empty() ? "." : out;
}
std::string canonical(const std::string& path) {
    const std::string c = platform::canonical_path(path);
    return c.empty() ? platform::normalize(path) : platform::normalize_as_used(c);
}
// A feed's location as a project file and a lock hold it: a URL, a folder inside the project's repository relative to the project, else empty.
std::string lock_location(const std::string& project, const std::string& origin) {
    if (is_feed_url(origin)) return origin;
    const std::string root = canonical(repository_root(project));
    if (origin != root && !origin.starts_with(root + "/")) return {};
    const std::string relative = relative_to(canonical(project), origin);
    return platform::backslash_in_name(relative) ? std::string() : relative;  // a project file's backslash reads as a separator
}
// The feed_location() a row's feed or a lock's location names; a relative folder is read from the project.
std::string origin_of(const std::string& project, const std::string& location) {
    if (location.empty() || is_feed_url(location)) return location.empty() ? std::string() : feed_location(location);
    return feed_location(platform::is_absolute(location) ? location : platform::normalize(platform::join(project, location)));
}
// Whether a location is a folder inside the project's repository, written relative: read in place, configured or not.
bool in_repository(const std::string& project, const std::string& location) {
    if (location.empty() || is_feed_url(location) || platform::is_absolute(location, platform::PathForm::Windows)) return false;
    return !lock_location(project, origin_of(project, location)).empty();
}

// The project package indexes of the feeds a command may read: the configured feeds, --from, and folders inside the repository the project names.
// A feed service gives one read per class it grants the account.
struct FeedRead {
    std::string origin, location, folder;  // feed_location(), the lock's form of it, the folder (empty: a feed service)
    FeedSource source;                     // a feed service's address, token file and pin
    PackageFeedIndex index;
    bool present = false, reachable = true;
};
struct Feeds {
    bool read = false;
    std::vector<FeedRead> reads;
    std::vector<std::string> needs_key;                         // vendor classes whose key this user does not hold
    std::vector<std::pair<std::string, std::string>> licensed;  // a name the licensed class offers an account without it, and the feed
};
// The requests of a bounded run's feed services: copies the workers own, shared with them, so a worker the run no longer waits for touches nothing freed.
struct ServiceFetches {
    struct Job {
        FeedSource source;
        PackageIndexFetch fetched;
        bool finished = false;
        std::int64_t ended_ns = 0;
    };
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Job> jobs;  // sized before the first worker starts
    std::size_t next = 0, finished = 0;
    std::int64_t deadline_ns = 0;
};
constexpr std::size_t kFeedWorkers = 8;
// A worker takes the next request until none is left or the deadline passed; only the request runs outside the lock.
void fetch_services(void* arg) {
    const std::unique_ptr<std::shared_ptr<ServiceFetches>> owned(static_cast<std::shared_ptr<ServiceFetches>*>(arg));
    ServiceFetches& run = **owned;
    for (;;) {
        std::size_t at = 0;
        FeedSource source;
        {
            const std::lock_guard<std::mutex> lock(run.mutex);
            if (run.next >= run.jobs.size() || platform::monotonic_ns() >= run.deadline_ns) return;
            at = run.next++;
            source = run.jobs[at].source;
        }
        PackageIndexFetch fetched;
        fetch_package_index(source, run.deadline_ns, fetched);
        const std::lock_guard<std::mutex> lock(run.mutex);
        run.jobs[at].fetched = std::move(fetched);
        run.jobs[at].finished = true;
        run.jobs[at].ended_ns = platform::monotonic_ns();
        ++run.finished;
        run.changed.notify_all();
    }
}

bool gather_feeds(const std::string& project, const Options& o, const std::vector<std::string>& in_place, bool remember, Feeds& feeds, Array& notes, std::string& refusal) {
    if (feeds.read) return true;
    feeds.read = true;
    const std::string home = export_home();
    std::vector<FeedSource> sources;
    if (!read_feed_sources(home, sources, refusal)) return false;
    for (const std::string& from : o.from) {
        FeedSource s;
        if (!resolve_feed(home, from, o.token_file, o.pin, s, refusal)) return false;
        sources.push_back(std::move(s));
    }
    for (const std::string& folder : in_place) sources.push_back(FeedSource{{}, folder, {}, {}});
    // a bounded run requests its feed services at once and waits until the deadline at most: a request still running then (a resolver or a
    // handshake that keeps no deadline) is left to its detached worker and named not answered; the views are made here, on this thread
    std::map<std::string, ServiceFetches::Job> services;
    if (o.deadline_ns != 0 && !remember) {
        const auto run = std::make_shared<ServiceFetches>();
        run->deadline_ns = o.deadline_ns;
        std::set<std::string> asked;
        for (const FeedSource& s : sources)
            if (const std::string origin = feed_location(s.location); is_feed_url(origin) && asked.insert(origin).second) run->jobs.push_back({s, {}, false, 0});
        std::size_t started = 0;
        for (std::size_t i = 0; i < std::min(run->jobs.size(), kFeedWorkers); ++i) {
            platform::ThreadHandle h;
            auto* arg = new std::shared_ptr<ServiceFetches>(run);
            if (!platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &fetch_services, arg, h)) { delete arg; break; }
            platform::detach_thread(h);
            ++started;
        }
        if (started == 0 && !run->jobs.empty()) fetch_services(new std::shared_ptr<ServiceFetches>(run));
        std::unique_lock<std::mutex> lock(run->mutex);
        while (run->finished < run->jobs.size()) {
            const std::int64_t left = o.deadline_ns - platform::monotonic_ns();
            if (left <= 0) break;
            (void)run->changed.wait_for(lock, std::chrono::nanoseconds(left));
        }
        for (ServiceFetches::Job& job : run->jobs) {
            const std::string origin = feed_location(job.source.location);
            services[origin] = job.finished ? std::move(job) : ServiceFetches::Job{job.source, {}, false, 0};
        }
    }
    std::set<std::string> seen;
    std::uint64_t done = 0;
    for (const FeedSource& s : sources) {
        FeedRead r;
        r.origin = feed_location(s.location);
        if (!seen.insert(r.origin).second) continue;
        if (!step(o, "read feed " + r.origin, done++, sources.size(), refusal)) return false;
        r.location = lock_location(project, r.origin);
        r.source = s;
        if (is_feed_url(r.origin)) {
            PackageFeedView view;
            bool unreachable = false, read = false;
            if (const auto it = services.find(r.origin); it != services.end()) {
                // only a request still running at the deadline, or ended by it, is named by the bound; a refusal or an unknown name keeps its reason
                const ServiceFetches::Job& job = it->second;
                const bool bound = !job.finished || (!job.fetched.ok && job.fetched.unreachable && job.ended_ns >= o.deadline_ns);
                read = package_feed_view_of(home, s, o.key_files, job.fetched, view, refusal, false, &unreachable);
                if (bound) {
                    read = false;
                    unreachable = true;
                    refusal = "the feed service " + r.origin + " did not answer within the run's bound of " + std::to_string(o.timeout_seconds) + " s (--timeout)";
                }
            } else {
                read = read_package_feed_view(home, s, o.key_files, view, refusal, remember, &unreachable, o.deadline_ns);
            }
            if (!read) {
                if (!unreachable) return false;
                notes.emplace_back("the feed " + r.origin + " is not reachable: " + refusal);
                refusal.clear();
                r.reachable = false;
                feeds.reads.push_back(std::move(r));
                continue;
            }
            if (!view.serves_packages) notes.emplace_back("the feed " + r.origin + " answers no /v1/package-index: this feed service serves no project packages");
            for (const std::string& access : view.needs_key) {
                notes.emplace_back("the feed " + r.origin + " offers the class " + access + ", whose key this user does not hold: --key-file names its key file");
                feeds.needs_key.push_back(access);
            }
            for (const std::string& name : view.licensed_packages) feeds.licensed.emplace_back(name, r.origin);
            // the feed stays named for the location rule even when it grants nothing
            if (view.classes.empty()) feeds.reads.push_back(r);
            for (PackageFeedIndex& index : view.classes) {
                FeedRead c = r;
                c.index = std::move(index);
                c.present = true;
                feeds.reads.push_back(std::move(c));
            }
            continue;
        }
        r.folder = r.origin;
        if (!platform::is_directory(r.folder)) {
            notes.emplace_back("the feed " + r.origin + " is not reachable");
            r.reachable = false;
            feeds.reads.push_back(std::move(r));
            continue;
        }
        const std::string access = feed_signature_class(r.folder, kPackageIndexSignature);
        if (access.starts_with("nda:") && !export_key_held(home, access) && detail::key_for(o.key_files, access).empty()) {
            notes.emplace_back("the feed " + r.origin + " is of the class " + access + ", whose key this user does not hold: --key-file names its key file");
            feeds.needs_key.push_back(access);
            feeds.reads.push_back(std::move(r));
            continue;
        }
        if (!read_package_feed(r.folder, o.key_files, home, r.index, r.present, refusal)) return false;
        // a folder inside the repository is as trusted as the project file beside it, and a checkout moves its generation back: no downgrade memory for it
        if (r.present && r.location.empty() && !check_package_feed_generation(home, r.origin, r.index, remember, refusal)) return false;
        feeds.reads.push_back(std::move(r));
    }
    if (!sources.empty() && !step(o, "read feeds", sources.size(), sources.size(), refusal)) return false;
    return true;
}

// The folders inside the repository the rows and the previous lock name, which are read without being configured.
std::vector<std::string> in_place_feeds(const std::string& project, const Value& rows, const assets::PackageLock* previous) {
    std::vector<std::string> out;
    for (const Value& row : rows.as_array())
        if (const std::string feed = text_of(row, "feed"); in_repository(project, feed)) out.push_back(origin_of(project, feed));
    if (previous != nullptr)
        for (const assets::LockedPackage& l : previous->packages)
            if (l.source == "feed" && in_repository(project, l.location)) out.push_back(origin_of(project, l.location));
    return out;
}

// Every row's pinned feed is one the command may read: configured, --from, or a folder inside the repository.
bool check_pins(const std::string& project, const Value& rows, const Feeds& feeds, std::string& refusal) {
    for (const Value& row : rows.as_array()) {
        const std::string feed = text_of(row, "feed");
        if (feed.empty()) continue;
        const std::string origin = origin_of(project, feed);
        if (std::ranges::find(feeds.reads, origin, &FeedRead::origin) != feeds.reads.end()) continue;
        refusal = "the feed " + feed + " of the dependency " + text_of(row, "name") + " is not configured: jage export feeds add <feed name> " + origin;
        return false;
    }
    return true;
}

// The resolver's candidates: every version the read indexes offer, and each feed package of the previous lock that no index offers with its bytes.
std::vector<PackageCandidate> candidates_of(const Feeds& feeds, const assets::PackageLock* previous) {
    std::vector<PackageCandidate> out;
    for (const FeedRead& r : feeds.reads)
        for (const PackageFeedEntry& e : r.index.packages) {
            PackageCandidate c;
            assets::LockedPackage& p = c.package;
            p.name = e.name; p.version = e.version; p.source = "feed"; p.cls = e.access; p.location = r.location; p.file = e.file; p.sha256 = e.sha256; p.tree = e.tree;
            p.prefix = e.prefix; p.size = static_cast<std::int64_t>(e.size); p.has_engine = true; p.engine = e.compatible; p.abi_layouts = e.abi_layouts; p.dependencies = e.dependencies;
            c.yanked = e.yanked;
            c.origin = r.origin;
            out.push_back(std::move(c));
        }
    if (previous != nullptr)
        for (const assets::LockedPackage& l : previous->packages) {
            if (l.source != "feed") continue;
            if (std::ranges::any_of(out, [&](const PackageCandidate& c) { return c.package.name == l.name && c.package.version == l.version && c.package.sha256 == l.sha256; })) continue;
            PackageCandidate c;
            c.package = l;
            const auto from = std::ranges::find_if(feeds.reads, [&](const FeedRead& r) { return !l.location.empty() && r.location == l.location; });
            c.origin = from != feeds.reads.end() ? from->origin : l.location;
            out.push_back(std::move(c));
        }
    return out;
}

// Why a version is no candidate for this engine, as the resolver judges it; "" when it is one.
std::string not_offered(const PackageCandidate& c, const assets::PackageEngine& engine, bool prerelease_wanted) {
    const assets::LockedPackage& p = c.package;
    if (!c.yanked.empty()) return "yanked (" + c.yanked + ")";
    if (p.has_engine && !assets::version_in_range(engine.version, p.engine)) return "for engine " + assets::range_text(p.engine) + ", this engine is " + engine.version;
    if (!p.abi_layouts.empty() && std::ranges::find(p.abi_layouts, engine.layout) == p.abi_layouts.end()) return "its modules are for other gameplay ABI layouts than " + engine.layout;
    if (prerelease(p.version) && !prerelease_wanted) return "a prerelease";
    return {};
}
// The newest version of `name` this engine takes; empty with `why` naming each version when there is none.
std::string newest_offered(const std::vector<PackageCandidate>& index, const std::string& name, bool prerelease_wanted, std::string& why) {
    const assets::PackageEngine engine = assets::running_package_engine();
    std::string best;
    why.clear();
    for (const PackageCandidate& c : index) {
        if (c.package.name != name) continue;
        const std::string no = not_offered(c, engine, prerelease_wanted);
        if (!no.empty()) { why += (why.empty() ? "" : "; ") + c.package.version + ": " + no; continue; }
        if (best.empty() || assets::compare_package_versions(c.package.version, best) > 0) best = c.package.version;
    }
    return best;
}
// "in none of the feeds a, b", or that no feed is configured.
std::string none_of(const Feeds& feeds) {
    std::string out;
    std::set<std::string> named;
    for (const FeedRead& r : feeds.reads)
        if (named.insert(r.origin).second) out += (out.empty() ? "" : ", ") + r.origin;
    return out.empty() ? "in no feed, since no feed is configured (jage export feeds add <feed name> <folder>, or --from <folder>)" : "in none of the feeds " + out;
}

// Each feed package of the lock into the store unless an entry there verifies: from <home>/downloads, else from a feed that holds its
// name, version and SHA-256, the lock's own location first. `missing` names each one none holds; a package that does not verify refuses.
bool install_locked(const std::string& project, const assets::PackageLock& lock, const Options& o, Feeds* feeds, const std::function<bool(Feeds&)>& read_feeds,
                    std::map<std::string, std::string>& signing, std::vector<std::string>& missing, std::string& refusal) {
    const std::string home = export_home(), store = assets::package_store_directory();
    std::optional<ProgressRecords> records;
    if (o.progress != nullptr) records.emplace(*o.progress);
    ProgressSink* const sink = records ? &*records : nullptr;
    std::uint64_t at = 0;
    for (const std::string& name : lock.order) {
        const assets::LockedPackage& l = *assets::locked_package(lock, name);
        if (!step(o, "install " + l.name + " " + l.version, at++, lock.order.size(), refusal)) return false;
        const std::string folder = assets::locked_package_folder(project, l);
        const auto permitted = [&] {
            if (!core::mcp_call() || o.action == "remove") return true;
            assets::PackageDescriptor descriptor;
            const auto how = l.source == "feed" ? assets::DescriptorRead::StoreEntry : assets::DescriptorRead::Source;
            return assets::read_package_descriptor(folder, descriptor, refusal, how) &&
                   package_steps_allowed(&descriptor.build_steps, l.name, refusal);
        };
        if (l.source == "path") {
            if (!permitted()) return false;
            continue;
        }
        if (l.source == "git") {
            std::string lacking;
            if (!restore_git_package(l, o.offline, lacking, refusal, git_step(o))) return false;
            if (!lacking.empty()) missing.push_back(lacking);
            else if (!permitted()) return false;
            else signing[l.name] = "unsigned";
            continue;
        }
        if (platform::is_directory(folder)) {
            PackageManifest m;
            std::string how, why;
            std::vector<std::string> mismatches;
            if (verify_store_entry(folder, l.tree, home, m, how, mismatches, why) && mismatches.empty() && m.name == l.name && m.version == l.version && m.access == l.cls) {
                if (!permitted()) return false;
                signing[l.name] = how;
                continue;
            }
        }
        std::vector<std::uint8_t> bytes;
        std::string archive, others;
        const std::string downloaded = platform::join(platform::join(home, "downloads"), l.file);
        if (package_feed_file_name_valid(l.file) && !platform::is_link(downloaded) && platform::read_file_bounded(downloaded, static_cast<std::uint64_t>(std::max<std::int64_t>(l.size, 0)), bytes) &&
            bytes.size() == static_cast<std::uint64_t>(l.size) && detail::hash_hex(bytes) == l.sha256)
            archive = downloaded;
        else bytes.clear();
        if (archive.empty() && !o.offline && feeds != nullptr) {
            if (!read_feeds(*feeds)) return false;
            std::vector<const FeedRead*> order;
            for (const FeedRead& r : feeds->reads) if (!l.location.empty() && r.location == l.location) order.push_back(&r);
            for (const FeedRead& r : feeds->reads) if (l.location.empty() || r.location != l.location) order.push_back(&r);
            for (const FeedRead* r : order) {
                for (const PackageFeedEntry& e : r->index.packages) {
                    if (e.name != l.name || e.version != l.version) continue;
                    if (e.sha256 != l.sha256 || static_cast<std::int64_t>(e.size) != l.size) { others += "; " + r->origin + " holds " + l.name + " " + l.version + " with other bytes (SHA-256 " + e.sha256.substr(0, 12) + "...)"; continue; }
                    std::string why;
                    if (r->folder.empty() ? package_service_archive(r->source, e, archive, bytes, why, sink) : package_feed_archive(r->folder, e, archive, bytes, why)) break;
                    if (why == kProgressStopped) { refusal = why; return false; }
                    others += "; " + why;
                    archive.clear();
                }
                if (!archive.empty()) break;
            }
        }
        if (archive.empty()) {
            const std::string what = l.name + " " + l.version + " (SHA-256 " + l.sha256.substr(0, 12) + "...)";
            const bool configured = feeds != nullptr && std::ranges::any_of(feeds->reads, [&](const FeedRead& r) { return !l.location.empty() && r.location == l.location; });
            if (o.offline) missing.push_back(what + " is neither in the store nor in " + platform::join(home, "downloads") + ", and --offline reads no feed");
            else if (is_feed_url(l.location) && !configured) missing.push_back(what + ": the feed " + l.location + " is not configured: jage export feeds add <feed name> " + l.location);
            else missing.push_back(what + " is " + (feeds != nullptr ? none_of(*feeds) : std::string("in none of the feeds")) + others);
            continue;
        }
        OpenedPackage p;
        std::vector<std::string> mismatches;
        // each archive with the key file of its own class: none for public and licensed, the vendor's for a vendor class
        if (!open_package_archive_bytes(std::move(bytes), archive, detail::key_for(o.key_files, l.cls), home, p, mismatches, refusal)) { refusal = archive + ": " + refusal; return false; }
        if (!mismatches.empty() || !p.matches) { refusal = archive + " does not match its signed manifest: " + detail::summary(mismatches); return false; }
        if (p.manifest.name != l.name || p.manifest.version != l.version || p.tree != l.tree) {
            refusal = archive + " holds " + p.manifest.name + " " + p.manifest.version + " with the tree " + p.tree + ", the lock records " + l.name + " " + l.version + " with " + l.tree;
            return false;
        }
        if (p.manifest.access != l.cls) {
            refusal = archive + " is a package of the class " + p.manifest.access + ", and the lock and the feed's index record " + l.name + " " + l.version + " as one of " + l.cls;
            return false;
        }
        StoredPackage stored;
        if (!install_package(p, store, home, stored, refusal)) return false;
        signing[l.name] = p.signing;
    }
    return lock.order.empty() || step(o, "install", lock.order.size(), lock.order.size(), refusal);
}
std::string joined(const std::vector<std::string>& items, std::string_view between) {
    std::string out;
    for (const std::string& s : items) out += (out.empty() ? "" : std::string(between)) + s;
    return out;
}

// The check of a --release build (manual 45, "Release builds"): every feed package of a current lock in the store as signed, none with a development key.
bool verify_for_release(std::string_view project_view, std::string& error) {
    const std::string project(project_view);
    assets::ProjectPackages declared;
    if (!assets::read_project_packages(project, declared, error)) return false;
    if (!declared.has_lock) { error = (declared.lock_error.empty() ? "the project has no packages.lock.json" : declared.lock_error) + ": run jage package resolve"; return false; }
    std::string reason;
    if (!assets::package_lock_current(project, declared.rows, declared.lock, assets::running_package_engine(), reason)) { error = "packages.lock.json is stale: " + reason + ": run jage package resolve"; return false; }
    std::vector<assets::PackageLink> links;
    if (!assets::read_package_links(project, links, error)) return false;
    if (!links.empty()) {
        error = "package " + links.front().name + " is linked to " + links.front().folder + ": a release build takes the lock's packages only: jage package unlink " + links.front().name;
        return false;
    }
    for (const std::string& name : declared.lock.order) {
        const assets::LockedPackage& l = *assets::locked_package(declared.lock, name);
        const std::string folder = assets::locked_package_folder(project, l);
        if (!l.tool_files.empty() && !platform::is_directory(folder)) continue;  // needed for its tools alone
        if (l.source == "git") {
            std::vector<std::string> mismatches;
            if (!platform::is_directory(folder)) { error = "package " + l.name + " " + l.version + " is not in the package store: run jage package restore"; return false; }
            if (!verify_git_entry(folder, l, mismatches, error)) { error = "package " + l.name + " " + l.version + ": " + error; return false; }
            if (!mismatches.empty()) { error = "package " + l.name + " " + l.version + " in the store differs from its locked commit: " + detail::summary(mismatches) + ": jage package restore puts it back"; return false; }
            continue;
        }
        if (l.source != "feed") continue;
        if (!platform::is_directory(folder)) { error = "package " + l.name + " " + l.version + " is not in the package store: run jage package restore"; return false; }
        PackageManifest m;
        std::string signing;
        std::vector<std::string> mismatches;
        if (!verify_store_entry(folder, l.tree, {}, m, signing, mismatches, error)) { error = "package " + l.name + " " + l.version + ": " + error; return false; }
        if (!mismatches.empty()) { error = "package " + l.name + " " + l.version + " differs from what it was signed as: " + detail::summary(mismatches) + ": jage package restore puts it back"; return false; }
        if (m.access != l.cls) { error = "package " + l.name + " " + l.version + " in the store is of the class " + m.access + ", the lock records " + l.cls + ": run jage package resolve"; return false; }
        if (signing == "development") {
            error = "package " + l.name + " " + l.version + " is signed with the development key of the class " + m.access + ": a release build takes packages signed with the class's release key";
            return false;
        }
    }
    return true;
}
const bool g_package_verifier = (set_package_verifier(&verify_for_release), true);

int pack(const Options& o, const Reply& reply) {
    build::PackagePackOptions po;
    po.folder = absolute(o.value);
    po.out = absolute(o.out);
    if (!o.cls.empty()) po.access = o.cls;
    build::PackagePackResult r;
    std::string error;
    if (!build::pack_package(po, r, error)) return refuse(reply, error);
    if (reply.json) {
        print_json(Value(Object{{"archive", Value(r.archive)}, {"sha256", Value(r.sha256)}, {"size", Value(r.size)}, {"tree", Value(r.tree)}, {"class", Value(r.manifest.access)},
                                {"signing", Value(r.signing)}, {"abi_layouts", strings(r.manifest.abi_layouts)}, {"left_out", strings(r.left_out)}, {"feed", Value("")},
                                {"generation", Value(std::int64_t{0})}, {"published", Value(Array{})}}));
        return 0;
    }
    std::printf("packed %s %s (%s, %s key) into %s: %llu bytes, sha256 %s, tree %s\n", r.manifest.name.c_str(), r.manifest.version.c_str(), r.manifest.access.c_str(), r.signing.c_str(),
                r.archive.c_str(), static_cast<unsigned long long>(r.size), r.sha256.c_str(), r.tree.c_str());
    for (const std::string& l : r.left_out) std::printf("left out %s\n", l.c_str());
    return 0;
}

// The feed packages of the project's lock (or the one named), each store entry against its signed manifest and the lock's tree.
bool verify_project(const Options& o, Array& packages, bool& ok, std::string& refusal) {
    const std::string project = absolute(o.project);
    assets::ProjectPackages declared;
    if (!platform::exists(platform::join(project, "project.json"))) { refusal = project + " holds no project.json"; return false; }
    if (!assets::read_project_packages(project, declared, refusal)) return false;
    if (!declared.has_lock) { refusal = declared.lock_error.empty() ? project + " has no packages.lock.json: jage package resolve writes it" : declared.lock_error; return false; }
    bool named = o.value.empty();
    for (const std::string& name : declared.lock.order) {
        const assets::LockedPackage* l = assets::locked_package(declared.lock, name);
        if (!o.value.empty() && name != o.value) continue;
        named = true;
        if (l->source == "path") {
            if (!o.value.empty()) { refusal = name + " comes from a path source, which has no store entry to verify"; return false; }
            continue;
        }
        build::PackageManifest m;
        std::string signing;
        std::vector<std::string> mismatches;
        const std::string folder = assets::locked_package_folder(project, *l);
        if (l->source == "git") {
            if (!platform::is_directory(folder)) mismatches.push_back(folder + " is not in the store");
            else if (!verify_git_entry(folder, *l, mismatches, refusal)) return false;
            ok = ok && mismatches.empty();
            packages.emplace_back(Object{{"name", Value(l->name)}, {"version", Value(l->version)}, {"signing", Value("unsigned")}, {"mismatches", strings(mismatches)}});
            continue;
        }
        if (!platform::is_directory(folder)) mismatches.push_back(folder + " is not in the store");
        else if (!build::verify_store_entry(folder, l->tree, {}, m, signing, mismatches, refusal)) return false;
        else if (m.name != l->name || m.version != l->version) mismatches.push_back("the store entry holds " + m.name + " " + m.version + ", the lock names " + l->name + " " + l->version);
        else if (m.access != l->cls) mismatches.push_back("the store entry is of the class " + m.access + ", the lock records " + l->cls);
        ok = ok && mismatches.empty();
        packages.emplace_back(Object{{"name", Value(l->name)}, {"version", Value(l->version)}, {"signing", Value(signing.empty() ? "unverified" : signing)}, {"mismatches", strings(mismatches)}});
    }
    if (!named) { refusal = "the lock of " + project + " holds no package " + o.value; return false; }
    return true;
}

int verify(const Options& o, const Reply& reply) {
    Array packages;
    bool ok = true;
    std::string error;
    const Target t = o.value.empty() ? Target::Name : target_of(o, o.value);
    if (t == Target::Unclear) return refuse(reply, unclear(o.value));
    if (t == Target::Archive) {
        build::OpenedPackage p;
        std::vector<std::string> mismatches;
        if (!build::open_package_archive(absolute(o.value), o.key_file, {}, p, mismatches, error)) return refuse(reply, error);
        ok = mismatches.empty();
        packages.emplace_back(Object{{"name", Value(p.manifest.name)}, {"version", Value(p.manifest.version)}, {"signing", Value(p.signing)}, {"mismatches", strings(mismatches)}});
    } else if (t == Target::Folder) {
        build::PackageFolder f;
        if (!build::read_package_folder(absolute(o.value), f, error) || !build::folder_admits_packing_engine(f.manifest, error)) return refuse(reply, error);
        packages.emplace_back(Object{{"name", Value(f.manifest.name)}, {"version", Value(f.manifest.version)}, {"signing", Value("unsigned")}, {"mismatches", Value(Array{})}});
    } else if (!verify_project(o, packages, ok, error)) return refuse(reply, error);
    if (reply.json) {
        print_json(Value(Object{{"ok", Value(ok)}, {"packages", Value(std::move(packages))}}));
        return 0;
    }
    std::size_t differ = 0;
    for (const Value& p : packages) {
        const Value* m = p.find("mismatches");
        std::printf("%s %s %s: %s\n", text_of(p, "name").c_str(), text_of(p, "version").c_str(), text_of(p, "signing").c_str(), m->as_array().empty() ? "ok" : "differs");
        for (const Value& x : m->as_array()) std::printf("  %s\n", x.as_string().c_str());
        if (!m->as_array().empty()) ++differ;
    }
    if (ok) return 0;
    return refuse(reply, std::to_string(differ) + " of " + std::to_string(packages.size()) + " packages differ from what they were signed as");
}

int info(const Options& o, const Reply& reply) {
    const Target t = target_of(o, o.value);
    if (t == Target::Unclear) return refuse(reply, unclear(o.value));
    build::PackageManifest m;
    Value descriptor;
    std::string error;
    if (t == Target::Archive) {
        build::OpenedPackage p;
        std::vector<std::string> mismatches;
        if (!build::open_package_archive(absolute(o.value), o.key_file, {}, p, mismatches, error)) return refuse(reply, error);
        if (!mismatches.empty()) return refuse(reply, absolute(o.value) + " does not match its signed manifest: " + mismatches.front());
        m = std::move(p.manifest);
        descriptor = std::move(p.descriptor);
    } else {
        build::PackageFolder f;
        if (!build::read_package_folder(absolute(o.value), f, error)) return refuse(reply, error);
        m = std::move(f.manifest);
        descriptor = std::move(f.descriptor);
    }
    std::uint64_t bytes = 0;
    for (const build::ExportFile& f : m.files) bytes += f.size;
    std::string reason;
    const bool admits = build::package_admits_running_engine(m, reason);
    if (reply.json) {
        Array versions;
        versions.emplace_back(Object{{"version", Value(m.version)}, {"engine", engine_json(m)}, {"yanked", Value(false)}, {"candidate", Value(admits)}});
        print_json(Value(Object{{"package", std::move(descriptor)}, {"parts", build::package_parts_json(m.parts)}, {"bytes", Value(bytes)}, {"admits_engine", Value(admits)},
                                {"reason", Value(reason)}, {"versions", Value(std::move(versions))}}));
        return 0;
    }
    std::printf("%s %s, prefix %s, %s, %llu bytes in %zu files\n", m.name.c_str(), m.version.c_str(), m.prefix.c_str(), m.licence.c_str(), static_cast<unsigned long long>(bytes), m.files.size());
    std::printf("engine %s up to below %s%s\n", m.compatible.from.c_str(), m.compatible.below.c_str(), m.abi_layouts.empty() ? "" : (", layouts " + m.abi_layouts.front() + (m.abi_layouts.size() > 1 ? " and more" : "")).c_str());
    std::printf("%s\n", admits ? "this engine is admitted" : reason.c_str());
    return 0;
}
int publish(const Options& o, const Reply& reply) {
    std::vector<std::string> archives;
    for (const std::string& a : o.values) archives.push_back(absolute(a));
    PublishResult r;
    std::string error;
    if (!publish_packages(absolute(o.feed), archives, o.key_file, export_home(), r, error)) return refuse(reply, error);
    const auto object = [&](const PackagePackResult& p) {
        return Value(Object{{"archive", Value(p.archive)}, {"sha256", Value(p.sha256)}, {"size", Value(p.size)}, {"tree", Value(p.tree)}, {"class", Value(p.manifest.access)},
                            {"signing", Value(p.signing)}, {"abi_layouts", strings(p.manifest.abi_layouts)}, {"feed", Value(r.feed)}, {"generation", Value(r.generation)}});
    };
    if (reply.json) {
        Value doc = object(r.packages.front());
        doc.set("left_out", Value(Array{}));
        Array all;
        for (const PackagePackResult& p : r.packages) all.push_back(object(p));
        doc.set("published", Value(std::move(all)));
        print_json(doc);
        return 0;
    }
    for (const PackagePackResult& p : r.packages)
        std::printf("published %s %s (%s, %s key) into %s: %llu bytes, sha256 %s, tree %s\n", p.manifest.name.c_str(), p.manifest.version.c_str(), p.manifest.access.c_str(), p.signing.c_str(),
                    r.feed.c_str(), static_cast<unsigned long long>(p.size), p.sha256.c_str(), p.tree.c_str());
    std::printf("the feed's package index is at generation %llu\n", static_cast<unsigned long long>(r.generation));
    return 0;
}
// The versions of one name the read feeds offer from its one origin (the row's pinned feed where it has one), oldest first; `two` names both
// origins when two feeds or two classes offer it, the locked package's origin (`locked`, feed and class) counted as the resolver counts it.
struct Offer {
    const FeedRead* read;
    const PackageFeedEntry* entry;
};
std::vector<Offer> offers_of(const Feeds& feeds, const std::string& name, const std::string& pin, std::string& two,
                             const std::pair<std::string, std::string>& locked = {}) {
    std::vector<Offer> out;
    std::set<std::pair<std::string, std::string>> origins;
    for (const FeedRead& r : feeds.reads)
        for (const PackageFeedEntry& e : r.index.packages)
            if (e.name == name && (pin.empty() || r.origin == pin)) { out.push_back({&r, &e}); origins.emplace(r.origin, e.access); }
    if (!locked.first.empty() && (pin.empty() || locked.first == pin)) origins.insert(locked);
    two = detail::two_origins(name, origins);
    std::ranges::sort(out, [](const Offer& a, const Offer& b) { return assets::compare_package_versions(a.entry->version, b.entry->version) < 0; });
    return out;
}
PackageCandidate candidate_of(const Offer& o) {
    PackageCandidate c;
    c.package.name = o.entry->name; c.package.version = o.entry->version; c.package.source = "feed"; c.package.cls = o.entry->access;
    c.package.has_engine = true; c.package.engine = o.entry->compatible; c.package.abi_layouts = o.entry->abi_layouts;
    c.yanked = o.entry->yanked;
    c.origin = o.read->origin;
    return c;
}
// The newest offer this engine takes and the newest of all; null when there is none.
std::pair<const Offer*, const Offer*> newest_of(const std::vector<Offer>& offers, bool prerelease_wanted) {
    const assets::PackageEngine engine = assets::running_package_engine();
    const Offer *candidate = nullptr, *newest = offers.empty() ? nullptr : &offers.back();
    for (const Offer& o : offers) if (not_offered(candidate_of(o), engine, prerelease_wanted).empty()) candidate = &o;
    return {candidate, newest};
}
// A row's pinned feed as feed_location(); empty without a row or a pin.
std::string pin_of(const std::string& project, const Value& rows, const std::string& name) {
    const Value* row = row_named(rows, name);
    return row != nullptr ? origin_of(project, text_of(*row, "feed")) : std::string();
}
// The origin of a feed package of the lock as the resolver counts it (candidates_of): none while a read feed offers its bytes, else the read feed
// of its location, else the location.
std::pair<std::string, std::string> locked_origin(const Feeds& feeds, const assets::LockedPackage* l) {
    if (l == nullptr || l->source != "feed" || l->location.empty()) return {};
    for (const FeedRead& r : feeds.reads)
        for (const PackageFeedEntry& e : r.index.packages)
            if (e.name == l->name && e.version == l->version && e.sha256 == l->sha256) return {};
    const auto from = std::ranges::find_if(feeds.reads, [&](const FeedRead& r) { return r.location == l->location; });
    return {from != feeds.reads.end() ? from->origin : l->location, l->cls};
}
// The rows of a project that has dependencies; an empty list for a folder without project.json or with rows of before.
Value rows_if_any(const std::string& project, const assets::PackageLock** previous, assets::ProjectPackages& declared) {
    std::string ignored;
    if (previous != nullptr) *previous = nullptr;
    if (!platform::exists(platform::join(project, "project.json")) || !assets::read_project_packages(project, declared, ignored) || declared.mode != Mode::Dependencies) return Value(Array{});
    if (previous != nullptr && declared.has_lock) *previous = &declared.lock;
    return declared.rows;
}
Value empty_parts() { return package_parts_json(PackageParts{}); }
Value strings_value(const std::vector<std::string>& items) {
    Array a;
    for (const std::string& x : items) a.emplace_back(x);
    return Value(std::move(a));
}
std::string lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}
// The store entry of an index entry: whether the store holds that version with that tree.
bool in_store(const PackageFeedEntry& e) {
    assets::LockedPackage l;
    l.name = e.name; l.version = e.version; l.source = "feed"; l.tree = e.tree;
    const std::string folder = assets::locked_package_folder({}, l);
    return !folder.empty() && platform::is_directory(folder);
}

// jage package search: what the read feeds offer, per name and feed, with this engine's candidate (manual 45, "jage package").
int search(const Options& o, const Reply& reply) {
    const std::string project = absolute(o.project);
    assets::ProjectPackages declared;
    const assets::PackageLock* previous = nullptr;
    const Value rows = rows_if_any(project, &previous, declared);
    Feeds feeds;
    Array notes;
    std::string refusal;
    if (!gather_feeds(project, o, in_place_feeds(project, rows, previous), false, feeds, notes, refusal)) return refuse(reply, refusal);
    const std::string text = lower(o.value);
    const auto matches = [&](const std::string& name, const std::string& display, const std::string& description) {
        return text.empty() || lower(name).find(text) != std::string::npos || lower(display).find(text) != std::string::npos || lower(description).find(text) != std::string::npos;
    };
    std::map<std::pair<std::string, std::string>, Value> rows_out;  // by name, then feed
    std::set<std::pair<std::string, std::string>> listed;
    for (const FeedRead& r : feeds.reads)
        for (const PackageFeedEntry& e : r.index.packages) {
            if (!listed.emplace(e.name, r.origin + " " + e.access).second) continue;
            std::vector<Offer> offers;
            for (const FeedRead& same : feeds.reads)
                if (same.origin == r.origin && same.index.access == r.index.access)
                    for (const PackageFeedEntry& x : same.index.packages) if (x.name == e.name) offers.push_back({&same, &x});
            std::ranges::sort(offers, [](const Offer& a, const Offer& b) { return assets::compare_package_versions(a.entry->version, b.entry->version) < 0; });
            const auto [candidate, newest] = newest_of(offers, false);
            if (candidate == nullptr && !o.all_engines) continue;
            const PackageFeedEntry& shown = *(candidate != nullptr ? candidate : newest)->entry;
            if (!matches(shown.name, shown.display_name, shown.description)) continue;
            rows_out[{shown.name, r.origin + " " + shown.access}] =
                Value(Object{{"name", Value(shown.name)}, {"display_name", Value(shown.display_name)}, {"description", Value(shown.description)}, {"class", Value(shown.access)},
                             {"feed", Value(r.origin)}, {"state", Value(candidate != nullptr && in_store(*candidate->entry) ? "installed" : "available")},
                             {"candidate", Value(candidate != nullptr ? candidate->entry->version : std::string())}, {"newest", Value(newest->entry->version)},
                             {"licence", Value(shown.licence)}, {"parts", package_parts_json(shown.parts)}});
        }
    for (const auto& [name, feed] : feeds.licensed) {
        if (!matches(name, {}, {})) continue;
        rows_out.try_emplace({name, feed + " licensed"},
                             Value(Object{{"name", Value(name)}, {"display_name", Value("")}, {"description", Value("")}, {"class", Value("licensed")}, {"feed", Value(feed)},
                                          {"state", Value("needs-licence")}, {"candidate", Value("")}, {"newest", Value("")}, {"licence", Value("")}, {"parts", empty_parts()}}));
    }
    Array packages, feed_list;
    for (auto& [key, row] : rows_out) packages.push_back(std::move(row));
    std::set<std::string> named;
    for (const FeedRead& r : feeds.reads)
        if (named.insert(r.origin).second) feed_list.emplace_back(Object{{"location", Value(r.origin)}, {"reachable", Value(r.reachable)}});
    std::vector<std::string> needs_key = feeds.needs_key;
    std::ranges::sort(needs_key);
    needs_key.erase(std::unique(needs_key.begin(), needs_key.end()), needs_key.end());
    if (reply.json) {
        print_json(Value(Object{{"feeds", Value(std::move(feed_list))}, {"packages", Value(std::move(packages))}, {"needs_key", strings_value(needs_key)}, {"notes", Value(std::move(notes))}}));
        return 0;
    }
    for (const Value& row : packages)
        std::printf("%s %s %s %s in %s%s%s\n", text_of(row, "name").c_str(), text_of(row, "candidate").empty() ? "-" : text_of(row, "candidate").c_str(), text_of(row, "class").c_str(),
                    text_of(row, "state").c_str(), text_of(row, "feed").c_str(), text_of(row, "description").empty() ? "" : ": ", text_of(row, "description").c_str());
    for (const std::string& access : needs_key) std::printf("needs-key %s\n", access.c_str());
    for (const Value& n : notes) std::printf("note %s\n", n.as_string().c_str());
    return 0;
}

// jage package outdated: per package of the lock its locked version, this engine's newest candidate and the newest of all with the reason it is none.
int outdated(const Options& o, const Reply& reply, const std::string& project) {
    assets::ProjectPackages declared;
    std::string refusal;
    if (!assets::read_project_packages(project, declared, refusal)) return refuse(reply, refusal);
    if (declared.mode == Mode::Legacy) return refuse(reply, "project.json declares packages rows: run jage package migrate first");
    Array packages, notes;
    if (declared.mode == Mode::Dependencies) {
        if (!declared.has_lock) return refuse(reply, (declared.lock_error.empty() ? "the project has no packages.lock.json" : declared.lock_error) + ": run jage package resolve");
        const Value& rows = declared.rows;
        Feeds feeds;
        if (!gather_feeds(project, o, in_place_feeds(project, rows, &declared.lock), false, feeds, notes, refusal) || !check_pins(project, rows, feeds, refusal)) return refuse(reply, refusal);
        for (const std::string& name : declared.lock.order) {
            const assets::LockedPackage& l = *assets::locked_package(declared.lock, name);
            const Value* row = row_named(rows, name);
            std::string candidate, newest, reason, yanked;
            if (l.source != "feed") reason = "a " + l.source + " package: update takes newer versions of feed packages";
            else {
                std::string two;
                const std::vector<Offer> offers = offers_of(feeds, name, pin_of(project, rows, name), two, locked_origin(feeds, &l));
                const Value* range = row != nullptr ? row->find("range") : nullptr;
                const bool wanted = prerelease(l.version) || (range != nullptr && prerelease(text_of(*range, "from")));
                for (const Offer& x : offers) if (x.entry->version == l.version && x.entry->sha256 == l.sha256) yanked = x.entry->yanked;
                if (!two.empty()) reason = two;
                else if (offers.empty()) reason = "no read feed offers it";
                else {
                    const auto [c, n] = newest_of(offers, wanted);
                    candidate = c != nullptr ? c->entry->version : std::string();
                    newest = n->entry->version;
                    if (c != n) reason = newest + ": " + not_offered(candidate_of(*n), assets::running_package_engine(), wanted);
                }
            }
            packages.emplace_back(Object{{"name", Value(name)}, {"direct", Value(row != nullptr)}, {"locked", Value(l.version)}, {"candidate", Value(candidate)}, {"newest", Value(newest)},
                                         {"reason", Value(reason)}, {"yanked", Value(yanked)}});
        }
    }
    if (reply.json) {
        print_json(Value(Object{{"packages", Value(std::move(packages))}, {"notes", Value(std::move(notes))}}));
        return 0;
    }
    for (const Value& p : packages) {
        const std::string c = text_of(p, "candidate"), l = text_of(p, "locked");
        std::printf("%s %s%s%s%s%s%s\n", text_of(p, "name").c_str(), l.c_str(), !c.empty() && c != l ? (" -> " + c).c_str() : "", text_of(p, "reason").empty() ? "" : ", ",
                    text_of(p, "reason").c_str(), text_of(p, "yanked").empty() ? "" : ", yanked: ", text_of(p, "yanked").c_str());
    }
    for (const Value& n : notes) std::printf("note %s\n", n.as_string().c_str());
    return 0;
}

// jage package info <name>[@<version>]: the versions the read feeds offer of a name and what one of them holds, from its index entry.
int info_by_name(const Options& o, const Reply& reply) {
    const std::string project = absolute(o.project);
    const std::size_t at = o.value.find('@');
    const std::string name = o.value.substr(0, at), wanted = at == std::string::npos ? std::string() : o.value.substr(at + 1);
    std::string version;
    if (!assets::plain_package_text(name)) return refuse(reply, name + " is no package name, archive (.jagepackage) or package folder");
    if (!wanted.empty() && !assets::parse_package_version(wanted, version)) return refuse(reply, "info " + name + "@<version> takes a version of three numbers: " + wanted);
    assets::ProjectPackages declared;
    const assets::PackageLock* previous = nullptr;
    const Value rows = rows_if_any(project, &previous, declared);
    Feeds feeds;
    Array notes;
    std::string refusal, two;
    if (!gather_feeds(project, o, in_place_feeds(project, rows, previous), false, feeds, notes, refusal) || !check_pins(project, rows, feeds, refusal)) return refuse(reply, refusal);
    const std::vector<Offer> offers =
        offers_of(feeds, name, pin_of(project, rows, name), two, locked_origin(feeds, previous != nullptr ? assets::locked_package(*previous, name) : nullptr));
    if (!two.empty()) return refuse(reply, two);
    if (offers.empty()) {
        for (const auto& [licensed, feed] : feeds.licensed)
            if (licensed == name) return refuse(reply, name + " is offered by " + feed + " in the licensed class, which this account does not hold");
        return refuse(reply, "there is no package " + name + " " + none_of(feeds));
    }
    const Value* row = row_named(rows, name);
    const bool pre = row != nullptr && row->find("range") != nullptr && prerelease(text_of(*row->find("range"), "from"));
    const auto [candidate, newest] = newest_of(offers, pre || prerelease(version));
    const Offer* chosen = candidate != nullptr ? candidate : newest;
    if (!version.empty()) {
        const auto named = std::ranges::find_if(offers, [&](const Offer& x) { return x.entry->version == version; });
        if (named == offers.end()) {
            std::string held;
            for (const Offer& x : offers) held += (held.empty() ? "" : ", ") + x.entry->version;
            return refuse(reply, "the feeds offer " + name + " " + held + ", not " + version);
        }
        chosen = &*named;
    }
    const PackageFeedEntry& e = *chosen->entry;
    const assets::PackageEngine engine = assets::running_package_engine();
    std::string reason;
    if (!assets::version_in_range(engine.version, e.compatible)) reason = "for engine " + assets::range_text(e.compatible) + ", this engine is " + engine.version;
    else if (!e.abi_layouts.empty() && std::ranges::find(e.abi_layouts, engine.layout) == e.abi_layouts.end()) reason = "its modules are for other gameplay ABI layouts than " + engine.layout;
    // the descriptor as the store holds it, else the members of the feed's index
    Value descriptor;
    std::string ignored;
    assets::LockedPackage l;
    l.name = e.name; l.version = e.version; l.source = "feed"; l.tree = e.tree;
    const std::string stored = in_store(e) ? platform::join(assets::locked_package_folder({}, l), "package.json") : std::string();
    if (stored.empty() || !detail::read_json_file(stored, descriptor, ignored) || descriptor.type() != Type::Object) {
        Array deps;
        for (const assets::PackageRequirement& r : e.dependencies) deps.emplace_back(Object{{"name", Value(r.name)}, {"range", range_value(r.range)}});
        descriptor = Value(Object{{"name", Value(e.name)}, {"version", Value(e.version)}, {"display_name", Value(e.display_name)}, {"description", Value(e.description)},
                                  {"licence", Value(e.licence)}, {"prefix", Value(e.prefix)}, {"engine", Value(Object{{"compatible", range_value(e.compatible)}})},
                                  {"platforms", strings_value(e.platforms)}, {"dependencies", Value(std::move(deps))}});
    }
    Array versions;
    for (const Offer& x : offers) {
        const std::string no = not_offered(candidate_of(x), engine, pre || prerelease(version));
        versions.emplace_back(Object{{"version", Value(x.entry->version)},
                                     {"engine", Value(Object{{"compatible", range_value(x.entry->compatible)}, {"abi_layouts", strings_value(x.entry->abi_layouts)}})},
                                     {"yanked", Value(!x.entry->yanked.empty())}, {"candidate", Value(no.empty())}, {"reason", Value(no)}, {"class", Value(x.entry->access)},
                                     {"feed", Value(x.read->origin)}});
    }
    if (reply.json) {
        print_json(Value(Object{{"package", std::move(descriptor)}, {"parts", package_parts_json(e.parts)}, {"bytes", Value(e.size)}, {"admits_engine", Value(reason.empty())},
                                {"reason", Value(reason)}, {"versions", Value(std::move(versions))}, {"notes", Value(std::move(notes))}}));
        return 0;
    }
    std::printf("%s %s, prefix %s, %s, %s, an archive of %llu bytes in %s\n", e.name.c_str(), e.version.c_str(), e.prefix.c_str(), e.access.c_str(), e.licence.c_str(),
                static_cast<unsigned long long>(e.size), chosen->read->origin.c_str());
    if (!e.description.empty()) std::printf("%s\n", e.description.c_str());
    std::printf("%s\n", reason.empty() ? "this engine is admitted" : reason.c_str());
    for (const Value& v : versions)
        std::printf("  %s%s%s\n", text_of(v, "version").c_str(), text_of(v, "reason").empty() ? "" : ": ", text_of(v, "reason").c_str());
    for (const Value& n : notes) std::printf("note %s\n", n.as_string().c_str());
    return 0;
}

// jage package yank <name>@<version> --feed <folder> --reason <text>, or --undo.
int yank(const Options& o, const Reply& reply) {
    const std::size_t at = o.value.find('@');
    if (at == std::string::npos) return usage("yank names <name>@<version>");
    const std::string name = o.value.substr(0, at);
    std::string version;
    if (!assets::plain_package_text(name)) return refuse(reply, name + " is no package name");
    if (!assets::parse_package_version(o.value.substr(at + 1), version)) return refuse(reply, "yank " + name + "@<version> takes a version of three numbers: " + o.value.substr(at + 1));
    YankResult r;
    std::string error;
    if (!yank_package(absolute(o.feed), name, version, o.reason, o.undo, o.key_file, export_home(), r, error)) return refuse(reply, error);
    const PackageFeedEntry& e = r.entry;
    if (reply.json) {
        print_json(Value(Object{{"archive", Value(platform::join(r.feed, e.file))}, {"sha256", Value(e.sha256)}, {"size", Value(e.size)}, {"tree", Value(e.tree)}, {"class", Value(e.access)},
                                {"signing", Value(r.signing)}, {"abi_layouts", strings(e.abi_layouts)}, {"left_out", Value(Array{})}, {"feed", Value(r.feed)},
                                {"generation", Value(r.generation)}, {"published", Value(Array{})}, {"yanked", Value(e.yanked)}}));
        return 0;
    }
    if (e.yanked.empty()) std::printf("%s %s is no longer yanked in %s; the feed's package index is at generation %llu\n", e.name.c_str(), e.version.c_str(), r.feed.c_str(),
                                      static_cast<unsigned long long>(r.generation));
    else std::printf("%s %s is yanked in %s: %s; the feed's package index is at generation %llu\n", e.name.c_str(), e.version.c_str(), r.feed.c_str(), e.yanked.c_str(),
                     static_cast<unsigned long long>(r.generation));
    return 0;
}
// link records a folder for a package of a current lock in cache/packages/links.json after every reader's checks; unlink removes the record.
int link(const Options& o, const std::string& project, const Reply& reply) {
    std::string refusal;
    assets::ProjectPackages declared;
    if (!assets::read_project_packages(project, declared, refusal)) return refuse(reply, refusal);
    if (declared.mode != Mode::Dependencies)
        return refuse(reply, declared.mode == Mode::Legacy ? "project.json declares packages rows: run jage package migrate first" : "project.json declares no dependencies");
    std::vector<assets::PackageLink> links;
    if (!assets::read_package_links(project, links, refusal)) return refuse(reply, refusal);
    const auto at = std::ranges::find(links, o.value, &assets::PackageLink::name);
    Result result;
    if (o.action == "unlink") {
        if (at == links.end()) return refuse(reply, o.value + " is not linked");
        links.erase(at);
        if (!assets::write_package_links(project, links, refusal)) return refuse(reply, refusal);
        // removing a link is always taken; what the rest of the project lacks is a note
        if (!refresh_project(project, nullptr, result.notes, refusal)) result.notes.emplace_back(refusal);
    } else {
        if (!declared.has_lock) return refuse(reply, (declared.lock_error.empty() ? "the project has no packages.lock.json" : declared.lock_error) + ": run jage package resolve");
        std::string reason;
        if (!assets::package_lock_current(project, declared.rows, declared.lock, assets::running_package_engine(), reason))
            return refuse(reply, "packages.lock.json is stale: " + reason + ": run jage package resolve");
        if (assets::locked_package(declared.lock, o.value) == nullptr) return refuse(reply, o.value + " is no package of the project's lock: jage package add " + o.value + " first");
        const std::string& given = o.values.front();
        const std::string folder = canonical(platform::normalize(platform::is_absolute(given) ? given : platform::join(project, given)));
        if (!platform::is_directory(folder)) return refuse(reply, given + " is no folder");
        if (at != links.end()) at->folder = folder;
        else links.push_back(assets::PackageLink{o.value, folder});
        std::ranges::sort(links, {}, &assets::PackageLink::name);
        std::vector<assets::GamePackage> closure;
        if (!assets::read_locked_packages(project, declared.rows, declared.lock, links, closure, refusal)) return refuse(reply, refusal);
        if (!assets::write_package_links(project, links, refusal) || !refresh_project(project, nullptr, result.notes, refusal)) return refuse(reply, refusal);
    }
    if (!describe(project, result, refusal)) return refuse(reply, refusal);
    print(project, result, reply, false);
    return 0;
}

// One folder of the store: a feed entry <name>/<version>+<tree>, a git entry _git/<name>/<commit>, a folder placed by hand <name>/<version>.
struct CacheEntry {
    std::string name, version, tree, source, folder, parent, leaf;
    std::int64_t bytes = 0;
};
std::vector<CacheEntry> cache_entries(const std::string& store) {
    std::vector<CacheEntry> out;
    const std::string home = export_home();
    const auto children = [](const std::string& dir) {
        std::vector<platform::FileInfo> entries;
        std::vector<std::string> names;
        if (platform::list_directory(dir, entries))
            for (const platform::FileInfo& e : entries) if (e.directory && !e.link && !e.name.starts_with(".")) names.push_back(e.name);
        std::ranges::sort(names);
        return names;
    };
    for (const std::string& name : children(store)) {
        if (name == "_git") {
            for (const std::string& package : children(platform::join(store, name)))
                for (const std::string& commit : children(platform::join(platform::join(store, name), package))) {
                    CacheEntry e{package, {}, {}, "git", platform::join(platform::join(platform::join(store, name), package), commit), platform::join(platform::join(store, name), package), commit};
                    assets::PackageDescriptor d;
                    std::string why;
                    if (assets::read_package_descriptor(e.folder, d, why)) e.version = d.version;
                    e.bytes = folder_bytes(e.folder);
                    out.push_back(std::move(e));
                }
            continue;
        }
        if (!assets::plain_package_text(name)) continue;
        for (const std::string& leaf : children(platform::join(store, name))) {
            CacheEntry e{name, leaf.substr(0, leaf.find('+')), {}, leaf.find('+') == std::string::npos ? "legacy" : "feed", platform::join(platform::join(store, name), leaf),
                         platform::join(store, name), leaf};
            std::string text, sig, why;
            ExportKey key;
            PackageManifest m;
            if (e.source == "feed" && detail::read_installed_manifest(e.folder, text, sig) && detail::verify_manifest_signature(kKindPackage, text, sig, {}, home, key, why) &&
                read_package_manifest(text, m, why))
                e.tree = package_tree_hash(m.files);
            e.bytes = folder_bytes(e.folder);
            out.push_back(std::move(e));
        }
    }
    return out;
}
// cache list: the store with the bytes of each entry; cache remove <name>[@<version>]: the feed and git entries of that name, never a folder placed by hand.
int cache(const Options& o, const Reply& reply) {
    const std::string store = assets::package_store_directory();
    std::vector<CacheEntry> entries = cache_entries(store);
    if (o.value == "remove") {
        const std::string name = o.values.front().substr(0, o.values.front().find('@'));
        const std::string version = o.values.front().find('@') == std::string::npos ? std::string() : o.values.front().substr(o.values.front().find('@') + 1);
        std::erase_if(entries, [&](const CacheEntry& e) { return e.name != name || e.source == "legacy" || (!version.empty() && e.version != version); });
        if (entries.empty()) return refuse(reply, "the package store " + store + " holds no entry of " + name + (version.empty() ? std::string() : " " + version) + " that it installed");
        for (const CacheEntry& e : entries) {
            platform::FileLock lock;
            std::string error;
            if (!detail::lock_store_entry(e.parent, e.leaf, lock, error) || !detail::remove_aside(e.folder, error)) return refuse(reply, error);
        }
    }
    const std::string mirrors = package_git_mirror_folder();
    if (reply.json) {
        Array packages;
        for (const CacheEntry& e : entries)
            packages.emplace_back(Object{{"name", Value(e.name)}, {"version", Value(e.version)}, {"tree", Value(e.tree)}, {"commit", Value(e.source == "git" ? e.leaf : std::string())},
                                         {"source", Value(e.source)}, {"bytes", Value(e.bytes)}});
        print_json(Value(Object{{"store", Value(store)}, {"mirrors", Value(mirrors)}, {"packages", Value(std::move(packages))}}));
        return 0;
    }
    std::printf("%s %s\n", o.value == "remove" ? "removed from the store" : "store", store.c_str());
    std::printf("git mirrors %s\n", mirrors.c_str());
    for (const CacheEntry& e : entries)
        std::printf("%s %s %s %lld bytes%s\n", e.name.c_str(), e.version.empty() ? "-" : e.version.c_str(), e.source.c_str(), static_cast<long long>(e.bytes),
                    e.source == "git" ? (" commit " + e.leaf).c_str() : "");
    return 0;
}
}  // namespace

int package_command(std::span<const std::string_view> args) {
    constexpr std::string_view kActions = "list, add, remove, update, resolve, restore, migrate, search, outdated, info, link, unlink, cache, pack, publish, yank or verify";
    if (args.empty()) return usage("expected " + std::string(kActions));
    Options o;
    Reply reply;
    o.action = std::string(args.front());
    o.project = platform::current_directory();
    const auto is = [&](std::initializer_list<std::string_view> actions) { return std::ranges::find(actions, std::string_view(o.action)) != actions.end(); };
    const bool reads_feeds = is({"add", "update", "resolve", "restore", "migrate", "search", "outdated", "info"});
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool takes_value = (a == "--project" && !is({"pack", "publish", "yank"})) || ((a == "--prefix" || a == "--override") && is({"add"})) ||
                                 ((a == "--out" || a == "--class") && is({"pack"})) || (a == "--key-file" && (reads_feeds || is({"verify", "publish", "yank"}))) ||
                                 ((a == "--from" || a == "--token-file" || a == "--pin") && reads_feeds) || (a == "--feed" && is({"publish", "yank"})) ||
                                 (a == "--to" && is({"update"})) || (a == "--reason" && is({"yank"})) ||
                                 ((a == "--git" || a == "--rev" || a == "--subfolder") && is({"add"})) || (a == "--timeout" && is({"search", "outdated", "info"}));
        if (takes_value && i + 1 < args.size()) {
            const std::string next(args[++i]);
            if (a == "--project") o.project = next;
            else if (a == "--prefix") o.prefix = next;
            else if (a == "--out") o.out = next;
            else if (a == "--class") o.cls = next;
            else if (a == "--key-file") { o.key_files.push_back(next); if (o.key_file.empty()) o.key_file = next; }
            else if (a == "--from") o.from.push_back(next);
            else if (a == "--feed") o.feed = next;
            else if (a == "--to") o.to = next;
            else if (a == "--token-file") o.token_file = next;
            else if (a == "--pin") o.pin = next;
            else if (a == "--reason") o.reason = next;
            else if (a == "--git") { o.git = next; o.git_given = true; }
            else if (a == "--rev") o.rev = next;
            else if (a == "--subfolder") o.subfolder = next;
            else if (a == "--timeout") {
                std::int64_t seconds = 0;
                const bool digits = !next.empty() && next.size() <= 4 && std::ranges::all_of(next, [](char c) { return c >= '0' && c <= '9'; });
                if (digits) for (const char c : next) seconds = seconds * 10 + (c - '0');
                if (seconds < 1 || seconds > kMaxFeedTimeout)
                    return usage("--timeout takes whole seconds from 1 to " + std::to_string(kMaxFeedTimeout) + ": " + next);
                o.timeout_seconds = seconds;
            } else o.overrides.push_back(next);
        } else if (a == "--json") reply.json = true;
        else if (a == "--progress" && is({"add", "remove", "update", "resolve", "restore"})) reply.progress = true;
        else if (a == "--dry-run" && is({"add", "remove", "update", "resolve", "migrate"})) o.dry_run = true;
        else if (a == "--tree" && is({"list"})) o.tree = true;
        else if (a == "--offline" && is({"restore"})) o.offline = true;
        else if (a == "--all-engines" && is({"search"})) o.all_engines = true;
        else if (a == "--undo" && is({"yank"})) o.undo = true;
        else if (!a.starts_with('-') && is({"update", "publish"})) o.values.emplace_back(a);
        else if (!a.starts_with('-') && o.value.empty() && is({"add", "remove", "pack", "verify", "info", "search", "yank", "link", "unlink", "cache"})) o.value = std::string(a);
        else if (!a.starts_with('-') && o.values.empty() && is({"link", "cache"})) o.values.emplace_back(a);
        else return usage("unknown or incomplete argument " + std::string(a));
    }
    if (reply.json && reply.progress) return usage("--json and --progress exclude each other");
    // search, outdated and info have one bound for the whole run, which starts here
    if (is({"search", "outdated", "info"})) {
        if (o.timeout_seconds == 0) o.timeout_seconds = kDefaultFeedTimeout;
        o.deadline_ns = platform::monotonic_ns() + o.timeout_seconds * 1000000000LL;
    }
    if ((!o.token_file.empty() || !o.pin.empty()) && std::ranges::none_of(o.from, [](const std::string& f) { return is_feed_url(f); }))
        return usage("--token-file and --pin go with --from <url> of a feed service");
    std::set<std::string> from_urls;
    for (const std::string& f : o.from) if (is_feed_url(f)) from_urls.insert(feed_location(f));
    std::string env_token;
    // one token and one pin belong to one feed service: never sent to a second --from URL
    if (from_urls.size() > 1 && (!o.token_file.empty() || !o.pin.empty() || (platform::get_env("JAGE_EXPORT_TOKEN", env_token) && !env_token.empty())))
        return usage("--token-file, --pin and JAGE_EXPORT_TOKEN go to one feed service: give one --from <url>, and add the others with jage export feeds add <name> <url> --token-file <file>");
    // the records of the long steps and the last one, written through core::Progress
    core::Progress records(reply.progress);
    if (reply.progress) {
        reply.records = &records;
        o.progress = &records;
    }
    if (o.action == "pack") {
        if (o.value.empty() || o.out.empty()) return usage("pack needs the package folder and --out <file>");
        return pack(o, reply);
    }
    if (o.action == "publish") {
        if (o.values.empty() || o.feed.empty()) return usage("publish needs one or more archives and --feed <folder>");
        if (o.key_files.size() > 1) return usage("publish takes one --key-file, the key of the archives' vendor class");
        return publish(o, reply);
    }
    if (o.action == "info") {
        if (o.value.empty()) return usage("info needs an archive, a package folder or a package name");
        const Target t = target_of(o, o.value);
        if (t == Target::Unclear) return refuse(reply, unclear(o.value));
        if (t == Target::Name) return info_by_name(o, reply);
        if (!o.from.empty()) return usage("--from goes with info <name>");
        if (std::ranges::find(args, std::string_view("--timeout")) != args.end()) return usage("--timeout goes with info <name>");
        return info(o, reply);
    }
    if (o.action == "yank") {
        if (o.value.empty() || o.feed.empty() || (o.reason.empty() != o.undo)) return usage("yank needs <name>@<version>, --feed <folder> and --reason <text>, or --undo instead of --reason");
        return yank(o, reply);
    }
    if (o.action == "search") return search(o, reply);
    if (o.action == "verify") {
        if (!o.key_file.empty() && !build::package_archive_name(o.value)) return usage("--key-file goes with verify <archive>");
        return verify(o, reply);
    }
    if (o.action == "cache") {
        if (o.value == "list" && o.values.empty()) return cache(o, reply);
        if (o.value == "remove" && o.values.size() == 1) return cache(o, reply);
        return usage("cache takes list, or remove <name>[@<version>]");
    }
    if (!is({"list", "add", "remove", "update", "resolve", "restore", "migrate", "outdated", "link", "unlink"})) return usage("expected " + std::string(kActions));
    if (o.action == "add" && o.git_given == !o.value.empty()) return usage("add needs a package name, a folder or --git <url>, one of them");
    if (o.action == "add" && !o.git_given && (!o.rev.empty() || !o.subfolder.empty())) return usage("--rev and --subfolder go with --git");
    if (o.action == "remove" && o.value.empty()) return usage("remove needs a package name");
    if (o.action == "link" && (o.value.empty() || o.values.size() != 1)) return usage("link needs a package name and a folder");
    if (o.action == "unlink" && o.value.empty()) return usage("unlink needs a package name");
    if (!o.to.empty() && o.values.size() != 1) return usage("--to goes with update of one package");
    const std::string project = platform::normalize(platform::is_absolute(o.project) ? o.project : platform::join(platform::current_directory(), o.project));
    if (!platform::exists(platform::join(project, "project.json"))) return refuse(reply, project + " holds no project.json");
    std::string refusal_of_lock;
    // migrate stays open: jage project update sends a project of packages rows there first
    if (is({"add", "remove", "update", "resolve", "link", "unlink"}) && !o.dry_run && !platform::check_project_engine_pin(project, "package " + o.action, refusal_of_lock)) return refuse(reply, refusal_of_lock);
    ProjectWriteLock writer;
    if (is({"add", "remove", "update", "resolve", "restore", "migrate", "link", "unlink"}) && !o.dry_run && !writer.acquire(project, o.action, refusal_of_lock)) return refuse(reply, refusal_of_lock);

    if (o.action == "link" || o.action == "unlink") return link(o, project, reply);
    std::string refusal;
    Result result;
    if (o.action == "list") {
        if (!describe(project, result, refusal)) return refuse(reply, refusal);
        print(project, result, reply, o.tree);
        return 0;
    }
    if (o.action == "outdated") return outdated(o, reply, project);
    assets::ProjectPackages declared;
    if (!assets::read_project_packages(project, declared, refusal)) return refuse(reply, refusal);
    if (o.action == "migrate" ? declared.mode != Mode::Legacy : declared.mode == Mode::Legacy)
        return refuse(reply, o.action == "migrate" ? "project.json declares no packages rows to migrate" : "project.json declares packages rows: run jage package migrate first");
    if ((o.action == "resolve" || o.action == "restore") && declared.mode == Mode::None) {
        result.lock_state = "current";
        print(project, result, reply, false);
        return 0;
    }
    Value rows = declared.mode == Mode::Dependencies ? declared.rows : Value(Array{});
    const assets::PackageLock* previous = declared.has_lock ? &declared.lock : nullptr;
    // the feeds are read once, when a command first needs them; a command that writes remembers their generations
    Feeds feeds;
    const std::vector<std::string> in_place = in_place_feeds(project, rows, previous);
    const auto read_feeds = [&](Feeds& f) { return gather_feeds(project, o, in_place, !o.dry_run, f, result.notes, refusal); };
    std::map<std::string, std::string> signing;

    if (o.action == "restore") {
        if (!declared.has_lock && declared.lock_error.empty() && rows.as_array().empty()) {
            result.lock_state = "current";
            print(project, result, reply, false);
            return 0;
        }
        if (!declared.has_lock) return refuse(reply, (declared.lock_error.empty() ? "the project has no packages.lock.json" : declared.lock_error) + ": run jage package resolve");
        std::string reason;
        if (!assets::package_lock_matches_rows(project, rows, declared.lock, reason)) return refuse(reply, "packages.lock.json is stale: " + reason + ": run jage package resolve");
        std::vector<std::string> missing;
        if (!install_locked(project, declared.lock, o, &feeds, read_feeds, signing, missing, refusal)) return refuse(reply, refusal);
        if (!missing.empty()) return refuse(reply, "restore installed what it found and misses " + std::to_string(missing.size()) + " packages: " + joined(missing, "; "));
        result.lock_state = assets::package_lock_current(project, rows, declared.lock, assets::running_package_engine(), reason) ? "current" : "stale";
        if (result.lock_state == "stale") result.stale_reason = reason + ": run jage package resolve";
        fill_from_lock(project, rows, declared.lock, result);
        for (Value& p : result.packages)
            if (const auto s = signing.find(text_of(p, "name")); s != signing.end()) p.set("signing", Value(s->second));
        print(project, result, reply, false);
        return 0;
    }
    if (!declared.lock_error.empty()) result.notes.emplace_back(declared.lock_error + ": resolved without a previous lock");

    std::vector<std::string> update, refetch;
    std::map<std::string, std::string> exact;
    std::map<std::string, assets::LockedPackage> fetched;  // the git rows this command fetched, by name
    bool need_feeds = false;
    if (o.action == "add") {
        assets::PackageDescriptor d;
        // a bare package name, optionally with @<version> or @<from>..<below>, reads the feeds; a folder is written with a slash (./kit, ../kit)
        const bool folder = !o.git_given && (o.value.find_first_of("/\\") != std::string::npos || !assets::plain_package_text(o.value.substr(0, o.value.find('@'))));
        Value row;
        if (o.git_given) {
            // the row's members are checked before git sees one of them; its name is the one the fetched descriptor holds
            row = Value(Object{{"name", Value("git-source")}, {"git", Value(o.git)}});
            if (!o.rev.empty()) row.set("rev", Value(o.rev));
            if (!o.subfolder.empty()) row.set("subfolder", Value(o.subfolder));
            if (!assets::check_dependency_rows(Value(Array{row}), refusal)) return refuse(reply, refusal);
            assets::LockedPackage got;
            if (!fetch_git_package({}, o.git, o.rev, o.subfolder, o.dry_run, got, refusal, git_step(o))) return refuse(reply, refusal);
            if (!o.prefix.empty() && !got.prefix.empty() && o.prefix != got.prefix) return refuse(reply, "package " + got.name + " states the prefix " + got.prefix + ", not " + o.prefix);
            d.name = got.name;
            d.prefix = got.prefix;
            row.set("name", Value(got.name));
            fetched[got.name] = std::move(got);
        } else if (folder) {
            if (!relative_folder(o.value)) return refuse(reply, "add takes the package folder relative to the project, with forward slashes: " + o.value);
            if (!assets::read_package_descriptor(platform::normalize(platform::join(project, o.value)), d, refusal)) return refuse(reply, refusal);
            if (!o.prefix.empty() && !d.prefix.empty() && o.prefix != d.prefix) return refuse(reply, "package " + d.name + " states the prefix " + d.prefix + ", not " + o.prefix);
            row = Value(Object{{"name", Value(d.name)}, {"path", Value(o.value)}});
        } else {
            const std::size_t at = o.value.find('@');
            d.name = o.value.substr(0, at);
            const std::string spec = at == std::string::npos ? std::string() : o.value.substr(at + 1);
            if (!read_feeds(feeds)) return refuse(reply, refusal);
            if (!check_pins(project, rows, feeds, refusal)) return refuse(reply, refusal);
            const std::vector<PackageCandidate> offered = candidates_of(feeds, previous);
            if (std::ranges::none_of(offered, [&](const PackageCandidate& c) { return c.package.name == d.name; }))
                for (const auto& [licensed, feed] : feeds.licensed)
                    if (licensed == d.name) return refuse(reply, d.name + " is offered by " + feed + " in the licensed class, which this account does not hold");
            assets::PackageRange range;
            if (const std::size_t dots = spec.find(".."); dots != std::string::npos) {
                std::string from, below;
                if (!assets::parse_package_version(spec.substr(0, dots), from) || !assets::parse_package_version(spec.substr(dots + 2), below) || assets::compare_package_versions(from, below) >= 0)
                    return refuse(reply, "add " + d.name + "@<from>..<below> takes two versions, from below below: " + spec);
                range = {from, below};
            } else if (!spec.empty()) {
                if (!assets::parse_package_version(spec, range.from)) return refuse(reply, "add " + d.name + "@<version> takes a version of three numbers: " + spec);
                range.below = next_major(range.from);
            } else {
                std::string why;
                range.from = newest_offered(offered, d.name, false, why);
                if (range.from.empty())
                    return refuse(reply, why.empty() ? "there is no package " + d.name + " " + none_of(feeds) : "no version of " + d.name + " in the feeds runs with this engine: " + why);
                range.below = next_major(range.from);
            }
            row = Value(Object{{"name", Value(d.name)}, {"range", range_value(range)}});
            if (!o.prefix.empty()) row.set("prefix", Value(o.prefix));
            need_feeds = true;
        }
        if (row_named(rows, d.name) != nullptr) return refuse(reply, d.name + " is a dependency of the project already");
        if ((folder || o.git_given) && !o.prefix.empty() && d.prefix.empty()) row.set("prefix", Value(o.prefix));
        if (!o.overrides.empty()) {
            Array list;
            for (const std::string& x : o.overrides) list.emplace_back(x);
            row.set("overrides", Value(std::move(list)));
        }
        rows.as_array().push_back(std::move(row));
        if (!assets::check_dependency_rows(rows, refusal)) return refuse(reply, refusal);
    } else if (o.action == "remove") {
        const auto count = std::erase_if(rows.as_array(), [&](const Value& r) { return text_of(r, "name") == o.value; });
        if (count == 0) return refuse(reply, o.value + " is no dependency of the project");
    } else if (o.action == "update") {
        if (!read_feeds(feeds)) return refuse(reply, refusal);
        if (!check_pins(project, rows, feeds, refusal)) return refuse(reply, refusal);
        need_feeds = true;
        const std::vector<PackageCandidate> offered = candidates_of(feeds, previous);
        std::vector<std::string> names = o.values;
        if (names.empty()) {
            for (const Value& r : rows.as_array()) if (r.find("range") != nullptr || r.find("git") != nullptr) names.push_back(text_of(r, "name"));
            if (previous != nullptr)
                for (const assets::LockedPackage& l : previous->packages)
                    if (l.source == "feed" && row_named(rows, l.name) == nullptr) names.push_back(l.name);
        }
        for (const std::string& name : names) {
            Value* row = nullptr;
            for (Value& r : rows.as_array()) if (text_of(r, "name") == name) row = &r;
            if (row != nullptr && row->find("git") != nullptr) {
                if (!o.to.empty()) return refuse(reply, "--to sets the version of a feed row, and " + name + " comes from a git source: update fetches its rev again");
                refetch.push_back(name);
                continue;
            }
            if (row != nullptr && row->find("range") == nullptr) return refuse(reply, name + " comes from a path source: update takes newer versions of feed and git packages");
            if (row == nullptr && (previous == nullptr || assets::locked_package(*previous, name) == nullptr)) return refuse(reply, name + " is no package of the project");
            if (row == nullptr && !o.to.empty()) return refuse(reply, "--to sets the range of a row, and " + name + " has none: jage package add " + name + "@" + o.to + " gives it one");
            update.push_back(name);
            if (row == nullptr) continue;
            assets::PackageRange range{text_of(*row->find("range"), "from"), text_of(*row->find("range"), "below")};
            std::string to = o.to, why;
            if (!to.empty()) {
                // --to locks exactly that version, which lies inside the row's range; the range itself is changed in project.json
                if (!assets::parse_package_version(o.to, to)) return refuse(reply, "--to takes a version of three numbers: " + o.to);
                if (!assets::version_in_range(to, range))
                    return refuse(reply, "update " + name + " --to " + to + " takes a version inside the row's range " + assets::range_text(range) + ", and " + to +
                                             " is outside it: change the range in project.json, then run jage package update " + name);
                const auto offered_to = std::ranges::find_if(offered, [&](const PackageCandidate& c) { return c.package.name == name && c.package.version == to; });
                if (offered_to == offered.end()) return refuse(reply, "there is no package " + name + " " + to + " " + none_of(feeds));
                if (const std::string no = not_offered(*offered_to, assets::running_package_engine(), true); !no.empty())
                    return refuse(reply, name + " " + to + " is no version this engine takes: " + no);
                exact[name] = to;
                range.from = to;
                row->set("range", range_value(range));
                continue;
            }
            to = newest_offered(offered, name, prerelease(range.from), why);
            if (to.empty() || to == range.from || assets::compare_package_versions(to, range.from) < 0) continue;
            range.from = to;
            if (assets::compare_package_versions(to, range.below) >= 0) range.below = next_major(to);
            row->set("range", range_value(range));
        }
    } else if (o.action == "migrate") {
        // a row without a path needs only its version text, not the folder placed by hand that the feed's archive replaces
        for (const Value& old : declared.rows.as_array()) {
            const std::string name = text_of(old, "name"), path = text_of(old, "path");
            Value row;
            if (path.empty()) {
                std::string version;
                if (!assets::parse_package_version(text_of(old, "version"), version, true))
                    return refuse(reply, "the row " + name + " " + text_of(old, "version") + " has no path and no version a feed could offer: give the row a path");
                if (!read_feeds(feeds)) return refuse(reply, refusal);
                const std::vector<PackageCandidate> offered = candidates_of(feeds, nullptr);
                const auto entry = std::ranges::find_if(offered, [&](const PackageCandidate& c) { return c.package.name == name && c.package.version == version; });
                if (entry == offered.end())
                    return refuse(reply, "the row " + name + " " + text_of(old, "version") + " has no path, and " + name + " " + version + " is " + none_of(feeds) +
                                         ": jage export feeds add <feed name> <folder> names the feed that holds it");
                row = Value(Object{{"name", Value(name)}, {"range", range_value({version, next_major(version)})}});
                if (const std::string prefix = text_of(old, "prefix"); !prefix.empty() && prefix != entry->package.prefix) row.set("prefix", Value(prefix));
                if (const std::string placed = platform::join(platform::join(assets::package_store_directory(), name), text_of(old, "version")); platform::is_directory(placed))
                    result.notes.emplace_back("the folder " + placed + " placed by hand stays and is no longer read: the game gets " + name + " " + version +
                                              " as the feed's archive holds it, which equals that folder only where their files are the same");
                need_feeds = true;
            } else {
                assets::PackageDescriptor d;
                if (!assets::read_package_descriptor(platform::normalize(platform::is_absolute(path) ? path : platform::join(project, path)), d, refusal)) return refuse(reply, refusal);
                row = Value(Object{{"name", Value(name)}, {"path", Value(path)}});
                if (const std::string prefix = text_of(old, "prefix"); !prefix.empty() && prefix != d.prefix) row.set("prefix", Value(prefix));
            }
            if (const Value* overrides = old.find("overrides"); overrides != nullptr && overrides->type() == Type::Array && !overrides->as_array().empty()) row.set("overrides", *overrides);
            rows.as_array().push_back(std::move(row));
        }
        if (!assets::check_dependency_rows(rows, refusal)) return refuse(reply, refusal);
    }

    // a git row the previous lock does not hold as it is written, or one update names, is fetched; every other keeps its locked commit
    for (const Value& row : rows.as_array()) {
        const std::string name = text_of(row, "name");
        if (row.find("git") == nullptr || fetched.contains(name) || (git_kept(previous, row) != nullptr && std::ranges::find(refetch, name) == refetch.end())) continue;
        assets::LockedPackage got;
        if (!fetch_git_package(name, text_of(row, "git"), text_of(row, "rev"), text_of(row, "subfolder"), o.dry_run, got, refusal, git_step(o))) return refuse(reply, refusal);
        fetched[name] = std::move(got);
    }
    // the previous lock alone where it holds every choice; the feeds where it does not
    assets::PackageLock lock;
    const auto run = [&](const Feeds& with, std::string& why) {
        ResolveInput in;
        if (!roots_of(project, rows, previous, fetched, in.roots, why)) return false;
        for (PackageRoot& r : in.roots) r.feed = origin_of(project, r.feed);
        in.roots_hash = assets::package_roots_hash(rows);
        in.engine = assets::running_package_engine();
        in.previous = previous;
        in.update = update;
        in.exact = exact;
        in.game_folders = game_folders(project);
        in.index = candidates_of(with, previous);
        return resolve_packages(in, lock, why);
    };
    if (need_feeds || !run(Feeds{}, refusal)) {
        if (!feeds.read && !read_feeds(feeds)) return refuse(reply, refusal);
        if (!check_pins(project, rows, feeds, refusal) || !run(feeds, refusal)) return refuse(reply, refusal);
    }
    for (const auto& [name, version] : exact)
        if (const assets::LockedPackage* got = assets::locked_package(lock, name); got == nullptr || got->version != version)
            return refuse(reply, name + " " + version + " does not meet what the project's other packages require of " + name + ": jage package list --tree names them");
    if (o.action == "remove")
        if (const assets::LockedPackage* still = assets::locked_package(lock, o.value)) {
            std::string by;
            for (const assets::LockedPackage& p : lock.packages)
                if (std::ranges::find(p.dependencies, still->name, &assets::PackageRequirement::name) != p.dependencies.end()) by += (by.empty() ? "" : ", ") + p.name;
            return refuse(reply, o.value + " is still needed by " + by + ": remove " + by + " first");
        }
    std::vector<std::string> csproj;
    if (!project_files(project, csproj, refusal)) return refuse(reply, refusal + ": nothing was written");
    // the store gets what the new lock names before any project file is written; --dry-run writes nothing
    // resolve writes the lock without what no feed gave, noted below, so an offline machine is not sent between resolve and restore
    if (!o.dry_run) {
        std::vector<std::string> missing;
        if (!install_locked(project, lock, o, &feeds, read_feeds, signing, missing, refusal)) return refuse(reply, refusal);
        if (!missing.empty() && o.action != "resolve") return refuse(reply, "the lock needs " + std::to_string(missing.size()) + " packages no feed gave: " + joined(missing, "; "));
    }
    // a feed's index does not name tool_files: the store's entry does, else the lock of before for the same bytes
    for (assets::LockedPackage& p : lock.packages) {
        if (p.source != "feed") continue;
        assets::PackageDescriptor d;
        std::string why;
        const assets::LockedPackage* was = previous != nullptr ? assets::locked_package(*previous, p.name) : nullptr;
        if (const std::string entry = assets::locked_package_folder(project, p); platform::is_directory(entry) && assets::read_package_descriptor(entry, d, why, assets::DescriptorRead::StoreEntry)) p.tool_files = d.tool_files;
        else if (was != nullptr && was->tree == p.tree) p.tool_files = was->tool_files;
    }
    // every reader's checks on the new closure before anything is written, so a refusal leaves the project as it was
    std::vector<std::string> absent;
    for (const assets::LockedPackage& p : lock.packages)
        if (p.source != "path" && !platform::is_directory(assets::locked_package_folder(project, p))) absent.push_back(p.name + " " + p.version);
    // a link whose package the new lock no longer holds is dropped with the lock's write
    std::vector<assets::PackageLink> links, kept_links;
    if (!assets::read_package_links(project, links, refusal)) return refuse(reply, refusal);
    for (const assets::PackageLink& l : links) {
        if (assets::locked_package(lock, l.name) != nullptr) kept_links.push_back(l);
        else result.notes.emplace_back("the link of " + l.name + " to " + l.folder + " is dropped: the lock no longer holds " + l.name);
    }
    std::vector<assets::GamePackage> closure;
    if (absent.empty() && !assets::read_locked_packages(project, rows, lock, kept_links, closure, refusal)) return refuse(reply, refusal);
    for (const std::string& a : absent) result.notes.emplace_back(a + " is not in the package store: jage package restore installs it, and the readers' checks run then");
    result.changed = changes(previous, lock);
    for (const std::string& name : lock.order) {
        const assets::LockedPackage* now = assets::locked_package(lock, name);
        const assets::LockedPackage* was = previous != nullptr ? assets::locked_package(*previous, name) : nullptr;
        if (now->source != "feed" && (was == nullptr || was->source != now->source)) result.notes.emplace_back(name + " is unsigned: its code builds and runs as your own");
    }
    if (!o.dry_run) {
        // the last point to stop with nothing written: the links, the .csproj files, project.json and the lock follow without a step between them
        if (!step(o, "write", 0, 0, refusal)) return refuse(reply, refusal);
        if (o.action == "migrate") {
            bool removed = false;
            for (const std::string& file : csproj)
                if (!assets::remove_package_references(file, removed, refusal)) return refuse(reply, refusal);
        }
        if (kept_links.size() != links.size() && !assets::write_package_links(project, kept_links, refusal)) return refuse(reply, refusal);
        const bool rows_changed = o.action != "resolve" && (o.action != "update" || core::json::write(rows) != core::json::write(declared.rows));
        if (!write_project(project, declared.document, rows_changed ? &rows : nullptr, lock, o.progress, result.notes, refusal)) return refuse(reply, refusal);
    }
    result.lock_state = "written";
    fill_from_lock(project, rows, lock, result);
    for (Value& p : result.packages)
        if (const auto s = signing.find(text_of(p, "name")); s != signing.end()) p.set("signing", Value(s->second));
    print(project, result, reply, false);
    return 0;
}

int package_command_json(std::span<const std::string> args, Value& out, std::string& sentence) {
    std::vector<std::string_view> views(args.begin(), args.end());
    views.emplace_back("--json");
    out = Value();
    sentence.clear();
    Capture capture{&out, &sentence};
    Capture* const outer = t_capture;
    t_capture = &capture;
    const int code = package_command(views);
    t_capture = outer;
    return code;
}

}  // namespace jage::build

JAGE_COMMAND("package", "build", "a project's packages: list them, add one from a feed, a folder or a git source, remove, update to newer versions, resolve the lock, restore the "
             "lock's packages into the store, link a package to a folder on this machine and unlink it, migrate packages rows into dependencies, search the feeds, list what is "
             "outdated, show a package by name; list and remove entries of the package store; pack a package folder into a signed archive, publish archives into a folder feed, "
             "yank a version there, verify an archive, a folder or the project's store entries, show what an archive or folder holds (manual 45)",
             "list [--tree] [--json] | add <name>[@<version> | @<from>..<below>] | <folder> | --git <url> [--rev <rev>] [--subfolder <folder>] [--prefix <prefix>] "
             "[--override <path>]... [--dry-run] [--json | --progress] | remove <name> [--dry-run] [--json | --progress] | update [<name>...] [--to <version>] [--dry-run] [--json | --progress] | "
             "resolve [--dry-run] [--json | --progress] | restore [--offline] [--json | --progress] | migrate [--dry-run] [--json] | search [<text>] [--all-engines] [--timeout <seconds>] [--json] | "
             "outdated [--timeout <seconds>] [--json] | link <name> <folder> [--json] | unlink <name> [--json] | cache list [--json] | cache remove <name>[@<version>] [--json] | "
             "info <name>[@<version>] [--timeout <seconds>] | <archive> | <folder> [--key-file <file>] [--json] | pack <folder> --out <file> [--class <class>] [--json] | "
             "publish <archive>... --feed <folder> [--key-file <file>] [--json] | yank <name>@<version> --feed <folder> (--reason <text> | --undo) [--key-file <file>] [--json] | "
             "verify [<name> | <archive> [--key-file <file>] | <folder>] [--json]; add, update, resolve, restore, migrate, search, outdated and info <name> take "
             "[--from <feed>]... [--token-file <file>] [--pin <sha256>] [--key-file <file>]...; each project command takes [--project <dir>]",
             &jage::build::package_command, None,
             {.values = "rev prefix to timeout class reason pin",
              .paths = "git subfolder override key-file out feed from token-file project",
              .flags = "tree json dry-run progress offline all-engines undo"});
