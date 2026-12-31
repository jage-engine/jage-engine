#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/sim/sim.hpp"

namespace jage::sim {

// Record and replay of simulation runs; files, formats and rules: manual chapter 17, "Record and replay".


constexpr std::uint32_t kRunLogFormat = 1;
constexpr std::uint64_t kRunLogChecksumSeed = 0x474F4C524547414AULL;  // "JAGERLOG" reversed
constexpr std::size_t kRunLogHeaderBytes = 64;
constexpr std::uint32_t kRunManifestVersion = 1;

class RunLog {
public:
    [[nodiscard]] static std::unique_ptr<RunLog> open(std::vector<std::uint8_t> bytes, std::string& error);
    [[nodiscard]] std::uint32_t base_hz() const noexcept { return base_hz_; }
    [[nodiscard]] std::uint64_t first_step() const noexcept { return first_; }
    [[nodiscard]] std::uint64_t last_step() const noexcept { return first_ + steps_; }
    [[nodiscard]] std::uint32_t hash_every() const noexcept { return hash_every_; }
    [[nodiscard]] std::size_t input_steps() const noexcept { return inputs_.size(); }
    // The recorded world hash after `step`; false when the step has none (outside the run or not an n-th step).
    [[nodiscard]] bool hash_at(std::uint64_t step, std::uint64_t& hash) const noexcept;
    // The inputs of `step` (empty when it had none).
    [[nodiscard]] std::span<const std::uint8_t> inputs_at(std::uint64_t step) const noexcept JAGE_LIFETIMEBOUND;
    // Steps with inputs, ascending.
    [[nodiscard]] std::vector<std::uint64_t> input_step_list() const;
    // Replaces the world's pending commands with the inputs of an entry (checked when the log was opened).
    [[nodiscard]] bool apply(ecs::World& w, std::span<const std::uint8_t> entry, std::string& error) const { return reader_.apply(w, entry, error); }
    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept JAGE_LIFETIMEBOUND { return bytes_; }
private:
    struct Input { std::uint64_t step; std::size_t offset, size; };
    std::vector<std::uint8_t> bytes_;
    std::uint32_t base_hz_ = 0, hash_every_ = 1;
    std::uint64_t first_ = 0, steps_ = 0;
    std::size_t hashes_at_ = 0;
    std::vector<Input> inputs_;
    ecs::CommandLogReader reader_;
};


struct ModuleRef {
    std::string name, version, commit;
    friend bool operator==(const ModuleRef&, const ModuleRef&) = default;
};
struct SystemRef {
    std::string name, subsystem, group;
    std::uint32_t hz = 0, phase = 0;
    std::int32_t order = 0;
    bool main = false;
    friend bool operator==(const SystemRef&, const SystemRef&) = default;
};
[[nodiscard]] std::vector<SystemRef> system_refs(const Simulation& sim);

struct KeyframeRef {
    std::uint64_t step = 0;
    std::string file;              // relative to the recording: keyframes/<step, 12 digits>.jagesnap
    std::uint64_t bytes = 0;
    std::uint64_t xxh64 = 0;       // of the file's bytes (seed 0)
    std::uint64_t world_hash = 0;  // ecs::world_hash of the keyframe's world
};

using RunSettings = std::map<std::string, std::string, std::less<>>;
struct RunSettingsSource {
    const RunSettings* (*current)() = nullptr;
    void (*restore)(const RunSettings*) = nullptr;
};
void set_run_settings_source(RunSettingsSource source);

struct RunManifest {
    std::map<std::uint64_t, RunSettings> settings;
    // the build that recorded
    std::string engine_version, engine_commit, profile, platform, compiler;
    std::vector<ModuleRef> modules;
    // what ran: a scenario of the registry (empty: a host's own systems, play mode; replayed by attaching to them)
    std::string scenario;
    std::uint64_t seed = 0, entities = 0;
    core::json::Value params;  // the scenario's parameter set, an object ({} without one)
    std::uint64_t scenario_hash = 0;
    std::vector<DatasetRef> scenario_datasets;  // ScenarioData::datasets
    std::vector<DatasetRef> host_datasets;      // RecordOptions::datasets
    std::vector<SystemRef> systems;             // the Simulation's systems when the recording started
    std::string host;
    // the clock and the run
    std::uint32_t base_hz = kDefaultBaseHz;
    std::int64_t epoch_ns = 0;
    std::uint64_t first_step = 0, last_step = 0;
    // the section "recording", not part of the run's identity: how the recording ran (no hash depends on it)
    std::uint32_t workers = 0;     // job workers of the recording
    std::string execution;         // phase execution of the recording: auto, inline or parallel
    std::uint32_t hash_every = 1;
    std::uint64_t keyframe_every = 0;
    // the files
    std::string log_file;
    std::uint64_t log_bytes = 0, log_xxh64 = 0, input_steps = 0;
    std::vector<KeyframeRef> keyframes;
    std::uint64_t start_hash = 0, final_hash = 0;  // world hashes at first_step and last_step
};
// The manifest as JSON (core::json::write: the same manifest gives the same bytes). 64-bit seeds and hashes are texts.
[[nodiscard]] std::string manifest_json(const RunManifest& m);
[[nodiscard]] bool parse_manifest(std::string_view text, RunManifest& out, std::string& error);

// A recording in memory: the manifest, the log's bytes and the keyframes in the manifest's order.
struct Recording {
    RunManifest manifest;
    std::vector<std::uint8_t> log;
    std::vector<std::shared_ptr<const ecs::Snapshot>> keyframes;
};
[[nodiscard]] bool write_recording(std::string_view dir, const Recording& r, std::string& error);
// Reads a recording written by write_recording (Replay::open checks it against its manifest).
[[nodiscard]] bool read_recording(std::string_view dir, Recording& out, std::string& error);


struct RecordOptions {
    std::uint64_t keyframe_every = 10'000;  // base steps between keyframes after the start; 0: start and end only
    std::uint32_t hash_every = 1;           // the world hash of every n-th step goes into the log (1: every step)
    std::vector<DatasetRef> datasets;       // datasets the host read besides the scenario's (dataset_from_file)
    std::string host;                       // the RunHost that rebuilds the systems of a run without a scenario
};

struct RecordStats {
    std::uint64_t steps = 0, input_steps = 0, input_bytes = 0, hashes = 0, keyframes = 0, keyframe_bytes = 0;
};

class Recorder final : public StepObserver {
public:
    [[nodiscard]] static std::unique_ptr<Recorder> start(Simulation& sim, const ScenarioData* scenario, const RecordOptions& o, std::string& error);
    ~Recorder() override;
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;
    [[nodiscard]] bool finish(Recording& out, std::string& error);
    [[nodiscard]] bool recording() const noexcept { return sim_ != nullptr; }
    [[nodiscard]] std::uint64_t first_step() const noexcept { return manifest_.first_step; }
    [[nodiscard]] const RecordStats& stats() const noexcept JAGE_LIFETIMEBOUND { return stats_; }
    void before_step(Simulation& sim, std::uint64_t step) override;
    void after_step(Simulation& sim, std::uint64_t step) override;
private:
    Recorder() = default;
    bool keyframe(std::string& error);
    Simulation* sim_ = nullptr;
    const ScenarioData* scenario_ = nullptr;
    RunManifest manifest_;
    RecordOptions options_;
    ecs::CommandLogWriter writer_;
    std::vector<std::uint64_t> hashes_;
    std::vector<std::uint8_t> inputs_, entry_;
    std::uint64_t last_input_step_ = 0;
    std::vector<std::shared_ptr<const ecs::Snapshot>> keyframes_;
    std::string failed_;
    RecordStats stats_;
};


struct VersionDifference {
    std::string what, recorded, current;
};
// The first checked step whose world hash differs from the recorded one (step 0: none).
struct Divergence {
    std::uint64_t step = 0, recorded = 0, replayed = 0;
};
struct ReplayOptions {
    bool strict = false;                // build and attach refuse a recording with version differences
    bool stop_on_divergence = true;     // the drivers stop (and pause) at the first diverging step
    const std::vector<DatasetRef>* host_datasets = nullptr;
};

class Replay final : public StepObserver {
public:
    [[nodiscard]] static std::unique_ptr<Replay> open(Recording r, const ReplayOptions& o, std::string& error);
    ~Replay() override;
    Replay(const Replay&) = delete;
    Replay& operator=(const Replay&) = delete;
    [[nodiscard]] const RunManifest& manifest() const noexcept JAGE_LIFETIMEBOUND { return rec_.manifest; }
    [[nodiscard]] const RunLog& log() const noexcept JAGE_LIFETIMEBOUND { return *log_; }
    // Engine, modules and build at open; the scenario's datasets after build or attach.
    [[nodiscard]] const std::vector<VersionDifference>& differences() const noexcept JAGE_LIFETIMEBOUND { return differences_; }
    [[nodiscard]] bool build(std::string& error);
    [[nodiscard]] bool attach(Simulation& sim, ScenarioData* scenario, std::string& error);
    [[nodiscard]] ecs::World* world() noexcept { return sim_ != nullptr ? &sim_->world() : nullptr; }
    [[nodiscard]] Simulation* simulation() noexcept { return sim_; }
    [[nodiscard]] const Simulation* simulation() const noexcept { return sim_; }
    [[nodiscard]] ScenarioData* scenario() noexcept { return scenario_; }
    [[nodiscard]] bool seek(std::uint64_t step, std::string& error);
    // Runs to the last recorded step (stops early at a divergence under stop_on_divergence); returns the steps run.
    std::uint64_t run_to_end();
    [[nodiscard]] std::uint64_t first_step() const noexcept { return rec_.manifest.first_step; }
    [[nodiscard]] std::uint64_t last_step() const noexcept { return rec_.manifest.last_step; }
    [[nodiscard]] const Divergence& divergence() const noexcept JAGE_LIFETIMEBOUND { return divergence_; }
    [[nodiscard]] bool diverged() const noexcept { return divergence_.step != 0; }
    [[nodiscard]] std::uint64_t checked_steps() const noexcept { return checked_; }       // hashes that matched
    [[nodiscard]] std::uint64_t applied_inputs() const noexcept { return applied_; }      // steps whose inputs were applied
    [[nodiscard]] std::uint64_t dropped_host_records() const noexcept { return dropped_; } // records a host made during the replay
    void before_step(Simulation& sim, std::uint64_t step) override;
    void after_step(Simulation& sim, std::uint64_t step) override;
private:
    Replay() = default;
    bool start(std::string& error);
    void compare_datasets();
    Recording rec_;
    ReplayOptions options_;
    std::unique_ptr<RunLog> log_;
    std::vector<VersionDifference> differences_;
    // a built run owns its world, Simulation and scenario (destroyed in this order: scenario, Simulation, world)
    std::unique_ptr<ecs::World> own_world_;
    std::unique_ptr<Simulation> own_sim_;
    std::unique_ptr<ScenarioData> own_scenario_;
    Simulation* sim_ = nullptr;
    ScenarioData* scenario_ = nullptr;
    Divergence divergence_;
    std::uint64_t checked_ = 0, applied_ = 0, dropped_ = 0;
    static constexpr std::uint64_t kNotRestored = ~std::uint64_t{0} - 1;
    std::uint64_t restored_at_ = kNotRestored;
    std::size_t restored_pending_ = 0;
    void apply_trailing(Simulation& sim);
    bool settings_active_ = false;
    void restore_settings(std::uint64_t step);
    void mark_restored(std::uint64_t step);
};

// The version differences of a manifest against this build (engine, modules, profile, platform, compiler).
[[nodiscard]] std::vector<VersionDifference> compare_build(const RunManifest& m);

[[nodiscard]] bool record_input(ecs::World& w, const core::json::Value& input, std::string& error);

[[nodiscard]] bool dataset_from_file(std::string_view id, std::string_view version, std::string_view licence, std::string_view file, DatasetRef& out,
                                     std::string& error);

struct RunHost {
    std::string_view name, summary;
    std::unique_ptr<ScenarioData> (*build)(Simulation& sim, ecs::World& w, std::string& error) = nullptr;
};
struct RunHostRegistration { explicit RunHostRegistration(const RunHost& h) noexcept; };
// Binds the project `jage run --project` names (the script services register theirs at static initialisation); null when none is.
using RunProjectBinder = void (*)(std::string_view folder);
void set_run_project_binder(RunProjectBinder binder) noexcept;
[[nodiscard]] RunProjectBinder run_project_binder() noexcept;
[[nodiscard]] const RunHost* find_run_host(std::string_view name) noexcept;

struct ScenarioRecording {
    std::string scenario;
    std::uint64_t seed = 1, entities = 1000, steps = 1000;
    std::uint32_t hz = 0;  // 0: the scenario's own base rate
    std::int64_t epoch_ns = 0;
    core::json::Value params;  // the scenario's parameter set (null: none)
    ecs::PhaseExecution execution = ecs::PhaseExecution::Auto;
    RecordOptions options;
    std::vector<std::pair<std::uint64_t, core::json::Value>> inputs;  // (the step that applies it, at least 1; the input)
};
[[nodiscard]] bool record_scenario(const ScenarioRecording& request, Recording& out, std::string& error);

}  // namespace jage::sim
