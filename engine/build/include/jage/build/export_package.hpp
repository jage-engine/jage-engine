#pragma once
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/build/archive_names.hpp"
#include "jage/build/engine_selection.hpp"
#include "jage/build/host_tool.hpp"
#include "jage/build/pack.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/engine_pin.hpp"

// Export and engine packages in jage::packages, no builder, exporter or renderer (manual 28, "Export packages"; manual 01, "Engine packages").
namespace jage::build {

[[nodiscard]] bool engine_in_build_tree();
[[nodiscard]] std::string test_tool_pins();

[[nodiscard]] constexpr bool export_archive_name(std::string_view name) { return name.ends_with(kArchiveNames.export_ending); }
inline constexpr std::string_view kExportIndex = "index.json";
inline constexpr std::string_view kExportIndexSignature = "index.sig";
inline constexpr std::string_view kExportRuntimeFolder = "runtime";
inline constexpr std::string_view kExportPluginFolder = "exporter";
inline constexpr std::string_view kEngineFolder = "engine";              // an engine package's files, and an installed engine's folder
inline constexpr std::string_view kEngineAppParts = "engine-parts.json";  // beside an app's engine: `jage engine part list --json` of it (manual 01, "An engine inside an app")
inline constexpr std::string_view kEngineIdentity = "share/jage/engine.json";  // what cmake --install says of the engine it wrote
// What an engine package holds (manual 01, "Engine parts"): engine is the core that opens a project, every other component is fetched when something needs it.
inline constexpr std::string_view kEngineCore = "core";            // the core as the archive of a feed: the component engine alone
inline constexpr std::string_view kPartDotnet = "dotnet";          // the .NET SDK that compiles C#
inline constexpr std::string_view kPartAot = "aot";                // the NativeAOT packs that make a client's native library
inline constexpr std::string_view kPartCharacter = "character";    // optional figure data
inline constexpr std::string_view kPartFontsCjk = "fonts-cjk";     // Noto Sans TC, JP and KR
inline constexpr std::string_view kPartDxil = "dxil";              // DXC, which compiles a Windows game's shaders on macOS and Linux
inline constexpr std::string_view kPartLld = "lld";                // the linker of a Linux client's C# on macOS
inline constexpr std::string_view kPartPlayer = "player";          // this system's player runtime
inline constexpr std::string_view kPartRuntimes = "runtimes";      // other platforms' runtimes in the full package; an export package is their archive
inline constexpr std::string_view kKindEditor = "editor";
inline constexpr std::string_view kKindExport = "export";
inline constexpr std::string_view kKindEngine = "engine";
inline constexpr std::string_view kKindPackage = "package";  // a project package (manual 45), format version 2
inline constexpr std::string_view kExporterDescriptorFormat = "jage-exporter-plugin";
inline constexpr std::int64_t kExportFormat = 1;
inline constexpr std::int64_t kPackageFormat = 2;

struct ExportFile {
    std::string path;       // below the package: runtime/<file>, exporter/<host>/<file>, engine/<file>
    std::uint64_t size = 0;
    std::string sha256;     // hex
    std::string component;  // an engine package's install component (engine_component)
    bool executable = false;
};
// A component of an engine package as an archive of its own, named by its content: two engines with the same files name the same archive.
struct EngineArchivePart {
    std::string name, file, sha256;
    std::uint64_t size = 0;
};

struct ExportManifest {
    std::string kind{kKindExport};                          // export: a player runtime; engine: an installed engine
    std::string platform, display_name, family, graphics;  // the runtime's platform descriptor and its exporter's names
    std::string engine_version, engine_commit;              // the engine that packed it, the commit its runtime or engine was built from
    std::string compatible_from, compatible_below;          // a stated range of engine versions, from <= version < below; empty: bound to engine_commit
    std::string system;                                     // an engine package's build platform, macos-arm64
    std::vector<std::string> components;                    // an engine package's install components, sorted
    std::vector<EngineArchivePart> parts;                   // an engine package's components with an archive of their own, sorted by name (manual 01, "Engine parts")
    std::vector<std::string> modules;                       // the engine modules of the engine it is or was built from, by name, sorted
    std::vector<std::string> hosts;                         // the systems whose jage builds with it
    std::string access;                                     // public, licensed or nda:<vendor>
    std::vector<HostTool> tools;                            // what its builds run on the host beside the engine
    std::uint32_t plugin_interface = 0;                     // its exporter plug-in's interface version; 0: the engine builds the platform itself
    std::vector<std::pair<std::string, std::string>> plugins;  // per host system its plug-in module, exporter/<host>/<file>
    std::vector<ExportFile> files;                          // sorted by path
    std::map<std::string, std::int64_t> derivations;        // engine packages only: kind -> version
    std::string editor_version = {}, editor_author = {}, editor_key = {};
};
[[nodiscard]] std::string write_export_manifest(const ExportManifest& m);
// Every member present and of its type, every path inside the package; `error` names the member.
[[nodiscard]] bool read_export_manifest(std::string_view text, ExportManifest& out, std::string& error);

// public, licensed or nda:<vendor>, the vendor of lower-case letters, digits and hyphens.
[[nodiscard]] bool valid_access_class(std::string_view access, std::string& error);

// A class's verification key: the engine's for public and licensed, a key file's for a vendor class.
struct ExportKey {
    std::string access, public_key;
    bool development = false;  // the published development key of its class
};
// The key this engine trusts for public or licensed archives of `kind`: export and engine packages JAGE_EXPORT_PUBLIC_KEY and JAGE_EXPORT_LICENSED_KEY,
// project packages JAGE_PACKAGE_PUBLIC_KEY and JAGE_PACKAGE_LICENSED_KEY; else the development key of that kind and class.
[[nodiscard]] bool engine_export_key(std::string_view kind, std::string_view access, ExportKey& out);
// The public key the build of this engine made for its own package alone (JAGE_ENGINE_BUILD_KEY), empty without one.
[[nodiscard]] std::string_view engine_build_key() noexcept;
// The development key of `kind` (export and engine share one) and public or licensed, whose seed is published in the engine source.
[[nodiscard]] SigningKey export_development_key(std::string_view kind, std::string_view access);
// Whether this user can verify the class: the engine's key for public and licensed, a vendor key kept below `home` for a vendor class.
[[nodiscard]] bool export_key_held(std::string_view home, std::string_view access);
[[nodiscard]] std::string write_export_key_file(const ExportKey& key);
[[nodiscard]] bool read_export_key_file(std::string_view path, ExportKey& out, std::string& error);

using platform::kEnginesFolder;
// Where this user's packages, engines and vendor keys live: JAGE_EXPORT_HOME, else the engine's user folder (<local app data>/JAGE on Windows).
[[nodiscard]] std::string export_home();
// This engine's version, "0.1.0".
[[nodiscard]] std::string engine_version_name();
// This engine as a message names it: "<version>+<engine_commit_name()>", so two engines of one commit with other modules read apart.
[[nodiscard]] std::string engine_full_name();
// This engine's commit: the folder of its export packages and of its installed engine below the home.
[[nodiscard]] std::string engine_commit_name();
// The engine folder above this executable's (bin/ of an install, cli/ of a build tree), through the executable's final path: a link or junction
// to it is resolved, so a running engine keeps its own files when another engine is made current.
[[nodiscard]] std::string engine_root_directory();
// Whether `version` lies in [from, below) by SemVer precedence on both ends, prereleases included (0.2.0-dev before 0.2.0).
[[nodiscard]] bool engine_version_in_range(std::string_view version, std::string_view from, std::string_view below);
// SemVer precedence of two versions, build metadata ignored: negative, zero or positive; `valid` false when either is no SemVer.
[[nodiscard]] int compare_engine_versions(std::string_view a, std::string_view b, bool& valid);
// Whether this engine takes a package: the package's commit is this engine's, or its stated range holds this engine's version.
[[nodiscard]] bool package_admits_engine(const ExportManifest& m, std::string& error);

// A feed of one access class: index.json beside the archives it names, signed with the class's key in index.sig (manual 28, "Feeds").
struct FeedEntry {
    std::string file, kind, platform, access, engine_version, engine_commit, compatible_from, compatible_below, sha256;
    std::uint64_t size = 0, sequence = 0;  // sequence: the order packages came into the feed, the newest highest
    std::string part;                      // of an engine package in parts: core, or the component the archive holds; its platform is <system>-<part>
    std::vector<std::string> modules;      // of an engine with engine modules and its export packages: their names, sorted
    std::map<std::string, std::int64_t> derivations;  // engine packages only: kind -> version
    std::string editor_version = {};
};
// What a write with --keep took out of a feed, and what it left there past the kept number: released versions and kept commits.
struct FeedPruned {
    std::vector<FeedEntry> dropped, kept;
    std::string warning;  // the keep list does not read, so nothing left the feed
};

struct ExportPackResult {
    ExportManifest manifest;
    std::string archive, sha256;
    std::string manifest_sha256;
    std::string signing;  // development, release or vendor; listed for a player this engine's list names; build for an engine's own folder with the key of that build (engine_build_key)
    std::uint64_t size = 0;
    FeedPruned pruned;    // of the feed it went into
};
struct FeedIndex {
    std::string access;            // the one class of every package it names
    std::uint64_t generation = 0;  // counts the index's writes; a client refuses one older than it has seen
    std::vector<FeedEntry> packages;
    std::string editor_key = {};
};
// An index against one of its signatures (index.sig, or index.sig.next while a writer is between its steps) with the key of the class a signature names
// (the engine's, `key_file`, or a vendor key kept below `home`; a signature that names none: each key this user holds) before a byte of it is parsed, then every entry checked.
[[nodiscard]] bool parse_feed_index(std::string_view text, std::span<const std::string> signatures, std::string_view key_file, std::string_view home, FeedIndex& out, std::string& error, bool editor = false);
[[nodiscard]] bool read_feed_index(std::string_view folder, std::string_view key_file, std::string_view home, FeedIndex& out, std::string& error, bool editor = false);
// The class a folder feed's index.sig names, without reading the index; empty when it names none. It only says which key would verify it.
[[nodiscard]] std::string feed_signature_class(std::string_view folder, std::string_view signature_file = kExportIndexSignature);
// The packages of a folder feed whose index verifies with the engine's or a kept key.
[[nodiscard]] bool read_feed(std::string_view folder, std::vector<FeedEntry>& out, std::string& error);
// The key a feed's generations are remembered by: a URL without trailing slashes, a folder's canonical path.
[[nodiscard]] std::string feed_location(std::string_view from);
// Against a downgrade: an index of `location` older than the newest of its class an install of this user read is refused; `remember` keeps a newer one.
[[nodiscard]] bool check_feed_generation(std::string_view home, std::string_view location, const FeedIndex& index, bool remember, std::string& error);
// The generations remembered for `location` forgotten, so a feed rebuilt from its start reads again.
[[nodiscard]] bool forget_feed_generations(std::string_view home, std::string_view location, std::string& error, std::size_t* forgotten = nullptr);
// The export package of `platform` a feed offers this engine: bound to its commit first, else the newest whose range holds its version.
[[nodiscard]] const FeedEntry* choose_export(const std::vector<FeedEntry>& entries, std::string_view platform);
// The same pick for an engine of `version` and `commit`, as a feed service makes it for the engine that asks.
[[nodiscard]] const FeedEntry* choose_export_for(const std::vector<FeedEntry>& entries, std::string_view platform, std::string_view version, std::string_view commit);
// A pin names an engine when one commit is a prefix of the other (an index names 12 digits, a pin up to 40) and both have the same -m part or none.
[[nodiscard]] bool commit_pin_names(std::string_view commit, std::string_view pin);
// The 12 digits after "-m" of an engine with engine modules (core::engine_key), empty without: a package's version range holds among engines with the same.
[[nodiscard]] std::string_view engine_modules_part(std::string_view commit) noexcept;
// The name of an engine built outside a checkout, "unknown", with engine modules "unknown-m<12 hex>": no package is bound to it.
[[nodiscard]] bool engine_commit_unknown(std::string_view commit) noexcept;
// The system an index lists an engine under: its own, with engine modules "<system>-modules", which an engine or launcher without modules never asks for.
[[nodiscard]] std::string feed_system(std::string_view system, std::string_view commit);
// Whether an entry is an engine for `system`, its full package or its core, listed under the system feed_system gives its commit.
[[nodiscard]] bool feed_engine_entry(const FeedEntry& e, std::string_view system);
// The engine package for this system: of `commit` (as commit_pin_names reads it, a shortened one no engine with modules begins with), else the newest with this engine's modules
// or none: its core where the feed has one, else the full package; `full`: the full package only; `version`: only the engines of that version, build metadata apart. `error` says why none.
[[nodiscard]] const FeedEntry* choose_engine(const std::vector<FeedEntry>& entries, std::string_view commit, std::string& error, bool full = false, std::string_view version = {});
// A file name a feed may hold: letters, digits, '.', '+', '-' and '_', ending in .jageexport, no leading dot and no "..".
[[nodiscard]] bool feed_file_name_valid(std::string_view name);
// Archives packed elsewhere copied into a folder feed after their signature and files verified, each named in its index.
// Released versions stay beside the newest `keep`, and so do the commits `keep_commits` and the feed's keep list name.
[[nodiscard]] bool add_to_feed(std::string_view feed, std::span<const std::string> archives, std::string_view key_file, std::uint32_t keep, std::vector<FeedEntry>& added, std::string& error,
                               std::span<const std::string> keep_commits = {}, FeedPruned* pruned = nullptr);
// The commits an operator keeps in a folder feed, one a line, # begins a comment; read by every write that prunes, served by no feed service.
inline constexpr std::string_view kFeedKeepList = "keep-commits.txt";
// A commit to keep: 7 to 40 lower-case hex digits, for an engine with engine modules followed by -m and its 12 digits.
[[nodiscard]] bool feed_keep_commit_valid(std::string_view commit) noexcept;

// The component a file of an installed engine belongs to, by its path below the engine's folder.
[[nodiscard]] std::string_view engine_component(std::string_view path) noexcept;

// Engine packages (manual 01, "Engine packages"): the folder cmake --install writes, packed, installed per user and commit beside others.
struct EnginePackOptions {
    std::string root;         // the installed engine; empty: the one this jage runs from
    std::string out, feed;    // the full package's file, or a folder feed, which gets the core, each part and the full package
    std::string symbols;      // into a feed: a folder of debug files, an archive beside the packages that no index names, so no service serves it
    std::string access = "public";
    std::string signing_key;  // as ExportPackOptions::signing_key
    std::uint32_t keep = 0;   // as ExportPackOptions::keep
    std::vector<std::string> keep_commits;  // as ExportPackOptions::keep_commits
    // the display name and family of the platform the identity file names, from a caller that links the exporters; null: its code and desktop
    bool (*platform_names)(std::string_view platform, std::string& display_name, std::string& family) = nullptr;
};
// `archives`: every archive written, the full package among them
struct EngineArchive {
    std::string part, file, sha256;  // part empty: the full package
    std::uint64_t size = 0;
};
[[nodiscard]] bool pack_engine(const EnginePackOptions& o, ExportPackResult& out, std::string& error, std::vector<EngineArchive>* archives = nullptr);
struct InstalledEngine {
    ExportManifest manifest;
    std::string folder;                   // <home>/<commit>/engine
    std::string signing;
    std::vector<std::string> components;  // those installed
    std::string app;                      // the app that holds it complete: no manifest, the app's signature is its proof
    bool current = false, running = false;
};
struct EngineInstallOptions {
    std::string from;                     // an archive, or a folder feed
    std::string commit;                   // from a feed: the engine of this commit (a prefix); empty: the newest for this system
    std::string version;                  // from a feed: the engine of this released version
    std::vector<std::string> components;  // empty: all the archive holds; engine is always among them; a feed gives the ones its core lacks from their own archives
    bool full = false;                    // from a feed: the full package, every component in one archive
    bool use = false;                     // make it the current engine; also done when none is current
    std::string home;
};
// The app (<name>.app) that holds the engine in `engine` complete: the engine's folder lies in its Contents with kEngineAppParts beside it; empty: none.
[[nodiscard]] std::string engine_app(std::string_view engine);
[[nodiscard]] bool install_engine(const EngineInstallOptions& o, InstalledEngine& out, std::string& error);
[[nodiscard]] bool verify_engine_archive(std::string_view archive, InstalledEngine& out, std::vector<std::string>& mismatches, std::string& error);
// An installed engine's folder against its signed manifest: every file of its installed components, nothing unlisted; `commit` nonempty: the manifest must name it.
[[nodiscard]] bool verify_engine_folder(std::string_view folder, std::string_view commit, InstalledEngine& out, std::vector<std::string>& mismatches, std::string& error);
[[nodiscard]] bool verify_engine(std::string_view home, std::string_view commit, InstalledEngine& out, std::vector<std::string>& mismatches, std::string& error);
// The installation this jage runs from; `packaged` false when no engine package installed it.
[[nodiscard]] bool verify_running_engine(InstalledEngine& out, std::vector<std::string>& mismatches, bool& packaged, std::string& error);
// The same check through the cache of verified files that install and jage engine verify write (<user cache>/JAGE/engine-verified): a file still
// as it was when it was hashed is not read again; `hashed` of `files` were read. What jage doctor asks.
[[nodiscard]] bool check_running_engine(InstalledEngine& out, std::vector<std::string>& mismatches, bool& packaged, std::size_t& hashed, std::size_t& files, std::string& error);
[[nodiscard]] bool list_engines(std::string_view home, std::vector<InstalledEngine>& out, std::vector<std::string>& problems, std::string& error);
// The engine <home>/current/selected names (engine_selection.hpp), checked: an existing <home>/<commit>/engine, no link on the way; `folder` empty when none is
// current, false with `error` for a refused selection. A `current` link of an earlier engine is read without following it and replaced by its selection.
[[nodiscard]] bool current_engine_folder(std::string_view home, std::string& folder, std::string& error);
// The program a shell starts at `program`: for a launcher <home>/current/bin/jage the current engine's own jage, else `program`.
[[nodiscard]] std::string launched_program(std::string_view program);
// The selection written atomically after the launcher is placed in <home>/current/bin (the engine's own jage-launcher, else the one beside this program).
[[nodiscard]] bool use_engine(std::string_view home, std::string_view commit, InstalledEngine& out, std::string& error);
// `was_current`: the selection named it and is gone with it.
[[nodiscard]] bool remove_engine(std::string_view home, std::string_view commit, bool& was_current, std::string& error);
// The object of an installed engine that jage engine list --json and launchers print: commit, version, system, class, signing, components, files, bytes,
// folder, current, running.
[[nodiscard]] core::json::Value engine_json(const InstalledEngine& x);
// The bytes of the files of `components` in a manifest.
[[nodiscard]] std::uint64_t component_bytes(const ExportManifest& m, std::span<const std::string> components);

// Parsed share/jage/engine.json identity of an installed engine (manual 28, "The engine a project is made with").
struct EngineIdentityInfo {
    std::string version, commit, platform, system;
    std::uint64_t revision = 0;
    std::map<std::string, std::int64_t> derivations;
};
[[nodiscard]] bool parse_engine_identity(std::string_view json_text, EngineIdentityInfo& out, std::string& error);
[[nodiscard]] bool read_engine_identity(std::string_view folder, EngineIdentityInfo& out, std::string& error);

// Runs an installed engine's `jage` for `commit` with `command_args` on this process's own streams (platform::run_in_place): on POSIX it
// returns only with a refusal; never touches <home>/current.
[[nodiscard]] bool exec_engine(std::string_view home, std::string_view commit, std::span<const std::string_view> command_args, int& exit_code, std::string& error);

}  // namespace jage::build
