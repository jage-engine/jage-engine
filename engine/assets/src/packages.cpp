#include "jage/assets/packages.hpp"
#include "jage/core/version.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>

namespace jage::assets {
namespace {
using core::json::Value;
// never destroyed: a session held by a static (the editor's) closes its mounts after every global's destructor ran
std::mutex& mount_mutex = *new std::mutex();
std::map<std::string, std::weak_ptr<PackageMounts>>& mounted_projects = *new std::map<std::string, std::weak_ptr<PackageMounts>>();
std::string field(const Value& v, std::string_view key) {
    const Value* x = v.find(key);
    return x != nullptr && x->type() == core::json::Type::String ? x->as_string() : std::string();
}
// The members of a packages row of project.json and of a package's package.json that read_packages takes.
constexpr std::string_view kDeclarationKeys[] = {"name", "version", "prefix", "path", "overrides"};
constexpr std::string_view kDependencyKeys[] = {"name", "range", "feed", "git", "rev", "subfolder", "path", "prefix", "overrides"};
constexpr std::string_view kDescriptorKeys[] = {"name", "version", "display_name", "description", "author", "licence", "notices", "prefix", "engine", "platforms", "dependencies",
                                                "project", "assemblies", "tests", "assets", "android_java", "native_libraries", "server_native_libraries", "modules", "ios", "cmake_module", "tool_files", "tool_parts", "build_steps"};
// The keys a packages row's package.json is read with: the format's keys this engine does not read are warnings there, as before.
constexpr std::string_view kDescriptorKeysOfBefore[] = {"name", "version", "display_name", "description", "author", "licence", "prefix", "engine", "dependencies", "project", "assets", "android_java"};
// The folder a declaration names: below the project for a path, else the installed one; "" for a path that is not relative to the project.
std::string declared_folder(std::string_view project, const Value& row) {
    if (row.find("path") == nullptr) return platform::join(platform::join(installed_packages_directory(), field(row, "name")), field(row, "version"));
    const std::string path = field(row, "path");
    if (path.empty() || platform::is_absolute(path, platform::PathForm::Windows) || path.find('\\') != std::string::npos || path.find(':') != std::string::npos) return {};
    return platform::normalize(platform::join(project, path));
}
bool segment(std::string_view s, bool version = false) {
    if (s.empty() || s == "." || s == "..") return false;
    if (!version && (s.front() < 'a' || s.front() > 'z')) return false;
    return std::ranges::all_of(s, [version](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || (version && c == '.'); });
}
bool relative(std::string_view s) {
    std::string folded, error;
    return platform::fold_relative(s, folded, error, platform::FolderItself::Refused, platform::PathForm::Windows) && folded == s && s.find('\\') == std::string_view::npos;
}
bool json_file(std::string_view file, Value& out, std::string& error) {
    std::string text;
    core::json::ParseError pe;
    if (!platform::read_text(file, text)) { error = "cannot read " + std::string(file); return false; }
    if (!core::json::parse(text, out, pe) || out.type() != core::json::Type::Object) { error = "invalid JSON object in " + std::string(file); return false; }
    return true;
}
bool raw_inside(std::string_view root, std::string_view rel, std::string& full) {
    const platform::detail::BeneathMountScope beneath(root);
    std::string error;
    return platform::path_inside(root, rel, full, error, platform::FolderItself::Allowed);
}
bool raw_stat(std::string_view file, platform::FileInfo& out, std::string_view root = {}) {
    if (root.empty()) root = file;
    const platform::detail::BeneathMountScope beneath(root);
    if (!platform::stat_beneath(file, root, out)) return false;
    out.link = platform::detail::entry_kind(file) == platform::detail::EntryKind::Link;
    return true;
}
bool raw_list(std::string_view root, std::string_view rel, std::vector<platform::FileInfo>& out, std::string& error) {
    std::string folder;
    if (!raw_inside(root, rel, folder)) { error = "package path leaves its root: " + std::string(rel); return false; }
    if (!platform::list_directory_beneath(folder, root, out)) { error = "cannot list " + folder; return false; }
    for (const auto& info : out) {
        const std::string child = rel.empty() ? info.name : std::string(rel) + "/" + info.name;
        std::string full;
        if (info.directory && info.link) { error = "package directory links are refused: " + child; return false; }
        if (!relative(child) || !raw_inside(root, child, full)) { error = "package path leaves its root or is not portable: " + child; return false; }
    }
    return true;
}
bool raw_files(std::string_view root, const std::string& rel, std::vector<std::pair<std::string, platform::FileInfo>>& out, std::string& error) {
    std::vector<platform::FileInfo> files;
    if (!raw_list(root, rel, files, error)) return false;
    for (const auto& f : files) {
        const std::string child = rel.empty() ? f.name : rel + "/" + f.name;
        if (f.directory) { if (!raw_files(root, child, out, error)) return false; }
        else out.emplace_back(child, f);
    }
    return true;
}
class PackageTree final : public platform::MountedTree {
public:
    explicit PackageTree(const GamePackage& package) : assets_(package.assets), overrides_(package.overrides), game_(package.game_folder) {}
    bool read(std::string_view rel, std::vector<std::uint8_t>& out) const override {
        std::string full;
        if (!source(rel, full)) return false;
        platform::MappedFile file;
        if (!file.open_beneath(full, game_)) return false;
        out.assign(file.bytes().begin(), file.bytes().end());
        return true;
    }
    bool stat(std::string_view rel, platform::FileInfo& out) const override {
        std::string full;
        return source(rel, full) && raw_stat(full, out, game_);
    }
    bool list(std::string_view rel, std::vector<platform::FileInfo>& out) const override {
        std::string error;
        if (!raw_list(assets_, rel, out, error)) return false;
        for (auto& f : out) {
            const std::string child = rel.empty() ? f.name : std::string(rel) + "/" + f.name;
            if (!f.directory && !stat(child, f)) return false;
        }
        return true;
    }
private:
    bool source(std::string_view rel, std::string& full) const {
        std::string game;
        platform::FileInfo info;
        game = platform::join(game_, rel);
        if (platform::detail::entry_kind(game_) != platform::detail::EntryKind::Missing && !raw_inside(game_, rel, game)) return false;
        if (raw_stat(game, info, game_) && !info.directory) {
            if (std::ranges::find(overrides_, rel) == overrides_.end()) return false;
            full = game;
            return true;
        }
        return raw_inside(assets_, rel, full);
    }
    std::string assets_;
    std::vector<std::string> overrides_;
    std::string game_;
};
constexpr std::string_view kGroupStart = "  <ItemGroup Label=\"JagePackages\">";
// what MSBuild reads in an item, a property function or a condition as more than the character: no generated path holds one
constexpr std::string_view kMsBuildSpecial = ";%$@'";
// a file of a package's C# as the props file names it (below the lock's path for a path source, below a linked folder) holds none of them
bool msbuild_nameable(const GamePackage& p, std::string& error) {
    std::vector<std::string> files;
    if (!p.project_file.empty()) files.push_back(p.project_file);
    if (!p.tests.empty()) files.push_back(p.tests);
    files.insert(files.end(), p.assemblies.begin(), p.assemblies.end());
    for (const std::string& rel : files) {
        const std::string named = p.linked.empty() && p.source == "path" ? platform::normalize(platform::join(p.location, rel)) : rel;
        if (const std::size_t at = named.find_first_of(kMsBuildSpecial); at != std::string::npos) {
            error = "package " + p.name + ": " + named + " holds " + named[at] + ", which MSBuild reads as a special character, so no project file can name it: rename it without ; % $ @ and '";
            return false;
        }
    }
    return true;
}
std::string xml(std::string_view text) {
    std::string out;
    for (char c : text) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '"') out += "&quot;";
        else out += c;
    }
    return out;
}
}

std::string installed_packages_directory() {
    std::string configured;
    const std::string base = platform::get_env("JAGE_PACKAGES_DIR", configured) && !configured.empty() ? configured : platform::join(platform::engine_data_directory(), "packages");
    const std::string folder = platform::normalize_as_used(platform::is_absolute(base) ? base : platform::join(platform::current_directory(), base));
    if (platform::confined()) platform::admit_engine_reads(folder);  // package contents, nothing of the user
    const std::string resolved = platform::resolved_path(folder);
    return resolved.empty() ? folder : platform::normalize_as_used(resolved);
}

namespace {
// The checks every source shares: the descriptor's parts, the asset folder outside the game's, the declared overrides.
bool mount_package(std::string_view project, GamePackage& p, const PackageDescriptor& d, const Value* overrides, std::string& error) {
    platform::ResolvedRoot root(p.folder);
    p.licence = d.licence;
    p.display_name = d.display_name;
    p.dependencies = d.dependencies;
    p.parts = d.parts;
    p.project_file = d.project;
    p.assemblies = d.assemblies;
    p.tests = d.tests;
    p.android_java = d.android_java;
    p.tool_files = d.tool_files;
    p.tool_parts = d.tool_parts;
    p.build_steps = d.build_steps;
    p.platforms = d.platforms;
    p.ios_plist = d.ios_plist;
    p.ios_usage = d.ios_usage;
    if (!d.project.empty() && !root.inside(d.project, p.project, error)) return false;
    if (!d.assets.empty() && !root.inside(d.assets, p.assets, error)) return false;
    if (!d.notices.empty() && !root.inside(d.notices, p.notices, error)) return false;
    for (const auto& [from, to] : {std::pair{&d.native_libraries, &p.native_libraries}, std::pair{&d.server_native_libraries, &p.server_native_libraries}, std::pair{&d.modules, &p.modules}})
        for (const auto& [key, files] : *from) {
            std::vector<std::string> full(files.size());
            for (std::size_t i = 0; i < files.size(); ++i)
                if (files[i].starts_with("tool:")) full[i] = files[i];
                else if (!root.inside(files[i], full[i], error)) return false;
            to->emplace_back(key, std::move(full));
        }
    std::string game_assets;
    platform::ResolvedRoot game_root{std::string(project)};
    if (!game_root.inside("assets", game_assets, error)) return false;
    if (!p.assets.empty() && platform::detail::root_contains(p.assets, game_assets)) { error = "package assets must be outside the game's assets folder"; return false; }
    if (overrides != nullptr) {
        if (overrides->type() != core::json::Type::Array) { error = "package overrides must be an array"; return false; }
        for (const Value& value : overrides->as_array()) {
            if (value.type() != core::json::Type::String || !relative(value.as_string())) { error = "package override must be an exact relative asset path"; return false; }
            p.overrides.push_back(value.as_string());
        }
    }
    if (!p.assets.empty() && !raw_files(p.assets, {}, p.files, error)) return false;
    std::map<std::string, std::string> folded;
    for (const auto& [file, info] : p.files) {
        (void)info;
        std::string lower = file;
        std::ranges::transform(lower, lower.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
        if (const auto [at, fresh] = folded.emplace(lower, file); !fresh) { error = "package " + p.name + " has two files equal under case folding: " + at->second + " and " + file; return false; }
    }
    const std::string game = platform::join(game_assets, p.prefix);
    p.game_folder = game;
    platform::FileInfo info;
    if (raw_stat(game, info)) {
        if (!info.directory || info.link) { error = "package prefix must be a plain directory: " + p.prefix; return false; }
        std::vector<std::pair<std::string, platform::FileInfo>> local;
        if (!raw_files(game, {}, local, error)) return false;
        for (const auto& [file, stamp] : local) {
            auto source = std::ranges::find(p.files, file, &std::pair<std::string, platform::FileInfo>::first);
            if (std::ranges::find(p.overrides, file) == p.overrides.end() || source == p.files.end()) {
                error = "undeclared package override: " + p.prefix + "/" + file; return false;
            }
            source->second = stamp;
        }
    }
    return true;
}
// A row's prefix, the descriptor's, or the name; a row prefix that differs from the one the descriptor states is refused.
bool package_prefix(const std::string& row_prefix, const PackageDescriptor& d, std::string& prefix, std::string& error) {
    if (!row_prefix.empty() && !d.prefix.empty() && row_prefix != d.prefix) { error = "package " + d.name + " states the prefix " + d.prefix + ", its row in project.json " + row_prefix; return false; }
    prefix = !row_prefix.empty() ? row_prefix : !d.prefix.empty() ? d.prefix : d.name;
    return true;
}
// A linked folder in place of the lock's content: the package's name, an engine range that takes this engine, every dependency met by the lock as it is.
bool read_linked_package(const PackageLock& lock, const PackageLink& link, GamePackage& p, PackageDescriptor& d, std::string& error) {
    p.folder = platform::normalize_as_used(link.folder);
    p.linked = p.folder;
    if (!platform::is_directory(p.folder)) { error = "the linked folder " + p.folder + " of " + p.name + " does not exist: jage package unlink " + p.name; return false; }
    if (!read_package_descriptor(p.folder, d, error)) return false;
    if (d.name != p.name) { error = "the linked folder " + p.folder + " holds the package " + d.name + ", not " + p.name + ": jage package unlink " + p.name; return false; }
    if (const std::size_t at = p.folder.find_first_of(std::string(kMsBuildSpecial) + "\\"); at != std::string::npos && (!d.project.empty() || !d.tests.empty() || !d.assemblies.empty())) {
        error = "the linked folder " + p.folder + " of " + p.name + " holds " + p.folder[at] + ", which MSBuild reads as a special character: link a folder without ; % $ @ ' and a backslash";
        return false;
    }
    const PackageEngine engine = running_package_engine();
    if (d.has_engine && !version_in_range(engine.version, d.engine)) {
        error = "the linked folder of " + p.name + " is for engine " + range_text(d.engine) + ", this engine is " + engine.version + ": jage package unlink " + p.name;
        return false;
    }
    for (const PackageRequirement& r : d.dependencies)
        if (const LockedPackage* held = locked_package(lock, r.name); held == nullptr || !version_in_range(held->version, r.range)) {
            error = "the linked folder of " + p.name + " needs " + r.name + " " + range_text(r.range) + ", which the lock does not hold: add it to the project or unlink";
            return false;
        }
    p.version = d.version;
    return true;
}
}

bool read_packages(std::string_view project, const Value& declarations, std::vector<GamePackage>& packages, std::string& error) {
    packages.clear();
    if (declarations.is_null()) return true;
    if (declarations.type() != core::json::Type::Array) { error = "project packages must be an array"; return false; }
    std::set<std::string> prefixes, names;
    for (const Value& row : declarations.as_array()) {
        GamePackage p;
        p.name = field(row, "name");
        const std::string row_version = field(row, "version"), row_prefix = field(row, "prefix");
        if (!segment(p.name) || !relative(p.name)) { error = "a packages row needs a name: a lower-case letter first, then lower-case letters, digits, hyphens or underscores"; return false; }
        if (!segment(row_version, true) || !relative(row_version)) { error = "package " + p.name + ": the row's version must be lower-case letters, digits, periods, hyphens or underscores"; return false; }
        if (!row_prefix.empty() && (!segment(row_prefix) || !relative(row_prefix))) { error = "package " + p.name + ": the row's prefix must be one path segment of lower-case letters, digits, hyphens or underscores"; return false; }
        std::string wanted;
        if (!parse_package_version(row_version, wanted, true)) wanted = row_version;
        const std::string path = field(row, "path");
        p.folder = declared_folder(project, row);
        if (p.folder.empty()) { error = "package path must be relative to the project"; return false; }
        PackageDescriptor d;
        if (!read_package_descriptor(p.folder, d, error, DescriptorRead::RowOfBefore)) return false;
        if (d.name != p.name || d.version != wanted) { error = "package name/version differs from project declaration: " + p.name; return false; }
        if (!package_prefix(row_prefix, d, p.prefix, error)) return false;
        if (!prefixes.insert(p.prefix).second || !names.insert(p.name).second) { error = "duplicate package name or prefix: " + p.name; return false; }
        p.version = d.version;
        if (!d.project.empty()) p.reference = path.empty() ? "$(JagePackagesDir)" + p.name + "/" + row_version + "/" + d.project : platform::normalize(platform::join(path, d.project));
        if (!mount_package(project, p, d, row.find("overrides"), error)) return false;
        packages.push_back(std::move(p));
    }
    return true;
}
bool read_package_links(std::string_view project, std::vector<PackageLink>& links, std::string& error) {
    links.clear();
    const std::string file = platform::join(project, kPackageLinksFile);
    if (!platform::exists(file)) return true;
    Value doc;
    const std::string bad = file + " does not read as the project's package links: delete it to drop every link";
    if (!json_file(file, doc, error)) { error = bad; return false; }
    const Value* rows = doc.find("links");
    if (std::string newer; field(doc, "format") == "jage-package-links" && core::newer_format(doc, "jage-package-links", newer)) { error = file + ": " + newer; return false; }
    if (field(doc, "format") != "jage-package-links" || doc.find("version") == nullptr || doc.find("version")->type() != core::json::Type::Int || doc.find("version")->as_int() != 1 ||
        rows == nullptr || rows->type() != core::json::Type::Array) { error = bad; return false; }
    for (const Value& row : rows->as_array()) {
        PackageLink l{field(row, "name"), field(row, "folder")};
        if (!plain_package_text(l.name) || l.folder.empty() || !platform::is_absolute(l.folder) || (!links.empty() && links.back().name >= l.name)) { error = bad; return false; }
        links.push_back(std::move(l));
    }
    return true;
}
bool write_package_links(std::string_view project, const std::vector<PackageLink>& links, std::string& error) {
    const std::string file = platform::join(project, kPackageLinksFile);
    if (links.empty()) {
        if (platform::exists(file) && !platform::remove_file(file)) { error = "cannot remove " + file; return false; }
        return true;
    }
    std::vector<PackageLink> sorted = links;
    std::ranges::sort(sorted, {}, &PackageLink::name);
    core::json::Array rows;
    for (const PackageLink& l : sorted) rows.emplace_back(core::json::Object{{"name", Value(l.name)}, {"folder", Value(l.folder)}});
    const Value doc(core::json::Object{{"format", Value("jage-package-links")}, {"version", Value(std::int64_t{1})}, {"links", Value(std::move(rows))}});
    if (!platform::create_directories(std::string(platform::parent_path(file))) || !platform::write_text(file, core::json::write(doc))) { error = "cannot write " + file + ": " + platform::write_failure(file); return false; }
    return true;
}
std::vector<std::string> package_link_lines(std::string_view project) {
    std::vector<std::string> lines;
    std::vector<GamePackage> packages;
    std::string error;
    ProjectPackages declared;
    if (!read_project_packages(project, declared, error) || !declared.has_lock || !read_packages(project, packages, error)) return lines;
    for (const GamePackage& p : packages)
        if (!p.linked.empty())
            lines.push_back("package " + p.name + " is linked: " + p.version + " from " + p.linked + " in place of the lock's " + locked_package(declared.lock, p.name)->version +
                            " (jage package unlink " + p.name + ")");
    return lines;
}
bool read_locked_packages(std::string_view project, const Value& dependencies, const PackageLock& lock, std::vector<GamePackage>& packages, std::string& error) {
    std::vector<PackageLink> links;
    if (!read_package_links(project, links, error)) return false;
    return read_locked_packages(project, dependencies, lock, links, packages, error);
}
bool read_locked_packages(std::string_view project, const Value& dependencies, const PackageLock& lock, std::span<const PackageLink> links, std::vector<GamePackage>& packages,
                          std::string& error, std::vector<PackageTools>* tools) {
    packages.clear();
    const auto note_tools = [tools](const std::string& name, const std::string& version, const std::vector<PackageToolFile>& files) {
        if (tools == nullptr || files.empty()) return;
        const bool held = std::ranges::any_of(core::modules(), [&](const core::ModuleIdentity& m) { return m.name == name; });
        tools->push_back({name, version, held, files});
    };
    for (const PackageLink& link : links)
        if (locked_package(lock, link.name) == nullptr) { error = "package " + link.name + " is linked, and packages.lock.json does not hold it: jage package unlink " + link.name; return false; }
    std::set<std::string> prefixes;
    for (const std::string& name : lock.order) {
        const LockedPackage* l = locked_package(lock, name);
        if (l == nullptr) { error = "packages.lock.json orders " + name + ", which it does not hold"; return false; }
        const Value* row = nullptr;
        for (const Value& r : dependencies.as_array()) if (field(r, "name") == name) row = &r;
        GamePackage p;
        p.name = l->name;
        p.version = l->version;
        p.source = l->source;
        p.direct = row != nullptr;
        if (const auto link = std::ranges::find(links, name, &PackageLink::name); link != links.end()) {
            PackageDescriptor d;
            if (!read_linked_package(lock, *link, p, d, error)) return false;
            if (!package_prefix(row != nullptr ? field(*row, "prefix") : std::string(), d, p.prefix, error)) return false;
            if (!prefixes.insert(p.prefix).second) { error = "packages " + name + " and another one share the prefix " + p.prefix; return false; }
            if (!d.project.empty()) p.reference = platform::join(p.folder, d.project);
            if (!mount_package(project, p, d, row != nullptr ? row->find("overrides") : nullptr, error) || !msbuild_nameable(p, error)) return false;
            note_tools(p.name, p.version, p.tool_files);
            packages.push_back(std::move(p));
            continue;
        }
        p.folder = locked_package_folder(project, *l);
        p.module_commit = l->source == "git" ? l->commit.substr(0, 12) : std::string();
        if (l->source == "path") p.location = l->path;
        if (p.folder.empty()) { error = "package " + name + ": path must be relative to the project"; return false; }
        if (!platform::is_directory(p.folder)) {
            if (!l->tool_files.empty()) { note_tools(l->name, l->version, l->tool_files); continue; }
            error = l->source == "path" ? "package " + name + ": its folder " + l->path + " does not exist"
                                        : "package " + name + " " + l->version + " is not in the package store " + package_store_directory() + ": run jage package restore";
            return false;
        }
        PackageDescriptor d;
        if (!read_package_descriptor(p.folder, d, error, l->source == "feed" ? DescriptorRead::StoreEntry : DescriptorRead::Source)) return false;
        if (d.name != l->name || d.version != l->version) { error = "package " + name + ": its folder holds " + d.name + " " + d.version + ", the lock " + l->version + ": run jage package resolve"; return false; }
        if (!package_prefix(row != nullptr ? field(*row, "prefix") : std::string(), d, p.prefix, error)) return false;
        if (!prefixes.insert(p.prefix).second) { error = "packages " + name + " and another one share the prefix " + p.prefix; return false; }
        if (!d.project.empty()) p.reference = l->source == "path" ? platform::normalize(platform::join(l->path, d.project)) : platform::join(p.folder, d.project);
        if (!mount_package(project, p, d, row != nullptr ? row->find("overrides") : nullptr, error) || !msbuild_nameable(p, error)) return false;
        if (const Value* grants = row != nullptr ? row->find("ios_plist_grants") : nullptr; grants != nullptr && grants->type() == core::json::Type::Array)
            for (const Value& g : grants->as_array()) p.ios_plist_grants.push_back(g.as_string());
        note_tools(p.name, p.version, p.tool_files);
        packages.push_back(std::move(p));
    }
    CodeNames names;
    for (const auto& [folder, part] : {std::pair<std::string_view, std::string_view>{"source", "project"}, std::pair<std::string_view, std::string_view>{"tests", "tests project"}}) {
        std::vector<platform::FileInfo> entries;
        std::vector<std::string> found;
        if (platform::list_directory(platform::join(project, folder), entries))
            for (const platform::FileInfo& e : entries)
                if (!e.directory && e.name.ends_with(".csproj")) found.push_back(platform::join(platform::join(project, folder), e.name));
        if (found.size() == 1 && !names.project(found[0], {}, part, error)) return false;
    }
    for (const GamePackage& p : packages) {
        if (!p.project.empty() && !names.project(p.project, p.name, "project", error)) return false;
        if (!p.tests.empty() && !names.project(platform::join(p.folder, p.tests), p.name, "tests project", error)) return false;
        for (const std::string& a : p.assemblies)
            if (!names.assembly(platform::file_name(a), p.name, "assemblies", error)) return false;
    }
    return true;
}
bool read_packages(std::string_view project, std::vector<GamePackage>& packages, std::string& error, std::vector<PackageTools>* tools) {
    packages.clear();
    if (tools != nullptr) tools->clear();
    ProjectPackages declared;
    if (!read_project_packages(project, declared, error)) return false;
    if (declared.mode == ProjectPackages::Mode::None) return true;
    if (declared.mode == ProjectPackages::Mode::Legacy) return read_packages(project, declared.rows, packages, error);
    if (!declared.lock_error.empty()) { error = declared.lock_error + ": run jage package resolve"; return false; }
    if (!declared.has_lock) {
        if (declared.rows.as_array().empty()) return true;
        error = "project.json names dependencies and the project has no packages.lock.json: run jage package resolve";
        return false;
    }
    std::string reason;
    if (!package_lock_current(project, declared.rows, declared.lock, running_package_engine(), reason)) { error = "packages.lock.json is stale: " + reason + ": run jage package resolve"; return false; }
    std::vector<PackageLink> links;
    return read_package_links(project, links, error) && read_locked_packages(project, declared.rows, declared.lock, links, packages, error, tools);
}
ToolFile tool_file_of(std::span<const PackageTools> tools, std::string_view path) noexcept {
    const auto ends = [path](std::string_view ending) {
        return path.size() > ending.size() && path[path.size() - ending.size() - 1] != '/' &&
               std::ranges::equal(path.substr(path.size() - ending.size()), ending, [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a + 32 : a) == b; });
    };
    ToolFile out;
    for (const PackageTools& t : tools)
        for (const PackageToolFile& f : t.files)
            if ((out.kind == nullptr || f.ending.size() > out.kind->ending.size()) && ends(f.ending)) out = {&t, &f};
    return out;
}
std::vector<EngineModule> running_engine_modules() {
    std::vector<EngineModule> out;
    for (const core::ModuleIdentity& m : core::modules()) out.push_back({std::string(m.name), std::string(m.version), std::string(m.commit)});
    return out;
}
bool packages_have_modules(std::span<const GamePackage> packages, std::span<const EngineModule> held, std::string_view holder, std::string& error) {
    for (const GamePackage& p : packages) {
        if (std::ranges::find(p.parts, "cmake_module") == p.parts.end() || !p.tool_files.empty()) continue;
        const auto it = std::ranges::find(held, p.name, &EngineModule::name);
        std::string version;
        const bool same_version = it != held.end() && parse_package_version(it->version, version, true) && version == p.version;
        if (same_version && (p.module_commit.empty() || it->commit == p.module_commit)) continue;
        if (same_version) {
            error = "package " + p.name + " " + p.version + " brings an engine module of commit " + p.module_commit + ", and " + std::string(holder) + " has it of commit " + it->commit +
                    ": use an engine built from this project's packages (manual 45)";
            return false;
        }
        error = "package " + p.name + " " + p.version + " brings an engine module, and " + std::string(holder) + (it == held.end() ? std::string(" has none of that name") : " has it in version " + it->version) +
                ": use an engine built with module " + p.name + " " + p.version + " (manual 45)";
        return false;
    }
    return true;
}
bool project_has_modules(std::string_view project, std::string& error) {
    if (std::string twice = core::module_conflict(); !twice.empty()) { error = std::move(twice); return false; }
    ProjectPackages declared;
    std::string unread;
    if (!read_project_packages(project, declared, unread) || !declared.has_lock) return true;
    std::vector<GamePackage> packages;
    return !read_packages(project, packages, unread) || packages_have_modules(packages, running_engine_modules(), "this engine " + std::string(core::version_string()), error);
}
std::vector<std::string> package_unknown_keys(std::string_view project) {
    std::vector<std::string> texts;
    Value doc;
    std::string error;
    const std::string file = platform::join(project, "project.json");
    if (!platform::exists(file) || !json_file(file, doc, error)) return texts;
    const bool legacy = doc.find("packages") != nullptr;
    const Value* rows = legacy ? doc.find("packages") : doc.find("dependencies");
    if (rows == nullptr || rows->type() != core::json::Type::Array) return texts;
    if (legacy) texts.push_back("project.json declares packages rows, which this engine reads as before: jage package migrate moves them into dependencies with a lock (manual 45, \"Projects of before\")");
    const auto descriptor_keys = [&](const std::string& folder, const std::string& name) {
        std::string descriptor, why;
        Value meta;
        std::vector<core::UnknownKey> found;
        if (folder.empty() || !platform::ResolvedRoot(folder).inside("package.json", descriptor, why) || !json_file(descriptor, meta, why)) return;
        core::unknown_object_members(meta, "", legacy ? std::span<const std::string_view>(kDescriptorKeysOfBefore) : std::span<const std::string_view>(kDescriptorKeys), found);
        for (const core::UnknownKey& k : found) texts.push_back(core::unknown_key_text("package.json of package \"" + name + "\"", k));
    };
    std::size_t at = 0;
    for (const Value& row : rows->as_array()) {
        std::vector<core::UnknownKey> found;
        core::unknown_object_members(row, std::string(legacy ? "packages[" : "dependencies[") + std::to_string(at++) + "]", legacy ? std::span<const std::string_view>(kDeclarationKeys) : std::span<const std::string_view>(kDependencyKeys), found);
        for (const core::UnknownKey& k : found) texts.push_back(core::unknown_key_text("project.json", k));
        if (legacy) descriptor_keys(declared_folder(project, row), field(row, "name"));
    }
    ProjectPackages declared;
    if (!legacy && read_project_packages(project, declared, error) && declared.has_lock)
        for (const LockedPackage& l : declared.lock.packages) descriptor_keys(locked_package_folder(project, l), l.name);
    return texts;
}
const GamePackage* package_for(std::span<const GamePackage> packages, std::string_view path) {
    for (const GamePackage& p : packages) if (path.starts_with(p.prefix + "/")) return &p;
    return nullptr;
}
std::shared_ptr<PackageMounts> PackageMounts::open(std::string_view project) {
    const std::lock_guard lock(mount_mutex);
    const std::string key = platform::normalize(project);
    auto& weak = mounted_projects[key];
    if (auto existing = weak.lock()) return existing;
    auto out = std::shared_ptr<PackageMounts>(new PackageMounts(key));
    weak = out;
    return out;
}
PackageMounts::~PackageMounts() {
    const std::lock_guard lock(mount_mutex);
    const auto it = mounted_projects.find(project_);
    if (it != mounted_projects.end() && !it->second.expired()) return;
    for (const auto& root : roots_) platform::unmount(root);
    mounted_projects.erase(project_);
}
bool PackageMounts::refresh(std::vector<GamePackage>& packages, std::string& error, std::vector<PackageTools>* tools) {
    const std::lock_guard refresh_lock(refresh_mutex_);
    if (!read_packages(project_, packages, error, tools)) return false;
    const std::lock_guard lock(mount_mutex);
    std::vector<std::string> roots;
    for (const GamePackage& p : packages) {
        if (p.assets.empty()) continue;
        const std::string at = platform::join(platform::join(project_, "assets"), p.prefix);
        platform::mount(at, std::make_shared<PackageTree>(p));
        roots.push_back(at);
    }
    for (const auto& old : roots_) if (std::ranges::find(roots, old) == roots.end()) platform::unmount(old);
    roots_ = std::move(roots);
    return true;
}
bool remove_package_references(std::string_view csproj, bool& changed, std::string& error) {
    changed = false;
    std::string text;
    if (!platform::read_text(csproj, text)) {
        if (platform::confinement_admits_read(csproj, error)) error = "cannot read " + std::string(csproj);
        return false;
    }
    const auto begin = text.find(kGroupStart);
    if (begin == std::string::npos) return true;
    const auto end = text.find("</ItemGroup>", begin);
    if (end == std::string::npos) { error = "unclosed JagePackages item group"; return false; }
    const auto after = end + std::string_view("</ItemGroup>").size();
    text.erase(begin, after - begin + (after < text.size() && text[after] == '\n' ? 1 : 0));
    if (!platform::confinement_admits_write(csproj, error)) return false;
    if (!platform::write_text(csproj, text)) { error = "cannot write package references: " + std::string(csproj) + ": " + platform::write_failure(csproj); return false; }
    changed = true;
    return true;
}
namespace {
std::string folded_name(std::string_view name) {
    std::string out(name);
    std::ranges::transform(out, out.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    return out;
}
std::string code_owner(const std::pair<std::string, std::string>& o) {
    if (o.first.empty()) return "the game's " + o.second;
    return "package " + o.first + (o.second == "assemblies" ? std::string() : "'s " + o.second);
}
}  // namespace
std::string project_output_file(std::string_view csproj) {
    std::string text;
    if (platform::read_text(csproj, text)) {
        const std::size_t open = text.find("<AssemblyName>");
        const std::size_t close = open == std::string::npos ? open : text.find("</AssemblyName>", open);
        if (close != std::string::npos) return text.substr(open + 14, close - open - 14) + ".dll";
    }
    const std::string_view name = platform::file_name(csproj);
    return std::string(name.substr(0, name.size() - std::string_view(".csproj").size())) + ".dll";
}
bool CodeNames::assembly(std::string_view file, std::string_view package, std::string_view part, std::string& error) {
    const std::pair<std::string, std::string> owner{std::string(package), std::string(part)};
    const std::string key = folded_name(file);
    if (key == "jage.runtime.dll" || key == "jage.testing.dll" || key == "jage.analyzers.dll") {
        error = code_owner(owner) + " brings the assembly " + std::string(file) + ", which is the engine's";
        return false;
    }
    const auto [at, fresh] = assemblies_.emplace(key, owner);
    if (fresh) return true;
    if (at->second == owner && part == "assemblies") error = "package " + std::string(package) + ": assemblies names two files called " + std::string(file);
    else if (at->second.second == "assemblies" && part == "assemblies" && !package.empty() && at->second.first != package)
        error = "packages " + at->second.first + " and " + std::string(package) + " both bring the assembly " + std::string(file);
    else error = code_owner(at->second) + " and " + code_owner(owner) + " both bring the assembly " + std::string(file);
    return false;
}
bool CodeNames::project(std::string_view csproj, std::string_view package, std::string_view part, std::string& error) {
    const std::pair<std::string, std::string> owner{std::string(package), std::string(part)};
    const std::string file(platform::file_name(csproj));
    if (const auto [at, fresh] = projects_.emplace(folded_name(file), owner); !fresh) {
        error = code_owner(at->second) + " and " + code_owner(owner) + " both have a project file named " + file + ", and MSBuild would build both into one folder";
        return false;
    }
    return assembly(project_output_file(csproj), package, part, error);
}

bool write_package_props(std::string_view project, std::string& error) {
    ProjectPackages declared;
    std::vector<GamePackage> packages;
    if (!read_project_packages(project, declared, error)) return false;
    const std::string folder = platform::join(project, "cache/code"), file = platform::join(folder, "Jage.Packages.props");
    if (declared.mode != ProjectPackages::Mode::Dependencies && !platform::exists(file)) return true;
    if (declared.mode == ProjectPackages::Mode::Dependencies && !read_packages(project, packages, error)) return false;
    const std::string store = package_store_directory() + "/";
    bool stored = false;
    // a file of a package as the props file names it: relative to the file for a path source, below JagePackageStore for a store entry
    const auto spelled = [&](const GamePackage& p, const std::string& rel, std::string& out) {
        if (!p.linked.empty()) out = platform::normalize(platform::join(p.linked, rel));
        else if (p.source == "path") out = "$(MSBuildThisFileDirectory)../../" + platform::normalize(platform::join(p.location, rel));
        else {
            const std::string full = platform::join(p.folder, rel);
            if (!full.starts_with(store)) { error = "package " + p.name + " lies outside the package store " + store; return false; }
            out = "$(JagePackageStore)/" + full.substr(store.size());
            stored = true;
        }
        return true;
    };
    std::map<std::string, const GamePackage*> by_name;
    for (const GamePackage& p : packages) by_name.emplace(p.name, &p);
    const auto project_reference = [&](const GamePackage& p, std::string& items) {
        std::string path;
        if (p.project_file.empty()) return true;
        if (!spelled(p, p.project_file, path)) return false;
        items += "    <ProjectReference Include=\"" + xml(path) + "\" />\n";
        return true;
    };
    const auto references = [&](const GamePackage& p, std::string& items) {
        for (const std::string& a : p.assemblies) {
            std::string path;
            if (!spelled(p, a, path)) return false;
            std::string_view name = platform::file_name(a);
            name.remove_suffix(std::string_view(".dll").size());
            items += "    <Reference Include=\"" + xml(name) + "\"><HintPath>" + xml(path) + "</HintPath></Reference>\n";
        }
        return true;
    };
    std::string game_items, game_assemblies, properties, groups;
    std::string names = ";";  // the assemblies the closure brings: a project's own condition reads them without a build target
    const auto stem = [](std::string_view path) { const std::string_view n = platform::file_name(path); return std::string(n.substr(0, n.rfind('.'))); };
    for (const GamePackage& p : packages) {
        if (!project_reference(p, game_items) || !references(p, game_assemblies)) return false;
        if (!p.project_file.empty()) names += stem(p.project_file) + ";";
        for (const std::string& a : p.assemblies) names += stem(a) + ";";
    }
    std::size_t number = 0;
    for (const GamePackage& p : packages) {
        if (p.project_file.empty() && p.tests.empty()) continue;
        std::set<std::string> below;
        std::vector<std::string> pending;
        for (const PackageRequirement& r : p.dependencies) pending.push_back(r.name);
        while (!pending.empty()) {
            const std::string name = pending.back();
            pending.pop_back();
            const auto it = by_name.find(name);
            if (it == by_name.end() || !below.insert(name).second) continue;
            for (const PackageRequirement& r : it->second->dependencies) pending.push_back(r.name);
        }
        std::string items;
        for (const GamePackage& d : packages)
            if (below.contains(d.name) && !project_reference(d, items)) return false;
        if (!references(p, items)) return false;
        for (const GamePackage& d : packages)
            if (below.contains(d.name) && !references(d, items)) return false;
        if (items.empty()) continue;
        ++number;
        std::string condition;
        for (const auto& [kind, rel] : {std::pair<std::string_view, std::string>{"Project", p.project_file},
                                        std::pair<std::string_view, std::string>{"Tests", p.tests}}) {
            if (rel.empty()) continue;
            std::string path;
            if (!spelled(p, rel, path)) return false;
            const std::string property = "_JagePackage" + std::string(kind) + std::to_string(number);
            properties += "    <" + property + ">$([System.IO.Path]::GetFullPath('" + xml(path) + "'))</" + property + ">\n";
            condition += (condition.empty() ? "" : " or ") + std::string("'$(MSBuildProjectFullPath)' == '$(") + property + ")'";
        }
        groups += "  <ItemGroup Condition=\"" + xml(condition) + "\">\n" + items + "  </ItemGroup>\n";
    }
    std::string text = "<Project>\n  <!-- jage writes this file from packages.lock.json for Jage.Game.targets: the references of the game's projects and of each package's projects (manual 45). -->\n";
    if (!game_items.empty() || !game_assemblies.empty() || !groups.empty()) {
        // the game's own projects: each below its folder except the tests project and the projects of a package that lies there too
        const auto below = [](std::string_view path) { return "$(_JagePackagesHere.StartsWith($([System.IO.Path]::GetFullPath('" + xml(path) + "/')), StringComparison.OrdinalIgnoreCase))"; };
        std::string own = "    <_JagePackagesHere>$(MSBuildProjectDirectory)$([System.IO.Path]::DirectorySeparatorChar)</_JagePackagesHere>\n"
                          "    <_JagePackagesGame Condition=\"" + below("$(MSBuildThisFileDirectory)../..") + " and '$(MSBuildProjectDirectory)' != '$(_JagePackagesTests)'\">true</_JagePackagesGame>\n";
        const std::string root = platform::resolved_path(project) + "/";
        for (const GamePackage& p : packages) {
            const std::string at = platform::normalize(p.location);
            const bool inside = p.source == "path" && p.linked.empty() ? at != "." && at != ".." && !at.starts_with("../") : platform::resolved_path(p.folder).starts_with(root);
            if (!inside || (p.project_file.empty() && p.tests.empty())) continue;
            std::string path;
            if (!spelled(p, "", path)) return false;
            own += "    <_JagePackagesGame Condition=\"" + below(path) + "\">false</_JagePackagesGame>\n";
        }
        text += "  <PropertyGroup>\n    <_JagePackagesTests>$([System.IO.Path]::GetFullPath('$(MSBuildThisFileDirectory)../../tests'))</_JagePackagesTests>\n"
                "    <JagePackageAssemblies>" + xml(names) + "</JagePackageAssemblies>\n" +
                (stored ? "    <JagePackageStore Condition=\"'$(JagePackageStore)' == ''\">" + xml(package_store_directory()) + "</JagePackageStore>\n" : std::string()) + own + properties + "  </PropertyGroup>\n";
        if (!game_items.empty()) text += "  <ItemGroup Condition=\"'$(_JagePackagesGame)' == 'true'\">\n" + game_items + "  </ItemGroup>\n";
        if (!game_assemblies.empty())
            text += "  <ItemGroup Condition=\"'$(_JagePackagesGame)' == 'true' or '$(MSBuildProjectDirectory)' == '$(_JagePackagesTests)'\">\n" + game_assemblies + "  </ItemGroup>\n";
        text += groups;
    }
    text += "</Project>\n";
    std::string before;
    if (platform::read_text(file, before) && before == text) return true;
    if (!platform::create_directories(folder) || !platform::write_text(file, text)) { error = "cannot write " + file + ": " + platform::write_failure(file); return false; }
    return true;
}
bool write_package_references(std::string_view project, std::string_view csproj, std::string& error) {
    ProjectPackages declared;
    if (!read_project_packages(project, declared, error)) return false;
    if (declared.mode == ProjectPackages::Mode::Dependencies) {
        bool changed = false;
        return remove_package_references(csproj, changed, error) && write_package_props(project, error);
    }
    if (!write_package_props(project, error)) return false;
    std::vector<GamePackage> packages;
    if (!read_packages(project, packages, error)) return false;
    std::erase_if(packages, [](const GamePackage& p) { return p.reference.empty(); });
    std::string text;
    if (!platform::read_text(csproj, text)) {
        if (platform::confinement_admits_read(csproj, error)) error = "cannot read " + std::string(csproj);
        return false;
    }
    constexpr std::string_view start = kGroupStart;
    const auto begin = text.find(start);
    if (packages.empty() && begin == std::string::npos) return true;
    if (begin != std::string::npos) {
        const auto end = text.find("</ItemGroup>", begin);
        if (end == std::string::npos) { error = "unclosed JagePackages item group"; return false; }
        const auto after = end + std::string_view("</ItemGroup>").size();
        text.erase(begin, after - begin + (after < text.size() && text[after] == '\n' ? 1 : 0));
    }
    std::string group;
    if (!packages.empty()) {
        group = std::string(start) + "\n";
        const std::string base = platform::normalize(platform::parent_path(csproj));
        const std::string root = platform::normalize(project);
        if (!base.starts_with(root + "/")) { error = "C# project must be below the game folder"; return false; }
        const std::string below = base.substr(root.size() + 1);
        std::string up = "../";
        for (char c : below) if (c == '/') up += "../";
        for (const GamePackage& p : packages) {
            const std::string path = p.reference.starts_with("$(") ? p.reference : platform::normalize(up + p.reference);
            group += "    <ProjectReference Include=\"" + xml(path) + "\" />\n";
        }
        group += "  </ItemGroup>\n";
    }
    const auto end = text.rfind("</Project>");
    if (end == std::string::npos) { error = "C# project needs a closing Project element"; return false; }
    text.insert(end, group);
    std::string before;
    if (platform::read_text(csproj, before) && before == text) return true;
    if (!platform::confinement_admits_write(csproj, error)) return false;
    if (!platform::write_text(csproj, text)) { error = "cannot write package references: " + std::string(csproj) + ": " + platform::write_failure(csproj); return false; }
    return true;
}
}
