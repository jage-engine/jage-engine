#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/build/app.hpp"
#include "jage/build/device_choice.hpp"
#include "jage/build/pack.hpp"
#include "jage/build/packs.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets {
struct GamePackage;
class Database;
class Manifest;
}

namespace jage::scene { class Project; struct LeftOutFiles; }
namespace jage::renderer { struct ProjectShaders; }
namespace jage::platform { class ResolvedRoot; }

// `jage build` and a built game's verified content (manual 28).
namespace jage::build {

// On the asset worker before script entry. A census sees only the graphs that ship.
[[nodiscard]] std::shared_ptr<const renderer::ProjectShaders> read_project_shaders(const assets::Manifest& manifest, const platform::ResolvedRoot& root,
                                                                                  const scene::LeftOutFiles* census = nullptr);

// The editor and a build started through MCP read the same choice for the resolved project folder.
[[nodiscard]] std::string extension_record(const std::string& path);
[[nodiscard]] std::optional<bool> extension_choice(std::string_view folder);

struct BuildOptions {
    std::string project;
    std::string platform;               // an exporter's name (exporters(): macos, windows, linux, android and every registered one)
    std::string profile = "desktop";
    std::string storefront;
    std::vector<std::string> allow_package_steps, key_sources;
    std::function<bool(std::string_view)> confirm_package;
    std::function<void(std::string_view)> show_package_command;
    std::string out;
    std::string runtime;                // the player runtime folder; empty: the one beside this jage
    std::vector<std::string> runtimes;  // additional or repeatable --runtime folders (Android: one per ABI in player.android_abis)
    std::vector<std::string> assemblies, modules;  // after the project's player.assemblies and player.modules
    std::vector<std::string> census_modules;       // a retargeted census: the client's modules built for this machine, which it plays (after player.census_modules)
    std::vector<std::string> libraries;            // assemblies the game references, shipped but not started; after player.libraries
    std::string signing_key;            // seed as hex (the CLI reads it from env: or file:); empty: JAGE_BUILD_SIGNING_KEY, else with `release` the project's own key, else the development key
    std::map<std::string, PackKey> pack_keys;  // encrypted packs by name; else JAGE_PACK_KEY_<NAME>
    std::uint64_t sequence = 0;         // the release number a player never goes back below
    std::string source_revision;        // optional game source commit sha (7..40 hex chars) in manifest identity.source_revision
    bool release = false;               // signs with a release key: the given one, else the project's own, made at the first release build (jage/build/release_key.hpp)
    bool development = false;           // a development build, in the signed manifest: its player answers Application.IsDebugBuild true; refused with release
    std::int64_t native_lock_wait_ms = 30 * 60 * 1000;  // a client build waits this long for another build of the same game to finish compiling
    bool coreclr = false;               // with development: the game's assemblies ship as IL for CoreCLR, no NativeAOT library
    bool server = false;               // a server build: the game's assemblies ship as IL for CoreCLR; a client build ships them compiled
    bool shaders_only = false;          // the shaders and native shader libraries into the build cache and nothing into `out`: no driver makes the listed pipelines (manual 28)
    std::string device_table;           // with shaders_only: the census plays without a graphics device, on a named or declared table (manual 08, "Device tables")
    bool trust_extensions = false;      // grant permission for this build only
    bool verify_bake = false;           // bake twice in fresh processes, ignoring cached outputs
    bool clean = false;                 // read and write everything instead of keeping what the previous build into --out left unchanged
    std::optional<std::string> textures_by_path;  // CLI override for build.textures_by_path: auto, all, none, or comma-separated folders
    std::string symbols;                // where a client build's symbol file goes, under its build id; empty: <out>/../symbols
    std::string base;                   // a release folder or its chunk index
    bool reblock = false;
    std::string code_base;              // a shipped client build: its game library stays, the new one ships as a binary diff against it
    // the options of the platform's exporter by name without the dashes (manual 28, "Exporters"): an APK's sdk, jdk and keystore
    std::vector<std::pair<std::string, std::string>> exporter_options;
    std::vector<std::string> run_arguments;  // after `--`: the arguments of the app the exporter's --launch starts
    std::function<void(std::string_view stage, double seconds)> stage_ended;  // each stage as it ends (manual 28, "What a build says")
    // --progress (manual 28, "Devices and Build & Run"): the launch step's lines and the app's output in place of stdout or stderr
    std::function<void(std::string_view line, bool app)> launch_echo;
};

// Every file of a build, by class: runtime (engine), code (game assemblies and modules), content (packs), data (loose files), meta.
struct BuildFile {
    std::string path;  // below the layout folder; a macOS bundle's code is ../MacOS/<file>
    std::string cls;
    core::Sha256 hash;
    std::uint64_t size = 0;
    bool code_signed = false;  // a bundle's executable: hash and size are its bytes before the bundle's signature
    std::optional<core::Sha256> program{};  // the game's program: what the runtime's identity takes of it (manual 28, "The game's identity")
};

struct PackReport {
    std::string name, file;
    std::uint64_t size = 0, packages = 0, plain = 0, padding = 0;
    bool encrypted = false, mod_visible = false;
    bool reused = false;  // left in the folder from the previous build: the same packages, chunk, split and key
};

// A library of player.native_libraries placed with a client's player (manual 28, "Native libraries").
struct NativeLibraryReport {
    std::string file;  // its path in the layout: ../MacOS/<file> in a bundle, Frameworks/<file> in an iOS bundle, <file> beside the player elsewhere
    std::string key;   // the runtime identifier it was named under
    std::uint64_t bytes = 0;
    std::string place = "beside the player";  // where it went, in the words of the report line
};

// One shader pack of a client build: an Android client makes one per graphics API its player.android_graphics_classes lists.
struct ShaderPackReport {
    std::string pack, target, limits;
    std::uint64_t entries = 0, pipelines = 0;
};

struct BuildStage {
    std::string name;  // scan, derive, packs, code, native, write, code_base, symbols (manual 28)
    double seconds = 0;
};
struct PackageBuildStep {
    std::string package, name, kind;
    std::vector<std::string> files;
};

// One texture pack of an Android client: its format, profile, table, pack name, and the blobs it holds with their bytes.
struct TexturePackReport {
    std::string format, profile, table, pack;
    std::uint64_t blobs = 0, bytes = 0;
};
struct ImpostorReport {
    std::string name;             // "<document>/<entity>"
    std::uint32_t atlas_size = 0;
    std::uint64_t bytes = 0;      // packed JAGEIMT2 bytes
    bool cached = false;
    bool captured = false;        // this build made its capture and wrote the file under assets/impostors
};

// Distinct listed pipeline ceiling per quality tier (~6x the 169 listed pipelines of a shipped-size game); overridable via build.max_pipelines_per_tier.
inline constexpr std::uint64_t kDefaultMaxPipelinesPerTier = 1024;
struct TierPipelineCount {
    std::string tier;
    std::uint64_t pipelines = 0, bytes = 0;
};

struct MaterialVariantCount {
    std::string material;  // shipped asset path, e.g. "assets/materials/hero.material.json"
    std::string shader;    // resolved shader name or "ShaderGraph"
    std::uint64_t variants = 0;
    std::vector<std::string> keys;  // sorted canonical variant keys
};
struct MaterialVariantReport {
    std::uint64_t max_variants_per_material = 0;  // 0 when unset (no limit)
    std::uint64_t total_variants = 0;
    std::vector<MaterialVariantCount> materials;
    std::vector<std::string> warnings;
};

struct BlockReport {
    std::uint64_t count = 0, smallest = 0, largest = 0;
    std::uint64_t head_blocks = 0, head_bytes = 0, heads = 0;
    struct HeadSet { std::uint64_t count = 0, bytes = 0, whole = 0; };
    std::map<std::string, HeadSet> by_set;
    std::map<std::string, std::uint64_t> omitted;
    std::uint64_t before = 0, after = 0, needed = 0, extra = 0;
    [[nodiscard]] core::json::Value json() const;
    [[nodiscard]] std::string text() const;
};

struct DataCredit {
    std::string world;
    std::string credit;
};

struct BuildResult {
    BlockReport blocks;
    std::string build_id;
    std::string signing;       // the manifest's: "release" (a key other than the development key) or "development"
    std::string release_key;       // the public key a release build is signed with, which its player trusts; empty for the development key
    std::string release_key_file;  // the key file of the project's own key; empty where the key was given
    std::vector<BuildFile> files;
    std::vector<PackReport> packs;
    std::vector<std::string> warnings;
    std::vector<std::string> shaped_lamp_documents;  // the shipped documents with a lamp that carries a cookie or an IES profile, sorted
    std::vector<std::string> excluded_assets;  // paths omitted by scene or graph selection, or as the files of tools
    std::string layout_hash;
    std::uint64_t imports_run = 0, meshes_derived = 0, clips_derived = 0;
    struct ModelSource {
        std::string path, reader;                        // the model below assets/ and what opens its file by path
        std::uint64_t bytes = 0;                         // the file and the buffers beside it
    };
    std::vector<ModelSource> model_sources;              // the models that ship their own file too (manual 28)
    std::string texture_profile;  // the profile of the client's texture table (manual 28, "Derived textures")
    std::uint64_t material_textures = 0, texture_blobs = 0, textures_stripped = 0;  // the table's textures, their blobs, those shipped without their source
    std::uint64_t model_textures_derived = 0, model_textures_cached = 0, model_images_stripped_bytes = 0;  // model maps derived or reused, embedded bytes stripped
    std::uint64_t terrain_textures_derived = 0, terrain_textures_cached = 0;  // TerrainLit array slices and streamed-terrain blobs derived or reused
    std::uint64_t by_path_blobs = 0, by_path_bytes = 0;  // the blobs only a load by path reads, and their bytes
    std::string by_path_mode, by_path_finding;           // active build.textures_by_path mode and what auto or the setting decided
    std::uint64_t by_path_save_bytes = 0;                // bytes setting build.textures_by_path to "none" would save
    struct ByPathTextureReport {
        std::string path;                                // path below assets/
        std::uint64_t bytes = 0;                         // size of the extra by-path blob (0 when omitted)
        std::string material_forms;                      // material derivation form(s)
        std::string import_form;                         // texture's own import derivation form
        std::string kept_by;                             // one-line reason keeping the blob (empty when omitted)
        bool shipped = false;                            // true when the extra by-path blob shipped
    };
    std::vector<ByPathTextureReport> by_path_textures;
    std::vector<TexturePackReport> texture_packs;        // an Android client's texture packs, one per format (manual 28, "Texture packs")
    std::vector<ImpostorReport> impostors;               // pre-baked JAGEIMT2 impostors packed into a client build (manual 28)
    std::uint64_t impostor_bytes = 0;                    // total packed JAGEIMT2 bytes across all unique impostors
    std::string game_library;  // the client build's NativeAOT library (in the build), empty without C#
    std::string game_patch;    // with a code base: the binary diff the player rebuilds the library from
    std::vector<std::string> module_patches;  // with a code base: binary diffs for rebased C++ gameplay modules
    std::string symbols;       // its symbol file, <symbols>/<build id>/...
    std::vector<std::string> runtime_symbols;  // the runtime's own symbol files beside it (the Windows player's PDB), never in the build
    bool native_cached = false;  // the library came from the NativeAOT cache: no game assembly changed
    std::string native_key;                  // the NativeAOT cache key ("" without a compiled game)
    std::vector<std::string> native_inputs;  // its input lines, NativeGameResult::key_inputs
    std::uint64_t files_written = 0, files_kept = 0;  // files written into --out, files the previous build left there unchanged
    std::vector<BuildStage> stages;  // wall seconds per stage in build order; never part of the build's bytes
    std::uint64_t shaders = 0;       // entries of the shader pack (manual 28, "Precompiled shaders"); 0 without one
    std::uint64_t pipelines = 0;     // pipelines of the list the census runs made (manual 26, "Loading screen"); the player's start or its loader makes each before its first frame
    std::uint64_t pipeline_list_bytes = 0;       // bytes of cache/pipelines.list
    std::uint64_t max_pipelines_per_tier = kDefaultMaxPipelinesPerTier;  // build.max_pipelines_per_tier ceiling
    std::vector<TierPipelineCount> tier_pipelines;  // distinct listed pipelines and bytes per quality tier
    std::uint64_t max_variants_per_material = 0;  // build.max_variants_per_material ceiling; 0 when unset (no limit)
    std::uint64_t total_material_variants = 0;  // sum of distinct shader variants across built materials
    std::vector<MaterialVariantCount> material_variants;  // distinct shader variants per built material
    std::uint64_t glyph_sets = 0, glyph_set_bytes = 0;  // the glyph page sets of a client's fonts and their bytes (manual 28, "Glyph pages")
    // a client's sprite stage (manual 28, "Sprite atlases"): atlases, their layers, sprites, member sources that still ship, blob bytes
    std::string sprite_profile;
    std::uint64_t sprite_atlases = 0, sprite_layers = 0, sprites = 0, sprite_sources_shipped = 0, sprite_bytes = 0;
    std::uint64_t pipelines_from_engine = 0;  // graphics pipelines the census asked for that the engine's package brings as proven: the driver made none of them
    std::uint64_t census_runs = 0;    // runs played across the census passes
    std::uint64_t census_reused = 0;  // runs answered by completed builds
    std::vector<std::string> census_builds;  // ids of those builds in pass order, each once
    double census_minutes = 0;  // wall time of census passes and the built player's check
    std::uint64_t census_players = 0, shader_check_players = 0;  // runs of the census and of the check side by side after the first; 0 without a second
    core::json::Object shader_report;   // the exporter's members of `--json` shaders (a macOS client's metal_libraries, metal_compiled, metal_toolchain)
    bool shaders_checked = false;    // the built player played the census runs from its pack and missed nothing
    std::uint64_t shader_check_peak_bytes = 0;  // the built player's largest resident set over the check's runs; 0 without a check
    // the step of a census or check child that ran longest until its next (manual 28, "Precompiled shaders"); 0 and empty when none ran
    std::int64_t census_longest_step_ms = 0, shader_check_longest_step_ms = 0;
    std::string census_longest_step, shader_check_longest_step;
    std::string census_sets;  // the census sets a played census left out, or why it asked every one; empty when the previous census held
    std::string family = "desktop";  // the platform's family (runtime.json); a runtime that names none is desktop
    std::string quality_tier;  // the tier the build's profile and family resolve to (manual 15, "Quality tiers")
    std::vector<std::pair<std::string, core::json::Value>> renderer_defaults;  // the tier preset's renderer keys the project leaves in force
    std::string shader_target;       // the target a retargeted census's requests were compiled for (spirv for an Android client); empty otherwise
    std::vector<ShaderPackReport> shader_packs;  // every shader pack the census made, the first one also reported by shaders, pipelines and shader_target
    bool player_draws = true;        // false: the platform's player draws nothing (runtime.json "graphics": "none"), so its client build has no shader pack
    std::string layout;      // the folder of manifest.json: --out or the exporter's layout folder (a bundle's Contents/Resources, an APK's assets)
    std::string app;         // the application the exporter made: a macOS client's bundle, an Android client's APK
    std::string executable;  // the player to start
    std::string app_signing; // how the exporter signed the application: "adhoc" for a bundle, an APK's key "debug" or "release"; else empty
    core::json::Object report;          // the exporter's members of `--json` (an APK's apk, apk_size, apk_assets, apk_libraries)
    std::vector<std::string> report_lines;  // the exporter's lines of the text output
    DeviceChoice device;  // chosen before the build; the launch goes there or nowhere
    std::vector<std::string> extras, removed;  // files of layout-extras copied into --out; files of no build removed from it
    std::vector<NativeLibraryReport> native_libraries;  // the libraries beside the player, including a package's server libraries
    std::vector<PackageBuildStep> package_steps;
    std::vector<DataCredit> data_credits;               // terrain.survey.credit lines of shipped worlds, sorted by world
    std::vector<std::string> notes;                     // what the build left out on purpose, said in the text output and `--json`
};
// The pack a client build's precompiled shaders ship in; its name has a dot, which no pack of packs.json can have.
inline constexpr const char* kShaderPack = "jage.shaders";
inline constexpr const char* kShaderPackGles = "jage.shaders-gles";  // an Android client's GLSL ES entries and pipelines (manual 28, "Android")
inline constexpr const char* kGlyphPack = "jage.glyphs";  // the glyph page sets, the glyph table and the recorded glyph list of a client
inline constexpr const char* kSpritePack = "jage.sprites";  // the atlas blobs and loose sprite textures' derivations of a client

// A client build's C# as one NativeAOT shared library exporting jage_game_entry and jage_game_exit (manual 28).
struct NativeGame {
    std::vector<std::string> assemblies;  // the games, entered in this order
    std::vector<std::string> libraries;   // assemblies they reference beyond their .deps.json
    std::string runtime;                  // the player runtime folder: runtime.json names the toolchain, csharp/Jage.Runtime.dll the engine side
    std::string platform;                 // the client's platform, empty: this host's; its exporter says whether it compiles on another host
    std::string platform_sdk;             // the platform SDK the exporter found (an Android client's, holding ndk/<version>); empty: its default
    std::string gc_profile = "desktop";   // compiled in
    std::int64_t lock_wait_ms = 30 * 60 * 1000;  // how long a compile waits for another build of the same game
    std::vector<std::string> native_libraries;    // the files of player.native_libraries beside the player, which a dependency's P/Invoke may name
};
struct NativeGameResult {
    std::string library, symbols;  // in the NativeAOT cache, keyed by every input
    std::vector<std::string> pack_files;  // the runtime pack's files the exporter keeps beside them (an Android client's Java classes)
    std::string log;
    bool cached = false;
    bool has_start_gate = false;        // any game assembly declares [assembly: Jage.StartGate] (exports jage_game_start_gate)
    std::vector<std::string> warnings;  // for the build report and `--json` warnings
    std::string key;                      // the cache key, 24 hex digits; the entry's key.txt holds the text it hashes
    std::vector<std::string> key_inputs;  // "<file name> <sha256>" of every input assembly, in the key's order
};
[[nodiscard]] bool compile_native_game(const NativeGame& game, NativeGameResult& result, std::string& error);
// The longest metadata string read_assembly_imports reads; it cuts a longer one there.
inline constexpr std::size_t kMaxMetadataString = 1024;
// What the generated NativeAOT entry reads of a dependency's metadata (manual 28, "Native libraries").
struct AssemblyImports {
    // a public top-level type without [Obsolete] or [Experimental] whose name and namespace are C# identifiers (ASCII letters, digits, '_', other UTF-8 as letters):
    // "Namespace.Name", "Name<,>" for a generic one (a comma per further type parameter, nothing else between the brackets); empty: none
    std::string type;
    std::vector<std::string> modules;  // the module names its P/Invokes import (ImplMap), each once, in table order
    std::vector<std::string> references;
    bool uses_editor = false;  // Jage.Editor itself or an assembly that references it
};
// The type as the generated entry writes it after its alias: each part with '@' (a keyword is a legal type name), every non-ASCII
// character as a C# Unicode escape (u and four or U and eight hex digits), the arity's brackets as they are (manual 28).
[[nodiscard]] std::string assembly_type_reference(std::string_view type);
// false: the bytes are no .NET assembly whose tables fit them.
[[nodiscard]] bool read_assembly_imports(std::span<const std::uint8_t> assembly, AssemblyImports& out);
// A dependency without a type to name: an error when a P/Invoke of it names one of `listed` (the resolver's spelling rules), else a warning.
[[nodiscard]] bool unnamed_dependency(std::string_view file, const AssemblyImports& imports, std::span<const std::string> listed, std::vector<std::string>& warnings, std::string& error);
// player.native_libraries (manual 28, "Native libraries"): a key is arm64-v8a or armeabi-v7a, an Android client's ABIs, or a .NET runtime identifier.
[[nodiscard]] bool is_native_library_key(std::string_view key);
// The paths of one key's libraries inside the project; every key's form is checked, only `key`'s files are read. `named`: the setting exists.
[[nodiscard]] bool native_libraries(const core::json::Value& project_settings, std::string_view root, std::string_view key, std::vector<std::string>& out, bool& named, std::string& error);
// player.modules of the project: every entry a path that keeps assets::native_path_rule, else refused naming project.json, the list and the character.
[[nodiscard]] bool check_module_names(const core::json::Value& project_settings, std::string& error);
// A file name with ASCII upper-case letters lowered: native file clash checks compare these on every target, whatever the builder's file system.
[[nodiscard]] std::string folded_file_name(std::string_view name);
// Whether two native file names or paths are one under folded_file_name.
[[nodiscard]] bool same_file_name(std::string_view a, std::string_view b) noexcept;
// The text output's line of such a library: "native library <file> (<key>, <bytes> bytes) <place>".
[[nodiscard]] std::string native_library_line(const NativeLibraryReport& library);
// The native key of this machine (macOS on arm64: osx-arm64), from the platform's system and machine, not from a runtime's aot.rid.
[[nodiscard]] std::string host_library_key();
// A native library or gameplay module of a closure package for one key (manual 45, "Native code").
struct PackageNativeFile {
    std::string package, version, file, key;  // file: absolute
    bool module = false;
};
[[nodiscard]] bool package_tool_file(const assets::GamePackage& package, std::string_view reference, std::string_view tools, std::string& source, std::string& error);
// The closure's native libraries and modules of `key` in closure order: each key checked, a file name two packages bring refused naming both.
[[nodiscard]] bool package_native_files(std::span<const assets::GamePackage> closure, std::string_view key, std::vector<PackageNativeFile>& out, std::string& error,
                                        bool server = false, std::string_view tools = {});
// Whether a package brings native libraries or modules under any key.
[[nodiscard]] bool has_native_parts(const assets::GamePackage& package) noexcept;
// What a development run (jage play, the editor's play, jage script test) loads of a project's native code on this machine (manual 45, "Play").
struct DevelopmentNativeCode {
    std::vector<assets::GamePackage> closure;
    std::vector<std::string> modules;                            // the closure's modules, absolute
    std::vector<std::pair<std::string, std::string>> libraries;  // file name, file: the project's own, then the closure's
    std::vector<std::string> notes;
};
[[nodiscard]] bool development_native_code(std::string_view project, const core::json::Value& project_settings, DevelopmentNativeCode& out, std::string& error);
// A runtime identifier of macOS, iOS, the iOS simulator or Mac Catalyst: its libraries are Mach-O dylibs.
[[nodiscard]] bool is_apple_library_key(std::string_view key);
// The Steam Spacewar test application id, refused in release builds (manual 28, "Steam app id").
inline constexpr std::uint32_t kSteamSpacewarAppId = 480;
// Steam client enforcement applies to desktop clients (windows, macos, linux) only.
[[nodiscard]] constexpr bool steam_gate_applies(std::string_view platform, bool server) noexcept {
    return !server && (platform == "windows" || platform == "macos" || platform == "linux");
}
// Whether a file is Steam's API library: steam_api or steam_api64 in any case, with or without lib, before .dll, .dylib or .so[.n].
[[nodiscard]] constexpr bool is_steam_api_library(std::string_view file) noexcept {
    if (const std::size_t slash = file.find_last_of("/\\"); slash != std::string_view::npos) file.remove_prefix(slash + 1);
    const auto eats = [&file](std::string_view word) {
        if (file.size() < word.size()) return false;
        for (std::size_t i = 0; i < word.size(); ++i)
            if ((file[i] >= 'A' && file[i] <= 'Z' ? static_cast<char>(file[i] - 'A' + 'a') : file[i]) != word[i]) return false;
        file.remove_prefix(word.size());
        return true;
    };
    (void)eats("lib");
    if (!eats("steam_api")) return false;
    (void)eats("64");
    if (eats(".so")) return file.empty() || file.front() == '.';
    return (eats(".dylib") || eats(".dll")) && file.empty();
}
// project.json player.steam_app_id: 0 when absent or null, else a positive 32-bit Steam application id.
[[nodiscard]] bool steam_app_id(const core::json::Value& project_settings, std::uint32_t& out, std::string& error);
// A client's library for a runtime identifier: a Mach-O dylib (an Apple key), a PE DLL (win) or an ELF shared object (others) of its machine.
[[nodiscard]] bool check_desktop_library(std::span<const std::uint8_t> bytes, std::string_view name, std::string_view rid, std::string& error);
// The folder the NativeAOT compiles of this user work in: `shared` where it is or becomes this user's alone, else one of this user's own beside it.
[[nodiscard]] bool native_work_root(std::string_view shared, std::string& root, std::string& error);
// The lock of one NativeAOT work folder (a platform::FileLock): waits up to `wait_ms` (0: not at all) for another holder, naming it through core::emit.
[[nodiscard]] bool lock_native_work(platform::FileLock& lock, std::string_view lock_path, std::int64_t wait_ms, std::string& error);
// Runs a process of the compile, which ends when this one is gone (platform::run_tied), with the lock open in it: the lock lasts until the last process
// of the compile has ended. `environment` replaces or adds variables for the child alone.
[[nodiscard]] bool run_process_under_lock(platform::FileLock& lock, std::string_view program, std::span<const std::string_view> args, platform::ProcessResult& out, std::string_view working_directory,
                                          std::span<const std::pair<std::string, std::string>> environment = {});
// The assemblies a game references, from its .deps.json: each runtime file beside it except Jage.Runtime, appended once.
void game_dependencies(const std::string& game, std::vector<std::string>& out);
// Keeps a shipped build's game library in `build` and ships its own as a binary diff against it, re-signed with `key`; `seal_follows`: jage build
// seals the bundle next, so an identity's seal is left to it. `game_file`: the library's path in the build, the base's when that has its old name.
[[nodiscard]] bool rebase_game_code(std::string_view build, std::string_view base, const SigningKey& key, std::string& build_id, std::string& error, bool seal_follows = false, std::string* game_file = nullptr);

// Result of updating only the engine runtime files on an existing desktop game build (manual 28).
struct RuntimeUpdateReport {
    std::string before_build;
    std::string after_build;
    std::string before_engine;
    std::string after_engine;
    std::string platform;
    std::uint64_t runtime_files = 0;
    std::uint64_t updated_files = 0;
    std::uint64_t runtime_bytes = 0;
    std::uint64_t changed_bytes = 0;
    std::string symbols;  // the folder that holds the updated build's symbols; empty: there were none
    std::vector<std::string> warnings;
    [[nodiscard]] core::json::Value json() const;
};
// Replaces the engine's runtime files of a built desktop game and signs its manifest again; packs, content and game code stay byte for byte.
// `symbols_dir`: the folder with a build's symbols under its id, empty: the one `jage build` writes beside the build; they are copied to the new id.
[[nodiscard]] bool update_build_runtime(std::string_view build, std::string_view runtime_dir, std::string_view out,
                                        const SigningKey& key, RuntimeUpdateReport& report, std::string& error,
                                        bool seal_follows = false, std::string_view symbols_dir = {});
// Where a build's derived data comes from: the name `derivations` of the manifest gives, and the version of what this engine makes.
struct Deriver {
    std::string_view name;
    std::uint32_t version;
};
[[nodiscard]] std::span<const Deriver> derivers() noexcept;
// Copies a symbol file or folder to <dir>/<build id>/<name>; `out` is where it went.
[[nodiscard]] bool store_symbols(const std::string& from, const std::string& dir, const std::string& build_id, std::string& out, std::string& error);
// The build ids the default symbols folder keeps (manual 28, "Native game code"); a folder named with --symbols keeps every one.
inline constexpr std::size_t kKeptSymbolBuilds = 8;
// Removes the build-id folders of `dir` (64 hex digits) beyond the `keep` newest by modification time, `keep_id` always among those kept.
void prune_symbols(const std::string& dir, std::string_view keep_id, std::size_t keep, std::vector<std::string>& removed, std::vector<std::string>& failed);
// The Visual C++ runtime DLLs a PE image imports or delay-loads (MSVCP*, VCRUNTIME*, CONCRT*, VCCORLIB*, UCRTBASED), as it names them; none for any other file.
[[nodiscard]] std::vector<std::string> vc_runtime_imports(std::span<const std::uint8_t> bytes);
// A bsdiff-class binary diff of `next` against `old`; binary_patch rebuilds `next` from both (manual 28, "Code patches").
[[nodiscard]] std::vector<std::uint8_t> binary_diff(std::span<const std::uint8_t> old, std::span<const std::uint8_t> next);
[[nodiscard]] bool binary_patch(std::span<const std::uint8_t> old, std::span<const std::uint8_t> patch, std::vector<std::uint8_t>& out, std::string& error);
// A PE file with a CLI header: a .NET assembly a decompiler opens. A client build ships none.
[[nodiscard]] bool is_managed_assembly(std::span<const std::uint8_t> bytes) noexcept;

struct MaterialShaderIssue {
    std::string message;
    bool used = false;
};
// Reads every material, and every document when a material names no shader there is; empty once `stop` is.
[[nodiscard]] std::vector<MaterialShaderIssue> material_shader_issues(const scene::Project& project, assets::Database& db, const std::atomic<bool>* stop = nullptr);

[[nodiscard]] bool write_recorded_loads(std::string_view project, std::span<const std::string> paths, std::string_view output, std::string& error);

// A project's shippable items (documents, project files, assets with what the runtime reads) and what its derived blobs carry; scans and derives first.
[[nodiscard]] bool collect_items(std::string_view project, std::vector<PackItem>& items, std::vector<std::string>& warnings, std::string& error, BuildResult* stats = nullptr, DerivedSources* derived = nullptr, bool development = false);

// Counts distinct shader variants for every shipped material of `project` and checks build.max_variants_per_material when set (manual 28, "Material variants").
[[nodiscard]] bool inspect_material_variants(std::string_view project, MaterialVariantReport& report, std::string& error, bool enforce_limit = true);

[[nodiscard]] bool build_project(const BuildOptions& options, BuildResult& result, std::string& error);

// The player runtime for a platform below <engine>/player: runtime/ and every folder of runtimes/, matched by their runtime.json.
[[nodiscard]] bool find_runtime(std::string_view engine_root, std::string_view platform, std::string& runtime, std::string& error);
// The same for one of a platform's runtimes by runtime.json's "variant" (an iOS device's iphoneos); empty: a runtime that names none.
[[nodiscard]] bool find_runtime(std::string_view engine_root, std::string_view platform, std::string_view variant, std::string& runtime, std::string& error);
// The same narrowed by runtime.json's "abi" (an Android ABI such as arm64-v8a or armeabi-v7a); empty: a runtime that names none.
[[nodiscard]] bool find_runtime(std::string_view engine_root, std::string_view platform, std::string_view variant, std::string_view abi, std::string& runtime, std::string& error);
[[nodiscard]] std::string host_platform();
// Why this machine cannot link a C# game for its own system, with what to install; empty: it can, `project` has no C#, or `platform` is another one (manual 28, "Test builds").
[[nodiscard]] std::string native_linker_missing(std::string_view platform, std::string_view project);

// The content folder the manifest of a build names, which is mounted while the game runs; empty for a folder without a signed manifest.
[[nodiscard]] std::string content_directory(std::string_view build);

// The key this program trusts: the release key baked in at configure (JAGE_RELEASE_PUBLIC_KEY), else the one `jage build` wrote into it as a game's
// player (jage/build/player_key.hpp), else the development key.
[[nodiscard]] std::string trusted_manifest_key();

// Opens a signed build and mounts its content at `root` while the holder lives; null with `error` when the build does not verify.
using ContentMounter = std::shared_ptr<void> (*)(std::string_view build, std::string_view public_key, std::string_view root, std::string& error);
// The build library registers it; a binary without that library (the server profile) has none, and content_mounter() is null.
void set_content_mounter(ContentMounter mounter) noexcept;
[[nodiscard]] ContentMounter content_mounter() noexcept;

// What a --release build runs over a project's locked packages (manual 45, "Release builds"): the package manager's tool library registers it.
using PackageVerifier = bool (*)(std::string_view project, std::string& error);
void set_package_verifier(PackageVerifier verifier) noexcept;
[[nodiscard]] PackageVerifier package_verifier() noexcept;
// A project whose lock holds packages needs the registered verifier, and passes it; nothing to check without locked packages.
[[nodiscard]] bool check_release_packages(std::string_view project, std::string& error);

// Encrypted packs ask this for their key on first use (the game module's or the script's provider).
using PackKeyProvider = std::function<bool(std::string_view pack, PackKey& key)>;
void set_pack_key_provider(PackKeyProvider provider);

// The manifest a built player starts: its packs carry chunk hashes (manual 28, "Verified as read"); tools read version 1 too.
inline constexpr std::int64_t kManifestVersion = 2;
// The background check's pace: one kVerifyChunk, then this pause, at most 16 MiB a second.
inline constexpr std::int64_t kBackgroundPauseNs = 4'000'000;

// What a built game's check has hashed so far; every byte counts once, at its first check.
struct VerifyCounters {
    std::uint64_t manifest_bytes = 0;                 // the signed manifest
    std::uint64_t code_bytes = 0;                     // code, csharp/ and dotnet/, hashed before code is named
    std::uint64_t table_bytes = 0;                    // the tables of the packs opened
    std::uint64_t pack_bytes = 0, packages = 0;       // the packages the reads handed over, their stored bytes; each once
    std::uint64_t package_hash_bytes = 0;             // plain bytes the reads hashed, every read
    std::uint64_t file_bytes = 0, files = 0;          // shaders/, fonts/ and loose data files their reads hashed
    std::uint64_t background_bytes = 0, background_chunks = 0, background_files = 0;
    std::uint64_t packs = 0, packs_open = 0;
    std::uint64_t pack_file_bytes = 0;                // every pack of the manifest
    std::uint64_t pack_region_bytes = 0, chunks = 0;  // what the chunks of the open packs cover
    bool background_done = false;
};

// The sprite pages of a pack read and inflated on a low-priority thread before a read asks (manual 28, "Inflated ahead").
inline constexpr std::uint64_t kInflateAheadBytes = 64 * kMiB;  // plain bytes queued at most, in pack order
struct InflateAheadCounters {
    std::uint64_t queued = 0, inflated = 0, failed = 0, inflated_bytes = 0, inflate_ns = 0;  // the thread's pages and time
    std::uint64_t taken = 0, waited = 0, wait_ns = 0;  // reads handed an inflated package; reads that found its job running, and their wait
    std::uint64_t dropped = 0;                          // no read took it before end_inflate_ahead
    std::uint64_t on_read = 0, on_read_ns = 0;          // deflated packages of that pack a read inflated itself, on its own thread
};
// What a start reads of the packs: the build lists it in the signed manifest and the player asks the system for it early (manual 28, "Read ahead").
struct StartRead {
    std::uint64_t pack = 0, offset = 0, size = 0;  // the pack by its place in the manifest, the bytes by their place in its file
    friend bool operator==(const StartRead&, const StartRead&) = default;
};
inline constexpr std::uint64_t kReadAheadBytes = 1024 * kMiB;  // listed at most; a player reads an eighth of the memory it may hold at most
inline constexpr std::size_t kStartReadsMax = 1024;
inline constexpr std::uint64_t kReadAheadPiece = 8 * kMiB;
struct ReadAheadCounters {
    std::uint64_t ranges = 0, listed_bytes = 0, skipped = 0;  // the manifest's list; `skipped` entries are unusable
    std::uint64_t read_bytes = 0, read_ns = 0;                // in the system's cache, and the time that took once `done`
    bool done = false;
};
namespace detail {
// Tests: observe each request and optionally narrow the start's byte budget.
void set_read_ahead_hook(std::function<void(const StartRead& asked)> hook, std::uint64_t limit = kReadAheadBytes);
// Tests: runs on the thread after a page inflated ahead and before a read can take it.
void set_inflate_ahead_hook(std::function<void(const core::Sha256& package)> hook);
// Tests: runs inside build_project right after collect() and before packing.
void set_after_collect_hook(std::function<void()> hook);
}  // namespace detail

// jage verify: every file of a build against its signed manifest, every chunk of every pack against its table.
struct VerifyReport {
    std::string build;  // the build id
    std::string platform, version;  // from the signed identity
    std::uint64_t files = 0, packs = 0, chunks = 0, bytes = 0;
    std::vector<std::string> mismatches;  // each names the file, a pack's also the chunk and its offset
};
[[nodiscard]] bool verify_build(std::string_view build, std::string_view public_key, VerifyReport& out, std::string& error);

// A manifest's text without its content and asset lists (each an empty list): the parse skips them, the cut still walks every byte.
[[nodiscard]] bool parse_manifest_head(std::string_view text, core::json::Value& out, core::json::ParseError& error);

// A build's manifest.json in one read: the bytes its signature covers and their cut into the head and the two long lists. It moves and never copies: the lists lie in the bytes.
struct ManifestText {
    ManifestText() = default;
    ManifestText(ManifestText&&) noexcept = default;
    ManifestText& operator=(ManifestText&&) noexcept = default;
    ManifestText(const ManifestText&) = delete;
    ManifestText& operator=(const ManifestText&) = delete;
    std::vector<std::uint8_t> bytes;
    core::json::Value head;            // parse_manifest_head's
    std::string_view content, assets;  // as they stand in the text; empty: it has none
    core::json::ParseError error;      // of a head that does not parse
    bool there = false, parsed = false;
};
// `there` false: no file at `path`. Nothing is verified here: Content::open checks the signature over these bytes.
void read_manifest_text(std::string_view path, ManifestText& out);
[[nodiscard]] std::uint64_t manifest_texts_read() noexcept;  // files read_manifest_text has read in this process

// What a built game starts from its signed manifest: paths absolute, code from the verified copy.
struct GameSetup {
    std::string project, profile, family, build;
    std::string content;  // the identity's content id: the hash of the content files' list
    std::vector<std::string> assemblies, modules;
    std::string runtime_assembly;  // the verified copy of csharp/Jage.Runtime.dll
    std::string game_library;      // the verified copy of a client build's NativeAOT library
    bool development = false;      // built with --development: the player runs it as a development build
    bool server = false;           // player.role is "server" (jage build --server): the player runs it as a dedicated server
    bool stencil = false;          // player.stencil: true when any project material/graph or renderer setting enables stencil
    bool start_gate = false;       // player.start_gate: the game carries a pre-window start gate (manual 26, "Start gate")
    std::vector<std::string> flipped_materials;  // player.flipped_materials: sorted 16-hex material ids drawn under det < 0
    std::uint32_t steam_app_id = 0;  // player.steam_app_id from the signed manifest; 0 when unset
    std::string code;              // player.code: the game's sources hash, "untrusted", or empty without C# (manual 28)
    std::vector<std::pair<std::string, std::string>> native_libraries;  // every shared library of the code: file name, what opens it
    std::string packages;  // player.packages: "<name> <version> <prefix>\n" per project package in closure order (manual 45)
    // the code id a game reads (Application.CodeId): player.code when it is a sources hash, empty when it is untrusted or absent
    [[nodiscard]] std::string code_id() const;
};

// A built game's content: the signed manifest and every file it lists verified, the packs mapped and mounted.
class Content {
public:
    Content();
    ~Content();
    Content(const Content&) = delete;
    Content& operator=(const Content&) = delete;
    // `build` holds manifest.json and manifest.sig, verified with `public_key`; the code and the data are hashed, every pack opened.
    // `read`: that manifest.json as the caller has read it, taken from it and verified like the file; null or not there: it is read here.
    [[nodiscard]] bool open(std::string_view build, std::string_view public_key, std::string& error, ManifestText* read = nullptr);
    // A built player's start: player.json beside the executable names only the manifest; the rest comes from it.
    // `state_dir` keeps the last release number per install: an older build is refused.
    [[nodiscard]] bool open_game(std::string_view exe_dir, std::string_view trusted_key, std::string_view state_dir, GameSetup& out, std::string& error);
    // open_game in two steps (manual 28, "Verified as read"): the signature and the project, then the packs and the code.
    [[nodiscard]] bool begin_game(std::string_view exe_dir, std::string_view trusted_key, std::string_view state_dir, GameSetup& out, std::string& error, ManifestText* read = nullptr);
    [[nodiscard]] bool finish_game(GameSetup& out, std::string& error);
    // A package that is in the build but does not read (damaged, no key) calls this; a shipped game ends there.
    void set_failure_handler(std::function<void(const std::string&)> handler);
    void set_key(std::string_view pack, const PackKey& key);
    // The content's project tree below `root` (reads go to the packages by hash), until destroyed.
    void mount(std::string_view root);
    [[nodiscard]] bool read(std::string_view path, std::vector<std::uint8_t>& out, std::string& error) const;
    [[nodiscard]] bool read_hash(const core::Sha256& hash, std::vector<std::uint8_t>& out, std::string& error) const;
    // Every chunk of the packs and every file no read has checked, one kVerifyChunk at a time with `pause_ns` between; false names the first mismatch.
    [[nodiscard]] bool verify_rest(std::int64_t pause_ns, std::string& error);
    // Every chunk package a world index of the manifest names is in the content table (manual 41); finish_game runs it.
    [[nodiscard]] bool check_worlds(std::string& error) const;
    // verify_rest on a thread of low priority at kBackgroundPauseNs; a mismatch goes to the failure handler, the outcome to the log.
    void start_background_check();
    void wait_background_check();  // until the background check has ended
    [[nodiscard]] VerifyCounters counters() const;
    // The manifest's start_reads brought into the system's cache on a low-priority thread, in pieces; a hint, so nothing fails. Once per content.
    void read_ahead();
    void read_ahead_textures(std::string_view format);  // the texture pack the device took; the others are never read
    void end_read_ahead();  // the thread asks for nothing after it; does not wait
    [[nodiscard]] ReadAheadCounters read_ahead_counters() const;
    [[nodiscard]] std::span<const StartRead> start_reads() const noexcept JAGE_LIFETIMEBOUND;
    // The deflated, unencrypted atlas pages `sprite_table` names in the pack `pack`, read one after the other on a low-priority
    // thread, up to kInflateAheadBytes; a read of one takes its bytes or waits for it. Once per content.
    void inflate_ahead(std::string_view pack, std::string_view sprite_table);
    void end_inflate_ahead();  // what no read took is freed and the thread reads nothing after it; one Info line with the counters
    [[nodiscard]] InflateAheadCounters inflate_ahead_counters() const;
    [[nodiscard]] const core::json::Value& manifest() const noexcept;
    [[nodiscard]] std::vector<std::string> present_texture_formats() const;
    [[nodiscard]] std::string identity() const;  // "<product> <version> build <id>, engine <engine>, <platform>"
    [[nodiscard]] bool development_signed() const noexcept;
    [[nodiscard]] bool development_build() const noexcept;  // the signed manifest's "development": built with --development

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
    std::string mounted_;
};

// Prunes dead verified/<build-prefix> siblings whose .origin manifest is gone or replaced, skipping live (.hold-*.lock) and recent ones.
std::size_t prune_dead_verified_copies(std::string_view verified_root, std::string_view active_prefix, std::int64_t min_age_seconds = 3600);

// Reads build.textures_by_path for `profile_name` (empty for project default) into a JSON object {profile, mode, folders, value, effective}.
[[nodiscard]] bool read_textures_by_path_json(const scene::Project& project, std::string_view profile_name, core::json::Value& out, std::string& error);
// Sets (or clears with null/empty) build.textures_by_path on `project` (for `profile_name` or project default when empty).
[[nodiscard]] bool set_textures_by_path_setting(scene::Project& project, std::string_view profile_name, const core::json::Value& value, std::string& error);

// Current engine's derivation version table (matches share/jage/engine.json).
[[nodiscard]] std::map<std::string, std::int64_t> current_derivation_versions();

}  // namespace jage::build

JAGE_FP_STRICT_END
