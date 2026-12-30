#pragma once
// jage build's shader census: the runs that ask the game's shaders, the pack entries they make and the check of a built folder (manual 28, "Precompiled shaders").
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/glyph_list.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/thread.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"

#include "jage/build/build.hpp"
#include "jage/build/exporter.hpp"

namespace jage::scene { class Project; }

namespace jage::build::detail {


struct CensusRun {
    std::string scene;  // empty: the boot scenes
    std::string tier;   // empty: the profile's
    std::string input;  // an input script, absolute
    std::uint64_t frames = 3;
    std::vector<std::string> arguments;  // the game's own command line
    bool test_scene = false;  // the engine's renderer test scene in place of the scenes (jage play --test-scene)
};

struct CensusRequest {
    std::string status;  // ok or failed, as the census answered it
    std::string line;    // the request line
    std::vector<std::string> aliases{};  // different requests for identical compiled bytes
    void add(const std::string& answer, const std::string& request);
};

struct ShaderEntry {
    std::string path;  // cache/shaders/<key>.bin
    std::vector<std::uint8_t> bytes;
};

// Shipped non-boot, non-persistent scenes before the project selects automatic runs.
[[nodiscard]] std::vector<std::string> census_other_scenes(const scene::Project& project, bool development);
bool census_runs(const core::json::Value* spec, std::string_view project, const std::vector<std::string>& other_scenes, const std::vector<std::string>& presets, std::vector<CensusRun>& runs,
                 std::vector<std::vector<std::string>>& keywords, std::string& error, std::vector<std::string>* flipped_materials = nullptr);
// The runs, keyword sets, and explicit flipped materials as text, for the census key.
[[nodiscard]] std::string census_text(const std::vector<CensusRun>& runs, const std::vector<std::vector<std::string>>& keywords, std::span<const std::string> flipped_materials = {});

// None: the platform's player draws nothing and ships no shader pack. Retarget: the exporter's census plays on this machine's device and its
// requests are compiled for the exporter's target (an Android client's SPIR-V; manual 28, "Precompiled shaders").
enum class CensusPlan : std::uint8_t { None, Play, Retarget };
// What a client build does about shaders. `graphics` is runtime.json's ("none" where the player draws nothing), `device` whether this machine has a
// native graphics device. False with the reason where the census cannot run: a client whose census plays on its own system built elsewhere, or no device.
bool census_plan(std::string_view platform, const CensusTraits& traits, std::string_view graphics, std::string_view host, bool device, CensusPlan& plan, std::string& error);
// A retargeting exporter's shader target and device limits by their names; false names an unknown one.
bool retarget_of(const CensusTraits& traits, shaders::Target& target, rhi::TargetLimits& limits, std::string& error);
// The pipeline formats a retargeted list takes for the target devices' frames: RGBA8 for BGRA8 within vulkan-core, whose surfaces offer no BGRA8.
[[nodiscard]] std::span<const std::pair<rhi::Format, rhi::Format>> frame_formats(rhi::TargetLimits limits) noexcept;
// "a" or "an" before a platform's name.
[[nodiscard]] std::string_view article(std::string_view name) noexcept;
[[nodiscard]] bool graphics_device_present();
// Whether the engine's tables hold the device `name` for this system (manual 08, "Device tables"); false names those they hold.
bool census_table(std::string_view name, std::string& error);

// Parses build.max_pipelines_per_tier (default kDefaultMaxPipelinesPerTier); false on invalid type or value < 1.
bool parse_max_pipelines_per_tier(const core::json::Value* build_settings, std::uint64_t& out, std::string& error);
// Fails when any tier's distinct pipeline count exceeds `ceiling`, naming the tier, count, bytes and setting, and with `lists` (run_census) its largest groups and its list.
bool check_tier_pipeline_ceiling(const std::vector<TierPipelineCount>& tiers, std::uint64_t ceiling, std::string& error, std::string_view lists = {});
// The groups of a census's forms (Renderer::CensusForm, a line each with tabs between), the largest first: "Lit, opaque, under decals" and how many.
[[nodiscard]] std::vector<std::pair<std::string, std::uint64_t>> pipeline_groups(std::string_view forms);
// Where run_census writes a tier's whole list.
[[nodiscard]] std::string tier_list_file(std::string_view lists, std::string_view tier);

// The longest step of the census's or the check's children: how long it ran until the next began (manual 28, "Precompiled shaders").
struct ChildSteps {
    std::int64_t longest_ms = 0;
    std::string longest;
    std::size_t players = 0;  // how many of them played side by side after the first, 0 without a second
    std::string sets;  // a census: what its first run says about the sets it left out, one line
};
inline constexpr std::int64_t kDefaultChildStallMs = 300'000;
// How long a census or check child may go without a step before it is ended: JAGE_BUILD_STALL_SECONDS (1 to 3600), else 300 s.
[[nodiscard]] std::int64_t child_stall_ms();

// Players side by side: a quarter of `threads`, three at most, never more than `runs` nor than half of `memory_bytes` holds at `peak_bytes` each; 1 at least, and 1 where either is unknown (0).
inline constexpr std::size_t kMostCensusPlayers = 3;
[[nodiscard]] std::size_t census_players(std::size_t runs, std::uint64_t peak_bytes, std::uint64_t memory_bytes, std::size_t threads) noexcept;
// The same with the memory and the CPUs this process may use, its container's limits included (platform::memory_allowance, usable_threads).
[[nodiscard]] std::size_t census_players(std::size_t runs, std::uint64_t peak_bytes) noexcept;

// "24.0 GiB of memory (its container's limit, the machine has 122.5 GiB) and 8 of 24 CPUs": what census_players counts with, for the build's output.
[[nodiscard]] std::string allowance_text(const platform::MemoryAllowance& memory, const platform::CpuAllowance& cpus);

// The graphics pipelines the engine's package brings as proven, beside its compiled shaders, or the file JAGE_PROVEN_PIPELINES names; empty without one.
std::string engine_made_pipelines();
// Plays every run in a `jage play` of the project with the game's code and collects each request by key; the runs compile into `cache`, never the user's: the first alone, the others census_players() at a time. `limits` is the target's: the run's device offers no more.
// A run without a step for child_stall_ms() is ended and fails the census naming it; a failed run's record is kept in <project>/cache/build/census-failed. A graphics pipeline of engine_made_pipelines() is not made again; `made` takes every graphics pipeline the runs' devices made or found there (rhi::made_graphics_pipelines). A run whose materials ask for more than `ceiling` pipelines (0: any) ends before it compiles a shader for them, and the error names the largest groups; each tier's list goes to tier_list_file(lists, tier).
bool run_census(std::string_view project, std::string_view profile, const std::vector<std::string>& assemblies, const std::vector<std::string>& modules, const std::vector<CensusRun>& runs,
                std::string_view cache, std::map<std::string, CensusRequest>& requests, std::vector<std::uint8_t>& pipelines, std::string& error,
                rhi::TargetLimits limits = rhi::TargetLimits::None, std::string_view family = {}, std::vector<assets::GlyphUse>* glyphs = nullptr,
                std::vector<TierPipelineCount>* tier_pipelines = nullptr, ChildSteps* steps = nullptr,
                std::span<const std::string> left_out = {}, shaders::MadePipelines* made = nullptr, bool list_only = false, std::string_view table = {},
                std::uint64_t ceiling = 0, std::string_view lists = {});
// Compiles every request in this process through `cache` into its pack entry, sorted by path. A key other than the census's is an error; so is a shader that does not compile, except in a development build, which ships it as a failed entry and warns.
// With `libraries`, each compiled shader's entry holds the native library the exporter's step made from it (Metal libraries, cached under `cache`).
bool census_entries(const std::map<std::string, CensusRequest>& requests, std::string_view project, std::string_view cache, bool development, std::vector<ShaderEntry>& entries,
                    std::vector<std::string>& warnings, std::string& error, const StageLibraries* libraries = nullptr,
                    std::vector<std::uint8_t>* key_inputs = nullptr, std::string_view census_cache = {},
                    std::vector<std::uint8_t>* request_index = nullptr);
// One shader form of a census pass: its target and where the pack keeps its pipeline list (manual 28, "Android").
struct CensusForm {
    shaders::Target target = shaders::Target::Spirv;
    std::string list_path;
};
// The GL pass's forms: glsl-es when the classes hold gl31 or gl30, glsl-es-indexed when they hold gl32, in that order.
[[nodiscard]] std::vector<CensusForm> gles_census_forms(const rhi::GraphicsPacks& packs);
// What one form made of a census: its pipeline list and how many of the pack's entries are its own.
struct FormOutput {
    std::vector<std::uint8_t> pipelines;
    std::uint64_t entries = 0;
};
// Every form retargets the census's requests and its untouched list into its own; one census_entries call compiles the forms' merged requests.
// The census's own requests compile through `census_cache` (empty: `cache`), the folder its runs compiled into; the forms through `cache`.
bool form_entries(const std::map<std::string, CensusRequest>& requests, std::span<const std::uint8_t> pipelines, std::span<const CensusForm> forms, rhi::TargetLimits limits,
                  std::string_view project, std::string_view cache, bool development, std::vector<FormOutput>& out, std::vector<ShaderEntry>& entries, std::vector<std::string>& warnings,
                  std::string& error, const StageLibraries* libraries = nullptr, std::vector<std::uint8_t>* key_inputs = nullptr, std::string_view census_cache = {},
                   std::vector<std::uint8_t>* request_index = nullptr);
// The census's pipeline list kept beside the shader cache: read, and a list of this engine's format (else the census runs again).
[[nodiscard]] bool read_census_pipeline_list(const std::string& file, std::vector<std::uint8_t>& out);
// The census's requests for `target`: each compiled through `cache` under its key there, and what the pipeline list needs of it by its census key.
// The requests as the census asked them compile through `census_cache` (empty: `cache`).
bool retarget_requests(const std::map<std::string, CensusRequest>& requests, std::string_view project, std::string_view cache, shaders::Target target,
                       std::map<std::string, CensusRequest>& out, std::map<std::uint64_t, rhi::RetargetedShader>& listed, std::string& error, std::string_view census_cache = {});
// Plays every run with the build's own player (`executable`, a home of its own), the first alone, the others census_players() at a time at its peak, which ends each by asking the whole census; the request lines its pack missed. A failed run leaves that home (its player log) and run.txt (exit, signal, peak resident) in `keep`.
// `peak_resident` takes the largest resident set of the player over the runs it played, a failed one included; `memory_bytes` stands in for the memory this process may use. The player makes no graphics pipeline of `proven`, a file of shaders::write_made_pipelines, and keeps the others in this user's pipeline cache.
bool check_built(std::string_view executable, const std::vector<CensusRun>& runs, std::vector<std::string>& misses, std::string& error, std::string_view keep = {},
                 std::uint64_t* peak_resident = nullptr, ChildSteps* steps = nullptr, std::optional<std::uint64_t> memory_bytes = {}, std::string_view proven = {});

}  // namespace jage::build::detail
