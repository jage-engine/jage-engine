#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/build/device_choice.hpp"
#include "jage/build/host_tool.hpp"
#include "jage/core/command.hpp"
#include "jage/core/doctor.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"

// The exporters of `jage build`: one per target platform, registered by name, each owning its platform's steps (manual 28, "Exporters").
namespace jage::build {

struct AppSettings;
struct BuildOptions;
struct BuildResult;
struct NativeGame;
struct StoragePolicy;
struct Store;
struct VerifyReport;
class Exporter;

// A choice of the developer that is an application setting (app_setting_fields, a boolean) and an option, on or off, for one build:
// the Build window shows it as a switch over the setting with one line for the state it is in.
struct ExporterChoice {
    std::string_view setting, label, when_on, when_off;
};
// An option of one exporter's builds: `--<name> <value>` on the command line, kept in BuildOptions::exporter_options.
struct ExporterOption {
    std::string_view name;   // without the dashes
    std::string_view value;  // what it takes, for the usage; empty: a switch without a value, kept as "on"
    bool after_build = false;  // read by the step `jage build` runs after the build (--install, --launch), which the editor's build does not run
    core::OptionKind kind = core::OptionKind::Unknown;
    const ExporterChoice* choice = nullptr;  // the setting it overrides for one build
};
// Options an exporter refuses before the value after them is read (a password on the command line), with the reason.
struct RefusedOptions {
    std::span<const std::string_view> names;
    std::string_view reason;
};

// One file of a build before it is written: bytes in memory, or a source file copied as it is.
struct LayoutFile {
    std::string path, cls, source;  // path below the layout folder; cls runtime, code, content, data, meta or extra
    std::vector<std::uint8_t> bytes;
    bool executable = false;
    bool kept = false;  // already in the output folder from the previous build, unchanged
    core::Sha256 hash{};
    std::uint64_t size = 0;
    bool code_signed = false;  // signed by the platform's packaging after the build: listed with its bytes before the signature
    std::string parked{};  // where the bytes lie while a player runs; hash and size are theirs
    std::optional<core::Sha256> engine_program{};  // the program's hash before the game's icon and version went in; none: those bytes are the file's
};

// The layout's kScreensaverMarker file, which a --screensaver build's exporter adds in finish_runtime.
[[nodiscard]] LayoutFile screensaver_marker();

// How a client's shaders are made where its player draws (manual 28, "Precompiled shaders"): played by a census on the target system, or
// retargeted: the census plays on this machine's device within `limits` and its requests compile for the shader target `target`.
struct CensusTraits {
    bool retarget = false;
    std::string_view target;  // a shaders::Target name: spirv, dxil, metal
    std::string_view limits;  // an rhi::TargetLimits name: vulkan-core
    std::string refused;      // why its shaders cannot be compiled on the host and the host that can; empty: they can
    bool graphics_packs = false;  // player.android_graphics_classes names its shader packs, one census pass each (manual 28, "Android")
    bool gles_fallback = false;  // also compile the gl30 form for WebGL2
};

// The C# of a client compiled by NativeAOT for the target (manual 28, "Native game code"): what the exporter adds to the generated project.
struct NativeTarget {
    std::string project;                  // MSBuild text added to the generated project
    std::vector<std::string> properties;  // publish properties, name=value
    std::string key;                      // what else keys the compile's cache (a toolchain's version)
    std::string entry;                    // C# members added to the generated entry class (an Android client's JNI_OnLoad)
    std::vector<std::string> pack_files;  // files of the RID's NativeAOT runtime pack kept beside the library, by their path in the pack
    std::string targets;                  // MSBuild targets behind the SDK's, which they replace (a link without the machine's compiler)
    std::string tools;                    // a folder of host programs those targets start by name
};

// Compiles shader stages into the platform's native shader libraries (manual 28, "Metal libraries"); a census entry holds the library in place of the text.
using StageLibraries = std::function<bool(std::span<const std::span<const std::uint8_t>> sources, std::span<const std::string> names, std::string_view cache,
                                          std::vector<std::vector<std::uint8_t>>& libraries, std::string& error)>;

// One resolved player runtime handed to an exporter's job (one per ABI on Android, one elsewhere).
struct ExportRuntime {
    std::string abi;
    std::string dir;
    core::json::Value json;
};

// One NativeAOT compile target of a client build (one per ABI on Android, one elsewhere).
struct NativeBuildTarget {
    std::string abi;
    std::string runtime;
    std::string game_file;
    std::vector<std::string> native_libraries;  // empty: use BuildResult::native_libraries
};

// What a build hands its exporter's job.
struct ExportInput {
    const BuildOptions* options = nullptr;
    std::string project;  // the project folder
    std::string out;      // --out
    std::string runtime;  // the player runtime folder
    const core::json::Value* runtime_json = nullptr;
    std::vector<ExportRuntime> runtimes{};  // all resolved runtimes (runtimes[0] matches runtime/runtime_json)
    const core::json::Value* profile_settings = nullptr;  // settings of options->profile when project.json defines it
    bool release_key = false;  // this build signs with a release key, which its player trusts
    bool framework = false;  // settings.framework of a client build: runtime files come from framework/ where it has them
};

// Where a runtime folder holds `file` for a build: its framework/ variant when the build asks for it and the folder has one.
[[nodiscard]] std::string runtime_source(std::string_view runtime_dir, std::string_view file, bool framework);

// The writes a job makes beside the layout: a file is written only when its bytes changed, `changed` set when one was.
using WriteChanged = std::function<bool(const std::string& path, std::span<const std::uint8_t> bytes, bool executable)>;

// One build's steps of an exporter, in build order. The defaults are a plain folder: the layout is --out, the player is jage-player.
class ExportJob {
public:
    virtual ~ExportJob() = default;
    // The inputs, completed as the build learns them (the runtime folder after --runtime is resolved).
    virtual void set_input(const ExportInput& input) { in_ = input; }
    // The exporter's own options and tools, before anything is read.
    [[nodiscard]] virtual bool check_options(std::string& error);
    // The runtime.json "variant" this build takes when one platform has several runtimes (an iOS device's, the simulator's); empty: none.
    [[nodiscard]] virtual std::string runtime_variant() const;
    // True for platforms that take one runtime per ABI (Android); build_project resolves every listed ABI's runtime.
    [[nodiscard]] virtual bool multi_runtime() const;
    // The ABIs a multi-runtime build needs when no --runtime is passed (Android: player.android_abis, default arm64-v8a and armeabi-v7a).
    [[nodiscard]] virtual std::vector<std::string> wanted_abis(const core::json::Value* project_settings) const;
    // The active runtimes in build order (after open() orders them to match project settings).
    [[nodiscard]] virtual std::span<const ExportRuntime> runtimes() const;
    // What the build needs of the runtime folder beyond runtime.json.
    [[nodiscard]] virtual bool check_runtime(std::string& error);
    // Where the census plays: its shader step's tools are found before anything is written (`plays`: the census plays on this machine).
    [[nodiscard]] virtual bool prepare_shaders(bool plays, std::string_view graphics, BuildResult& result, std::string& error);
    // The project's settings this platform reads, checked before anything is written.
    [[nodiscard]] virtual bool open(const core::json::Value& settings, const AppSettings& app, std::string& error);
    // The layout folder relative to --out; empty: --out itself.
    [[nodiscard]] virtual std::string layout_folder() const;
    // An earlier build counts when the layout folder holds its manifest.
    [[nodiscard]] virtual bool earlier_in_layout() const;
    // A file of the runtime folder: false leaves it out of the build, else `f` names its path in the layout.
    [[nodiscard]] virtual bool runtime_file(std::string_view rel, LayoutFile& f) const;
    // A file of runtime `runtime_index` in runtimes(): defaults to runtime_file() for index 0 and false for others.
    [[nodiscard]] virtual bool runtime_file_for(std::size_t runtime_index, std::string_view rel, LayoutFile& f) const;
    // After the runtime's files are listed: a step that rewrites some of them.
    [[nodiscard]] virtual bool finish_runtime(std::vector<LayoutFile>& files, BuildResult& result, std::string& error);
    // Whether a listed runtime file is a player's program, which takes the game's own release key (jage/build/player_key.hpp): one per runtime.
    [[nodiscard]] virtual bool is_player(const LayoutFile& f) const;
    // Where the game's modules go in the layout, and what a module's file name must be.
    [[nodiscard]] virtual std::string module_folder() const;
    [[nodiscard]] virtual bool check_module(std::string_view name, std::string& error) const;
    // Resolves the layout folder for one module file (Android inspects the ELF header to place it under ../lib/<abi>).
    [[nodiscard]] virtual bool module_folder_for(const std::string& file, std::string& folder, std::string& error) const;
    // Validates the full placed module list and reports how many distinct modules the host census expects.
    [[nodiscard]] virtual bool check_modules(std::span<const std::string> listed_modules, std::size_t& census_module_count, std::string& error) const;
    // The NativeAOT targets a C# client compiles (one per ABI on Android, one elsewhere).
    [[nodiscard]] virtual std::vector<NativeBuildTarget> native_targets() const;
    // The project's code beside the modules; `add` lists a file as code of `folder`.
    [[nodiscard]] virtual bool add_code(std::vector<LayoutFile>& files, const std::function<bool(const std::string& file, const std::string& folder)>& add, std::string& error);
    // The key of player.native_libraries a client places beside its player: empty without a RID, none for an APK.
    [[nodiscard]] virtual std::optional<std::string> native_library_key() const;
    // Where those libraries go: a bundle's ../MacOS, an iOS bundle's Frameworks, else the layout folder.
    [[nodiscard]] virtual std::string native_library_folder() const;
    // Where they went, in the words of the build's report line: beside the player, or the bundle folder that holds them.
    [[nodiscard]] virtual std::string native_library_place() const;
    // Such a library after the key's checks, before it is listed: checked for the variant, marked as signed by the packaging.
    virtual void mark_package_binary(LayoutFile&) const {}
    [[nodiscard]] virtual bool add_native_library(LayoutFile& library, std::string& error);
    // The platform SDK the NativeAOT compile uses (empty: its default).
    [[nodiscard]] virtual std::string native_sdk() const;
    // Where the client's NativeAOT library goes in the layout: the exporter's file unless the variant places it.
    [[nodiscard]] virtual std::string native_game_file() const;
    // That library as compiled, before it is listed: checked for the variant, marked as signed by the packaging.
    [[nodiscard]] virtual bool add_native_game(LayoutFile& game, std::string& error);
    // The runtime pack's files the compile kept for that library (NativeTarget::pack_files), in their order.
    [[nodiscard]] virtual bool add_native_pack_files(const NativeBuildTarget& target, std::span<const std::string> files, std::string& error);
    // The census entries' native libraries; null: entries hold the shader pipeline's text or binary.
    [[nodiscard]] virtual const StageLibraries* stage_libraries();
    // After the shader pack: the step's caches swept, its counts reported.
    [[nodiscard]] virtual bool finish_shaders(std::string_view cache, BuildResult& result, std::string& error);
    // Meta files of the layout the platform adds (an icon).
    [[nodiscard]] virtual bool meta_files(std::vector<LayoutFile>& files, std::string& error);
    // Features whose notices the runtime's catalogue selects for this build, beside csharp.
    [[nodiscard]] virtual std::vector<std::string> notice_features() const;
    // Files of --out outside the layout that the build writes; a path a file of layout-extras may not take; a file of --out the build leaves alone.
    virtual void owned(std::set<std::string>& listed) const;
    [[nodiscard]] virtual bool reserved(std::string_view path) const;
    [[nodiscard]] virtual bool keep(std::string_view path) const;
    // A file of an earlier build of this platform that goes without a warning.
    [[nodiscard]] virtual bool earlier_own(std::string_view path, bool earlier) const;
    // After the layout is written: the executable and the platform's files around the layout.
    [[nodiscard]] virtual bool finish_layout(BuildResult& result, const WriteChanged& write, std::string& error);
    // Before a code base rebases the build (`rebase`) or the platform seals it: files a seal reads restored (`changed`: the build wrote a file).
    [[nodiscard]] virtual bool prepare_seal(bool rebase, bool changed, const std::vector<LayoutFile>& files, const BuildResult& result, std::string& error);
    // The seal: a signature over the written layout; `stage` names the stage it ran.
    [[nodiscard]] virtual bool seal(bool rebased, bool release, BuildResult& result, std::string& stage, std::string& error);
    // The package after the build's own check: the store's file (an APK); `stage` names the stage it ran.
    [[nodiscard]] virtual bool package(BuildResult& result, std::string& stage, std::string& error);
    // Validates the generated package and platform storage declarations after packaging; false fails the build.
    [[nodiscard]] virtual bool validate_package(const core::json::Value& settings, const AppSettings& app, const BuildResult& result, std::string& error) const;
    // What check_options chose for --install and --launch, kept in the build's result.
    [[nodiscard]] const DeviceChoice& chosen_device() const noexcept { return chosen_device_; }

protected:
    DeviceChoice chosen_device_;
    ExportInput in_;
    const Exporter* exporter_ = nullptr;
    friend class Exporter;
};

// A platform `jage build --platform <name>` builds for: its traits and its job.
class Exporter {
public:
    virtual ~Exporter() = default;
    [[nodiscard]] virtual std::string_view name() const = 0;          // --platform, runtime.json's platform
    [[nodiscard]] virtual std::string_view display_name() const = 0;  // "macOS"
    [[nodiscard]] virtual std::string_view family() const = 0;        // desktop, mobile or console
    [[nodiscard]] virtual bool server() const;                        // whether its server builds exist
    [[nodiscard]] virtual std::span<const ExporterOption> options() const;
    [[nodiscard]] virtual RefusedOptions refused() const;
    // The shader census of a client built on `host` (a platform name): played there, retargeted, or refused.
    [[nodiscard]] virtual CensusTraits census(std::string_view host) const;
    // A build on its own system takes the host's notices (core::game_notices); false: always the runtime's catalogue.
    [[nodiscard]] virtual bool host_notices() const;
    // Why NativeAOT cannot compile its client C# on `host` and the host that can; empty: it can.
    [[nodiscard]] virtual std::string csharp_refused(std::string_view host) const;
    // What this machine or the runtime at `runtime` lacks to link its client C#, looked for before a build writes anything; empty: nothing.
    [[nodiscard]] virtual std::string csharp_lacks(std::string_view runtime) const;
    // Its runtime carries no C#: the game compiles against this engine's Jage.Runtime.
    [[nodiscard]] virtual bool csharp_from_engine() const;
    // The NativeAOT library's file name extension and its symbols', and the library's path in the layout.
    [[nodiscard]] virtual std::string_view library_extension() const;
    [[nodiscard]] virtual std::string_view symbols_extension() const;
    [[nodiscard]] virtual std::string native_game_file() const;
    // The generated NativeAOT project's additions; `aot` is runtime.json's.
    [[nodiscard]] virtual bool native_target(const NativeGame& game, const core::json::Value& aot, NativeTarget& out, std::string& error) const;
    // The patch rules `jage build --base` applies without --store.
    [[nodiscard]] virtual Store default_store() const;
    // Platform save limits enforced at build time (external port providers override this in their own repository).
    [[nodiscard]] virtual StoragePolicy storage_policy() const;
    // A package file `jage verify` checks as the device reads it.
    [[nodiscard]] virtual bool verifies(std::string_view path) const;
    [[nodiscard]] virtual bool verify(std::string_view path, std::string_view public_key, VerifyReport& out, std::string& error) const;
    // Project settings this platform reads (player.<field> of project.json), checked when they are read; the default it derives for one left unset.
    [[nodiscard]] virtual bool check_settings(const AppSettings& settings, std::string& error) const;
    [[nodiscard]] virtual std::string derived_setting(std::string_view field, const AppSettings& settings) const;
    // A layout this platform writes below a folder of --out (an earlier name's bundle): its layout folder, else empty.
    [[nodiscard]] virtual std::string earlier_layout(std::string_view folder, const platform::FileInfo& entry) const;
    // A file around an earlier build's layout that goes with it without a warning (a bundle's Info.plist).
    [[nodiscard]] virtual bool earlier_packaging(std::string_view earlier, std::string_view out, std::string_view path) const;
    // A code base rebases a build: refused before anything changes, the platform's packaging finished after; `seal_follows`: the build's own seal comes next.
    [[nodiscard]] virtual bool check_rebase(std::string_view layout, std::string& error) const;
    [[nodiscard]] virtual bool rebased(std::string_view layout, std::string_view build_id, bool seal_follows, std::vector<std::string>& warnings, std::string& error) const;
    // The build machine's tools its builds need, for its export package's manifest; `runtime` is its runtime folder's runtime.json.
    [[nodiscard]] virtual std::vector<HostTool> host_tools(const core::json::Value& runtime) const;
    // jage doctor: this machine's findings for building the platform here, each id a name of the exporter's own; false: it has no such check.
    [[nodiscard]] virtual bool probe_host(const core::json::Value& runtime, std::vector<core::Finding>& findings) const;
    // After the build's report: whether its options install or start the built app, and that step; `exit_code` is the started app's.
    [[nodiscard]] virtual bool launches(const BuildOptions& options) const;
    // `json`: the step's lines and the app's output go to stderr and what it did into `report`, for the command's one JSON document.
    [[nodiscard]] virtual bool launch(const BuildOptions& options, const BuildResult& result, bool json, core::json::Object& report, int& exit_code, std::string& error) const;
    // One build's job.
    [[nodiscard]] std::unique_ptr<ExportJob> start(const ExportInput& input) const;

protected:
    [[nodiscard]] virtual std::unique_ptr<ExportJob> make_job() const;
};

// The registry: the in-tree exporters (macos, windows, linux, android, ios) first, then every registered one by name.
[[nodiscard]] std::vector<const Exporter*> exporters();
[[nodiscard]] const Exporter* find_exporter(std::string_view name);
// Where a client for `exporter`'s platform draws no light cookie and no IES profile: "WebGPU, WebGL", "OpenGL ES"; empty: nowhere.
[[nodiscard]] std::string plain_lamp_targets(const Exporter& exporter, const core::json::Value& project_settings);
// Whether a client of it ships its C# as IL on its runtime's CoreCLR (--development --coreclr), which builds on every host.
[[nodiscard]] bool ships_il_client(const Exporter& exporter);
// Why a client with C# compiled to native code cannot be built on `host`, with every way that can; empty: it can.
[[nodiscard]] std::string native_client_refused(const Exporter& exporter, std::string_view host);
// Registers an exporter that is not built in (an external platform's, a module's, a test's); false where its name is taken.
[[nodiscard]] bool register_exporter(const Exporter& exporter);
void unregister_exporter(std::string_view name);
// The registration an exporter's source file makes at start-up, as JAGE_COMMAND does for a command.
struct ExporterRegistration {
    explicit ExporterRegistration(const Exporter& exporter) noexcept;
};
// "macos, windows, linux, android, ios or web": the names of the exporters, for errors and usage.
[[nodiscard]] std::string exporter_names(std::string_view last_join = " or ");
// Every exporter with its options, one line each, for `jage build --help`.
[[nodiscard]] std::string exporter_usage();

// A built layout that is not the build folder itself: an application bundle's Contents/Resources, an APK's assets (manual 28).
struct LayoutForm {
    std::string (*direct)(std::string_view dir);                         // the layout at its fixed place below a build folder, empty: none
    std::string (*search)(std::string_view dir);                         // a layout found by a listing of the folder, empty: none
    std::string (*container)(std::string_view layout);                   // the bundle or unpacked package the layout is the folder of
    std::string_view code_step;                                          // the parent step a listed code file takes: ../MacOS/, ../lib/<abi>/
    bool (*step_allowed)(std::string_view layout);                       // whether that step leads anywhere from this layout
    std::string (*package_file)(std::string_view layout, std::string_view listed);  // a listed file inside an installed package, else empty
    std::string (*player_layout)(std::string_view executable_directory);  // the layout of a player whose executable lies here, else empty
    bool loads_by_path = false;  // a library of its installed package loads by its path there (iOS), else by its file name (Android)
};
// The forms of the in-tree platforms.
[[nodiscard]] std::span<const LayoutForm> layout_forms() noexcept;

}  // namespace jage::build

#define JAGE_EXPORTER_CONCAT2(a, b) a##b
#define JAGE_EXPORTER_CONCAT(a, b) JAGE_EXPORTER_CONCAT2(a, b)
// Registers `exporter` (an object of static storage) when the program starts.
#define JAGE_EXPORTER(exporter) static const ::jage::build::ExporterRegistration JAGE_EXPORTER_CONCAT(jage_exporter_, __LINE__){exporter}
