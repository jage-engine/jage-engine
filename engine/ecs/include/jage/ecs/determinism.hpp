#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"

namespace jage::ecs {

// The editor supplies the saved-project check without bringing project readers into the server.
using WorldAuditCommand = int (*)(std::span<const std::string_view> args);
void set_world_audit_command(WorldAuditCommand fn) noexcept;

// Determinism harness: compares per-step world hashes across worker counts and processes.

// A running scenario: the systems of one step, built over the world the scenario set up.
class ScenarioRun {
public:
    virtual ~ScenarioRun() = default;
    // main thread, at the start of a step (the world's tick has advanced already)
    virtual void before_step(World& w, std::uint64_t step) = 0;
    [[nodiscard]] virtual std::span<SystemDesc> systems() JAGE_LIFETIMEBOUND = 0;
};

struct Scenario {
    std::string_view name;
    std::string_view summary;
    // builds the start state into the empty world `w` from the seed; returns the run that steps it
    std::unique_ptr<ScenarioRun> (*create)(World& w, std::uint64_t seed, std::size_t entities) = nullptr;
};
struct ScenarioRegistration { explicit ScenarioRegistration(const Scenario& s) noexcept; };
[[nodiscard]] std::span<const Scenario> scenarios() noexcept;  // sorted by name
[[nodiscard]] const Scenario* find_scenario(std::string_view name) noexcept;

struct ScenarioOptions {
    std::uint64_t seed = 1;
    std::size_t entities = 2000;
    std::uint64_t steps = 100;
    unsigned workers = 0;  // job workers including the main thread; 0: one per hardware thread
    PhaseExecution execution = PhaseExecution::Auto;  // how the world runs its phases (World::set_phase_execution)
};

// One step: advance the tick, before_step, the systems as one phase, playback.
void step_world(World& w, ScenarioRun& run, std::uint64_t step);

// Returns the world hash after the setup (index 0) and after every step.
[[nodiscard]] std::vector<std::uint64_t> run_scenario(const Scenario& s, const ScenarioOptions& o, unsigned* workers_used = nullptr);

// Parts after the setup (step 0) or, for step k, after before_step, each system and the playback.
struct LocateEntry {
    std::string stage;  // "setup", "before-step", a system name, "playback"
    std::string part;   // a WorldHashPart name
    std::uint64_t hash = 0;
};
[[nodiscard]] std::vector<LocateEntry> locate_step(const Scenario& s, const ScenarioOptions& o, std::uint64_t step, unsigned* workers_used = nullptr);

struct DeterminismOptions {
    ScenarioOptions scenario;                      // its `workers` is ignored
    std::vector<unsigned> workers{1, 2, 4, 8, 0};  // one run per entry with every phase on the pool, 0: one worker per hardware thread
    bool inline_run = true;                        // one more run with every phase inline on a pool of one worker per hardware thread
// Program and leading arguments reaching the `world` command; empty: one process.
    std::vector<std::string> second_process;
};

struct DeterminismReport {
    bool identical = false;
    std::vector<std::string> runs;  // one label per compared run, the reference first
// set when a run could not complete (busy pool, Error diagnostics, second process failed)
    std::string error;
    std::uint64_t final_hash = 0;   // the reference run's world hash after the last step, also when the second process failed
    // the first difference: the runs, the step, and where in that step
    std::string reference, diverging;
    std::uint64_t step = 0;
    std::string system;     // the stage after which the state first differs ("setup", "before-step", a system, "playback"; "not reproduced" when the replay agrees)
    std::string component;  // the first differing part: a component type, "entities", "layout", "commands" or "tick"
};
// Main thread, job pool idle (jobs::outstanding() == 0): the runs stop and restart the pool.
[[nodiscard]] DeterminismReport check_determinism(const Scenario& s, const DeterminismOptions& o);

// Hex text of a hash, "0x" and 16 digits.
[[nodiscard]] std::string hash_text(std::uint64_t h);

}  // namespace jage::ecs
