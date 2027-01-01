#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
inline constexpr std::size_t kMaxPackageNameLength = 48;
inline constexpr std::size_t kMaxPackagePathLength = 120;  // every path a descriptor names and every file a package holds
// A lower-case letter, then lower-case letters, digits, hyphens and underscores, at most `max` characters: a package, prefix or platform name.
[[nodiscard]] constexpr bool plain_package_text(std::string_view s, std::size_t max = kMaxPackageNameLength) noexcept {
    if (s.empty() || s.size() > max || s.front() < 'a' || s.front() > 'z') return false;
    for (const char c : s) if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    return true;
}
// A file name ending in .dll in any case, with a name before it: an entry of a descriptor's assemblies.
[[nodiscard]] constexpr bool assembly_file(std::string_view s) noexcept {
    if (s.size() < 5 || s[s.size() - 4] != '.' || s[s.size() - 5] == '/') return false;
    const std::string_view ext = s.substr(s.size() - 3);
    return (ext[0] | 0x20) == 'd' && (ext[1] | 0x20) == 'l' && (ext[2] | 0x20) == 'l';
}
// Why a native library or module path is no name every file system holds as one file, or empty: ASCII letters, digits, '.', '_' and '-', parts joined by '/'.
[[nodiscard]] std::string native_path_rule(std::string_view path);
// Lower-case hex of exactly `n` digits.
[[nodiscard]] constexpr bool lower_hex(std::string_view s, std::size_t n) noexcept {
    if (s.size() != n) return false;
    for (const char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}
// What the C# build leaves unseen in a folder: bin/ and obj/ beside a project file, dot files and folders but the analyser configurations;
// a package archive leaves out the same, so a path source and a feed source of one package compile alike.
[[nodiscard]] constexpr bool csharp_build_leaves_out(std::string_view name, bool directory, bool project_folder) noexcept {
    if (project_folder && directory && (name == "bin" || name == "obj")) return true;
    return name.starts_with(".") && name != ".editorconfig" && name != ".globalconfig";
}

// A range of versions, from <= version < below (manual 45, "Versions and ranges").
struct PackageRange {
    std::string from, below;
};
struct PackageRequirement {
    std::string name;
    PackageRange range;
};
// SemVer with a lower-case prerelease, no build part and no leading zero; with `two_numbers` a version of two numbers reads as its .0 (a path or git source).
[[nodiscard]] bool parse_package_version(std::string_view text, std::string& normalized, bool two_numbers = false);
[[nodiscard]] int compare_package_versions(std::string_view a, std::string_view b);
[[nodiscard]] bool version_in_range(std::string_view version, const PackageRange& range);
[[nodiscard]] std::string range_text(const PackageRange& range);

// A kind of file a package's tools work on: its ending from the first dot, in lower case, and its name for people (manual 45, "Files of a tool").
struct PackageToolFile {
    std::string ending, name;
    bool operator==(const PackageToolFile&) const = default;
};
// Says which endings the engine reads itself, which no package may name; the importers set it, a program without them reads what others checked.
void set_ending_check(bool (*engine_reads)(std::string_view ending)) noexcept;
// A package folder's package.json, every key validated (manual 45, "The descriptor").
struct PackageDescriptor {
    std::string name, version, display_name, description, author, licence, prefix, project, assets;
    bool has_engine = false;
    PackageRange engine;
    std::vector<PackageRequirement> dependencies;  // sorted by name
    std::vector<std::string> parts;                // the content keys it has
    std::vector<std::string> assemblies;           // built IL assemblies, relative to the package folder
    std::string tests;                             // the package's C# test project, relative to the package folder
    std::vector<PackageToolFile> tool_files;       // sorted by ending; not empty: the package is needed for its tools alone
    std::string notices, cmake_module;             // a notices file and a folder with jage_module.cmake, relative to the package folder
    std::vector<std::string> platforms;            // sorted; empty: every platform
    // per native key in the descriptor's order, files relative to the package folder; a module's {abi} replaced by this engine's layout
    std::vector<std::pair<std::string, std::vector<std::string>>> native_libraries, server_native_libraries, modules;
    core::json::Value tool_parts, build_steps;
    core::json::Value ios_plist;                                  // the object of ios.plist's file; null without one
    std::vector<std::pair<std::string, std::string>> ios_usage;  // ios.usage: use and text, in the descriptor's order
    core::json::Value android_java;
};
// Source: a path or git folder. StoreEntry: a feed's store entry, with jage-export.json and jage-export.sig at its root. Pack: what pack, verify and info read.
// RowOfBefore: a packages row's folder, read with the rules of before and its unread keys left to a warning; Pack leaves those keys to the archive's checks.
enum class DescriptorRead : std::uint8_t { Source, StoreEntry, RowOfBefore, Pack };
[[nodiscard]] bool read_package_descriptor(std::string_view folder, PackageDescriptor& out, std::string& error, DescriptorRead how = DescriptorRead::Source);

// One package of packages.lock.json; members a source does not have stay empty.
struct LockedPackage {
    std::string name, version, source, cls, location, file, sha256, tree, prefix, cmake_module, git, rev, subfolder, commit, path;
    std::int64_t size = 0;
    bool has_engine = false;
    PackageRange engine;
    std::vector<std::string> abi_layouts;
    std::vector<PackageToolFile> tool_files;       // the descriptor's, so a package that is not installed still names its files
    std::vector<PackageRequirement> dependencies;  // sorted by name
};
struct PackageLock {
    std::string roots;
    std::vector<std::string> order;       // the closure order: dependencies before their dependents, ties by name
    std::vector<LockedPackage> packages;  // sorted by name
};
inline constexpr std::string_view kPackageLockFile = "packages.lock.json";
// `other_version` is set for a lock of another format version, which no reader may take for an unreadable one.
[[nodiscard]] bool parse_package_lock(std::string_view text, PackageLock& out, std::string& error, bool* other_version = nullptr);
[[nodiscard]] std::string write_package_lock(const PackageLock& lock);
[[nodiscard]] const LockedPackage* locked_package(const PackageLock& lock, std::string_view name);
// The SHA-256 of the canonical text of what the resolver reads of the dependencies rows (manual 45, "The lock").
[[nodiscard]] std::string package_roots_hash(const core::json::Value& dependencies);
// The running engine as the resolver and the stale rule see it: its version and its gameplay ABI layout in hex.
struct PackageEngine {
    std::string version, layout;
};
[[nodiscard]] PackageEngine running_package_engine();
// A git URL of https, ssh, user@host:path or file without credential, query or fragment; `why` never repeats the URL (manual 45, "Git sources").
[[nodiscard]] bool git_source_ok(std::string_view url, std::string& why);
// Rows of `dependencies`: unique names, exactly one source each, locations without a secret.
[[nodiscard]] bool check_dependency_rows(const core::json::Value& rows, std::string& error);
// Rules (a) and (b) of "Current or stale" (manual 45): the rows' hash and every path package's descriptor; what restore requires.
[[nodiscard]] bool package_lock_matches_rows(std::string_view project, const core::json::Value& dependencies, const PackageLock& lock, std::string& reason);
// Whether the lock is current for the rows (manual 45, "Current or stale"); `reason` names the first rule it fails.
[[nodiscard]] bool package_lock_current(std::string_view project, const core::json::Value& dependencies, const PackageLock& lock, const PackageEngine& engine, std::string& reason);
// The per-user store of unpacked packages (JAGE_PACKAGES_DIR replaces it).
[[nodiscard]] std::string package_store_directory();
// A locked package's folder: below the project for a path, else its store entry; "" for a path that leaves the project's form.
[[nodiscard]] std::string locked_package_folder(std::string_view project, const LockedPackage& package);
// What project.json declares: nothing, `packages` rows of before, or `dependencies` with the lock beside it.
struct ProjectPackages {
    enum class Mode : std::uint8_t { None, Legacy, Dependencies } mode = Mode::None;
    core::json::Value document, rows;
    bool has_lock = false;
    PackageLock lock;
    std::string lock_error;  // a lock file that does not read: the sentence; has_lock is false then
};
[[nodiscard]] bool read_project_packages(std::string_view project, ProjectPackages& out, std::string& error);

struct GamePackage {
    std::string name, version, prefix, folder, project, assets, licence, reference;
    std::string source = "legacy", display_name;  // path, feed, git or legacy (a packages row)
    std::string location;                         // a path source's folder as its lock row names it, relative to the project
    std::string project_file;                     // the descriptor's project, relative to the folder
    std::vector<std::string> assemblies;          // the descriptor's assemblies, relative to the folder
    std::string tests;                            // the descriptor's tests project, relative to the folder
    std::string linked;                           // the folder cache/packages/links.json takes it from in place of the lock's, absolute
    std::string notices;                          // the descriptor's notices file, absolute; empty: none
    std::vector<std::string> platforms;           // the platforms it runs on, sorted; empty: every platform
    // per native key: built native libraries and gameplay modules, absolute, this engine's layout in place of {abi} (manual 45, "Native code")
    std::vector<std::pair<std::string, std::vector<std::string>>> native_libraries, server_native_libraries, modules;
    std::vector<PackageToolFile> tool_files;
    core::json::Value tool_parts, build_steps;
    core::json::Value ios_plist;                                  // extra Info.plist keys of an iOS bundle (manual 45, "In an iOS bundle")
    std::vector<std::pair<std::string, std::string>> ios_usage;  // uses merged into player.usage
    std::vector<std::string> ios_plist_grants;                   // the project row's ios_plist_grants: tier-2 Info.plist keys it allows
    bool direct = true;
    std::string module_commit;  // of a locked git package: the commit its engine module carries, 12 hex; else empty
    std::vector<PackageRequirement> dependencies;
    std::vector<std::string> parts;
    // The game's assets/<prefix> folder under its resolved spelling, where declared overrides live.
    std::string game_folder;
    std::vector<std::string> overrides;
    std::vector<std::pair<std::string, platform::FileInfo>> files;
    core::json::Value android_java;  // package.json "android_java", read by the Android build (manual 39)
};
// A package of the closure that is needed for its tools alone, and whether this engine holds its module.
struct PackageTools {
    std::string name, version;
    bool held = false;
    std::vector<PackageToolFile> files;
    bool operator==(const PackageTools&) const = default;
};
// The kind of tool file `path` is, by its longest ending in any case, and its package; null for a file of the game.
struct ToolFile {
    const PackageTools* package = nullptr;
    const PackageToolFile* kind = nullptr;
    explicit operator bool() const noexcept { return kind != nullptr; }
};
[[nodiscard]] ToolFile tool_file_of(std::span<const PackageTools> tools JAGE_LIFETIMEBOUND, std::string_view path) noexcept;
// The project's packages in closure order, from its dependencies and lock or its packages rows; fetches nothing and writes nothing.
// A package of tools that is not installed is left out; `tools` names it with the others.
[[nodiscard]] bool read_packages(std::string_view project, std::vector<GamePackage>& packages, std::string& error, std::vector<PackageTools>* tools = nullptr);
// One line for each package of tools this engine lacks, with the number of asset files that wait for it (manual 45, "Files of a tool").
[[nodiscard]] std::vector<std::string> missing_tools_lines(std::string_view project);
// A native module an engine or a player holds (jage_module, manual 01, "Modules").
struct EngineModule {
    std::string name, version, commit;
};
[[nodiscard]] std::vector<EngineModule> running_engine_modules();
// Whether `held` has the module of every package that brings a cmake_module and no tool_files, in the package's version and, where the lock has one, its commit; `holder` names whose modules they are.
[[nodiscard]] bool packages_have_modules(std::span<const GamePackage> packages, std::span<const EngineModule> held, std::string_view holder, std::string& error);
// The same for a project's locked packages and this process. A project without a lock passes, a built game's among them, and one whose packages do not read: its reader says why.
[[nodiscard]] bool project_has_modules(std::string_view project, std::string& error);
// The packages rows of before, read as they always were (manual 45, "Projects of before").
[[nodiscard]] bool read_packages(std::string_view project, const core::json::Value& declarations, std::vector<GamePackage>& packages, std::string& error);
// A link of cache/packages/links.json: this checkout takes a locked package from a folder in place of the lock (manual 45, "Links").
struct PackageLink {
    std::string name, folder;  // folder: absolute
};
inline constexpr std::string_view kPackageLinksFile = "cache/packages/links.json";
// The project's links sorted by name; none when the file is not there.
[[nodiscard]] bool read_package_links(std::string_view project, std::vector<PackageLink>& links, std::string& error);
// Writes the links, or removes the file when there are none.
[[nodiscard]] bool write_package_links(std::string_view project, const std::vector<PackageLink>& links, std::string& error);
// One line per link of a current lock, as a build prints it: name, the linked version and folder, the lock's version.
[[nodiscard]] std::vector<std::string> package_link_lines(std::string_view project);
// The dependencies of a project read with the given lock, which must be current, and its links.
[[nodiscard]] bool read_locked_packages(std::string_view project, const core::json::Value& dependencies, const PackageLock& lock, std::vector<GamePackage>& packages, std::string& error);
[[nodiscard]] bool read_locked_packages(std::string_view project, const core::json::Value& dependencies, const PackageLock& lock, std::span<const PackageLink> links,
                                        std::vector<GamePackage>& packages, std::string& error, std::vector<PackageTools>* tools = nullptr);
// One warning text for each key of a packages row of project.json and of a package's package.json that no reader takes (manual 11, "Unknown keys"); an unreadable file adds none.
[[nodiscard]] std::vector<std::string> package_unknown_keys(std::string_view project);
[[nodiscard]] const GamePackage* package_for(std::span<const GamePackage> packages, std::string_view path);
// Shared ownership keeps a project's read-only prefixes mounted until its last database closes.
class PackageMounts {
public:
    ~PackageMounts();
    [[nodiscard]] static std::shared_ptr<PackageMounts> open(std::string_view project);
    [[nodiscard]] bool refresh(std::vector<GamePackage>& packages, std::string& error, std::vector<PackageTools>* tools = nullptr);
private:
    explicit PackageMounts(std::string project) : project_(std::move(project)) {}
    std::mutex refresh_mutex_;
    std::string project_;
    std::vector<std::string> roots_;
};
// A project with packages rows: the JagePackages item group of the game's project file. With dependencies: no package reference in
// that file, and cache/code/Jage.Packages.props for Jage.Game.targets to import (manual 45, "C# of a package").
[[nodiscard]] bool write_package_references(std::string_view project, std::string_view csproj, std::string& error);
// Removes the JagePackages item group of a project file; `changed` says whether there was one.
[[nodiscard]] bool remove_package_references(std::string_view csproj, bool& changed, std::string& error);
[[nodiscard]] bool write_package_props(std::string_view project, std::string& error);
// The names C# of a closure puts into one output folder, case folded: assembly files (an assembly, a project's output) and project
// files (MSBuild keys a project's build folders by its file name); the engine's assemblies are taken. False with the sentence of a clash.
class CodeNames {
public:
    // `package` empty: the game's; `part` "assemblies", "project" or "tests project"
    [[nodiscard]] bool assembly(std::string_view file, std::string_view package, std::string_view part, std::string& error);
    // the project file's name and the assembly it builds (its AssemblyName, else its file name)
    [[nodiscard]] bool project(std::string_view csproj, std::string_view package, std::string_view part, std::string& error);
private:
    std::map<std::string, std::pair<std::string, std::string>> assemblies_, projects_;
};
// The assembly a project file builds: its <AssemblyName>, else the file's name, with .dll.
[[nodiscard]] std::string project_output_file(std::string_view csproj);
// Where a packages row without path finds its hand-placed folder: <user data>/JAGE/packages, or JAGE_PACKAGES_DIR.
[[nodiscard]] std::string installed_packages_directory();
}
