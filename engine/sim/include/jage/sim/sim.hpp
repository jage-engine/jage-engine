#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/schema/schema.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::sim {

constexpr std::int64_t kNanosecondsPerSecond = 1'000'000'000;
// The nanoseconds of frame n (from 1) at hz frames a second: n frames sum to floor(n 10^9 / hz), the time of step n at hz.
[[nodiscard]] constexpr std::int64_t nth_frame_ns(std::uint64_t n, std::uint64_t hz) noexcept {
    if (n == 0 || hz == 0) return 0;
    const auto at = [hz](std::uint64_t k) { return static_cast<std::int64_t>((k / hz) * 1'000'000'000u + ((k % hz) * 1'000'000'000u) / hz); };
    return at(n) - at(n - 1);
}
constexpr std::uint32_t kDefaultBaseHz = 30;    // 30 Hz by default, games and modules choose theirs
// The base rate of the project this process runs (its time.base_rate_hz, set by scene::load_project; 0: it names none).
[[nodiscard]] std::uint32_t project_base_hz(std::uint32_t otherwise = kDefaultBaseHz) noexcept;
void set_project_base_hz(std::uint32_t hz) noexcept;
constexpr std::uint32_t kMaxBaseHz = 1'000'000;  // one microsecond per step
constexpr std::uint32_t kMaxScale = 1'000'000;   // numerator and denominator of the time scale
// The steps of an hz clock whose times floor(m 10^9 / hz) are at most elapsed_ns, for hz up to kMaxBaseHz.
[[nodiscard]] constexpr std::uint64_t steps_within(std::int64_t elapsed_ns, std::uint64_t hz) noexcept {
    if (elapsed_ns < 0 || hz == 0) return 0;
    const std::uint64_t x = static_cast<std::uint64_t>(elapsed_ns) + 1;  // floor(m 10^9 / hz) <= e  <=>  m 10^9 < (e + 1) hz
    return (x / 1'000'000'000u) * hz + ((x % 1'000'000'000u) * hz + 999'999'999u) / 1'000'000'000u - 1;
}

// POSIX UTC in int64 ns: utc(k) = epoch + floor(k * 10^9 / base_hz), valid until 2262-04-11.
struct Clock {
    std::uint32_t base_hz = kDefaultBaseHz;
    std::int64_t epoch_ns = 0;
    std::uint64_t step = 0;  // completed base steps

    [[nodiscard]] std::int64_t elapsed_ns(std::uint64_t k) const noexcept;  // floor(k * 10^9 / base_hz)
    [[nodiscard]] std::int64_t utc_ns(std::uint64_t k) const noexcept { return epoch_ns + elapsed_ns(k); }
    [[nodiscard]] std::int64_t now_ns() const noexcept { return utc_ns(step); }
    [[nodiscard]] std::uint64_t step_at_or_after(std::int64_t utc) const noexcept;
    [[nodiscard]] std::uint64_t steps_within(std::int64_t elapsed) const noexcept;
};

[[nodiscard]] std::string format_utc(std::int64_t utc_ns);
// "10", "0.25" (at most six decimals) or "1/4"; both parts 1 to kMaxScale after reducing.
[[nodiscard]] bool parse_scale(std::string_view text, std::uint32_t& num, std::uint32_t& den);
// "YYYY-MM-DDTHH:MM:SS[.f to fffffffff]Z" (space for T accepted); refuses leap seconds, overflow.
[[nodiscard]] bool parse_utc(std::string_view text, std::int64_t& utc_ns);

enum class Pace : std::uint8_t { RealTime = 0, Unbounded = 1 };
[[nodiscard]] std::string_view pace_name(Pace p) noexcept;  // "realtime", "unbounded"

// The real-time accumulator is host state and starts at zero after a restore.
struct TimeState {
    std::uint32_t base_hz = kDefaultBaseHz;
    std::int64_t epoch_ns = 0;
    std::uint64_t step = 0;
    Pace pace = Pace::RealTime;
    bool paused = false;
    std::uint32_t scale_num = 1;
    std::uint32_t scale_den = 1;
    std::uint64_t stop_at = 0;  // the step a run stops and pauses at, 0: none
    friend bool operator==(const TimeState&, const TimeState&) = default;
};
constexpr std::size_t kTimeStateBytes = 48;
// Little-endian, magic "SFTS", version 1, then the TimeState fields in order (manual 17).
[[nodiscard]] std::vector<std::uint8_t> encode_time_state(const TimeState& s);
[[nodiscard]] bool decode_time_state(std::span<const std::uint8_t> bytes, TimeState& out, std::string& error);

// Presentation runs once per frame() after the steps and only reads the world.
using Group = schema::SystemGroup;
[[nodiscard]] std::string_view group_name(Group g) noexcept;  // "simulation", "late-simulation", "presentation"

// Shared by an archetype. A zero period puts the group to sleep.
struct SimulationLod {
    std::uint32_t period = 0;
    std::uint32_t phase = 0;
    [[nodiscard]] constexpr bool valid() const noexcept { return phase < period || (period == 0 && phase == 0); }
    [[nodiscard]] constexpr bool due(std::uint64_t step) const noexcept {
        return period != 0 && step != 0 && (step - 1) % period == phase;
    }
    [[nodiscard]] constexpr ecs::SharedValue shared() const noexcept {
        return {core::fnv1a64("SimulationLod"), period | (static_cast<std::uint64_t>(phase) << 32)};
    }
    [[nodiscard]] static constexpr SimulationLod unpack(std::uint64_t bits) noexcept {
        return {static_cast<std::uint32_t>(bits), static_cast<std::uint32_t>(bits >> 32)};
    }
};

struct Tick {
    std::uint64_t step = 0;      // the base step running (1-based); in Presentation the last completed step
    std::uint64_t cycle = 0;     // this system's run index: (step - 1 - phase) / period, a pure function of the step
    std::uint32_t period = 1;    // base steps per run (base_hz / hz); 0 in Presentation
    double dt = 0;               // seconds per run: period / base_hz; Presentation: frame real seconds
    std::int64_t dt_ns = 0;      // the run's interval in nanoseconds: utc(step - 1 + period) - utc(step - 1)
    std::int64_t utc_ns = 0;     // simulated UTC at the start of the step (the state the system reads); Presentation: now
    double alpha = 0;            // Presentation: how far real time is between the last step and the next, in [0, 1)
    double elapsed = 0;          // simulated seconds since the epoch: step / base_hz; Presentation: (step + alpha) / base_hz (Unity's ElapsedTime); follow_step
};

struct System {
    std::string_view name;
    std::string_view subsystem = "sim";
    Group group = Group::Simulation;
    std::uint32_t hz = 0;     // 0: every base step; otherwise a divisor of the base rate (100 Hz base: 1, 10, 20, 50, 100)
    std::uint32_t phase = 0;  // base-step offset inside the period, 0 to period - 1 (spreads slow systems over steps)
    std::int32_t order = 0;   // inside the group: by order, then by registration
    ecs::Query* query = nullptr;
    std::vector<ecs::TypeId> writes;
    std::vector<ecs::TypeId> reads;
    void (*each)(ecs::World&, ecs::ChunkView&, const Tick&, void* user) = nullptr;
    void (*main)(ecs::World&, const Tick&, void* user) = nullptr;
    void* user = nullptr;
    void (*on_remove)(void* user) = nullptr;  // called once when removal applies (step end if deferred, or on destruction)
    bool (*should_run)(void* user) = nullptr;  // optional fast skip before flushing or opening a profiler zone
};
// The system a JAGE_SYSTEM declaration describes: name, subsystem, group, rate, phase, order, writes and reads. The caller sets the query, the function and the user data.
[[nodiscard]] System declared(const schema::SystemType& declaration);
[[nodiscard]] System declared(std::string_view declared_name);
// Prints the world hash after every step: the --hashes option of the sim and world commands.
[[nodiscard]] System hash_printer();

using SystemId = std::uint32_t;
constexpr SystemId kNoSystem = 0xFFFFFFFFu;

struct SystemInfo {
    std::string_view name, subsystem;
    Group group = Group::Simulation;
    std::uint32_t hz = 0, period = 1, phase = 0;
    std::int32_t order = 0;
    bool main = false;
    std::uint64_t runs = 0;  // runs since the Simulation was built (or restored)
    bool simulation_lod = false;
    std::uint64_t selected_rows = 0, skipped_rows = 0;  // chunk rows on the latest step
};

constexpr std::size_t kPacedSamples = 8192;

struct Pacing {
    std::int64_t max_frame_ns = 250'000'000;   // a longer frame is a hitch (debugger, load): counted and clamped to this
    std::int64_t step_budget_ns = 50'000'000;  // wall time one frame may spend stepping; at least one step always runs
    std::uint32_t max_steps_per_frame = 0;     // 0: no cap
};

struct FrameResult {
    std::uint32_t steps = 0;  // base steps this frame ran
    double alpha = 0;         // interpolation factor for presentation
    bool behind = false;      // the frame was clamped or the backlog was dropped: simulated time fell behind real time
    bool stopped = false;     // a stop point was reached (now paused)
};

struct PacedResult {
    std::uint64_t steps = 0;
    // p99 is exact up to kPacedSamples steps, then over a uniform reservoir of that size
    std::int64_t mean_late_ns = 0, p99_late_ns = 0, max_late_ns = 0;
    std::uint64_t slips = 0;  // steps more than Pacing::max_frame_ns late: the schedule was moved instead of catching up
    bool stopped = false;
};

struct Stats {
    std::uint64_t frames = 0, steps = 0;
    std::uint64_t dropped_steps = 0;   // backlog the spiral guard dropped in real-time frames
    std::uint64_t clamped_frames = 0;  // frames longer than Pacing::max_frame_ns
    double presentation_alpha = 1;    // the share delivered to the last picture, including an explicit present
};

class Simulation;

// A module's systems for every Simulation (the scene's transform system); the returned state lives as long as the Simulation.
using WorldSystems = std::shared_ptr<void> (*)(Simulation& sim);
void register_world_systems(WorldSystems attach);  // static initialisation only
// A module's work at the end of a host's frame, after the game's frame end (the scene composes LocalToWorld there).
using FrameComposer = void (*)(ecs::World& world);
void register_frame_composer(FrameComposer compose);  // static initialisation only
void compose_frame(ecs::World& world);                // every registered composer, in registration order

class StepObserver {
public:
    virtual ~StepObserver() = default;
    virtual void before_step(Simulation& sim, std::uint64_t step) = 0;
    virtual void after_step(Simulation& sim, std::uint64_t step) = 0;
};

class Simulation {
public:
    // A base rate of 0 or above kMaxBaseHz is an Error diagnostic and falls back to kDefaultBaseHz.
    explicit Simulation(ecs::World& world, std::uint32_t base_hz = kDefaultBaseHz, std::int64_t epoch_ns = 0);
    ~Simulation();
    Simulation(const Simulation&) = delete;
    Simulation& operator=(const Simulation&) = delete;

    // kNoSystem on invalid declaration or chunk-phase/cross-thread call; defers to step end when called from a stepping main-thread system.
    SystemId add(System s, std::string* error = nullptr);
    // Takes a system out of the schedule (a reloading script unit, chapter 22); its id stays taken. False when unknown or removed.
    bool remove(SystemId id);
    // True while run_step, run_presentation or predict is running on this simulation.
    [[nodiscard]] bool executing() const noexcept { return executing_.load(std::memory_order_acquire) != 0; }
    // True while a parallel chunk phase (ecs::run_systems) is running on this simulation.
    [[nodiscard]] bool in_chunk_phase() const noexcept { return in_chunk_phase_.load(std::memory_order_acquire); }
    // True while predict() is resimulating steps; watched event lists suppress entries only while this is set.
    [[nodiscard]] bool predicting() const noexcept { return predicting_.load(std::memory_order_acquire); }
    // False while a parallel chunk phase runs or another thread steps this simulation.
    [[nodiscard]] bool can_modify_schedule() const noexcept {
        if (in_chunk_phase_.load(std::memory_order_acquire)) return false;
        return executing_.load(std::memory_order_acquire) == 0 ||
               std::this_thread::get_id() == executing_thread_.load(std::memory_order_relaxed);
    }
    // The caller's systems; the registered world systems run too but are not listed.
    [[nodiscard]] bool accesses(Group group, ecs::Entity entity, ecs::TypeId component) const noexcept;
    [[nodiscard]] std::vector<SystemInfo> systems() const;

    [[nodiscard]] const Clock& clock() const noexcept JAGE_LIFETIMEBOUND { return clock_; }
    [[nodiscard]] std::uint64_t step() const noexcept { return clock_.step; }
    [[nodiscard]] std::int64_t now_ns() const noexcept { return clock_.now_ns(); }
    [[nodiscard]] ecs::World& world() noexcept { return world_; }
    [[nodiscard]] const ecs::World& world() const noexcept { return world_; }

    // Pause stops frame() only; explicit drivers step anyway.
    void pause(bool paused) noexcept { paused_ = paused; }
    [[nodiscard]] bool paused() const noexcept { return paused_; }
    // A host's hold (a window without focus): frame() runs no step and counts no time, Presentation gets dt 0; pause and scale stay the game's.
    void set_hold(bool held) noexcept { held_ = held; }
    [[nodiscard]] bool held() const noexcept { return held_; }
    void set_pace(Pace p) noexcept { pace_ = p; }
    [[nodiscard]] Pace pace() const noexcept { return pace_; }
    // Both parts 1 to kMaxScale, false otherwise.
    bool set_scale(std::uint32_t num, std::uint32_t den = 1) noexcept;
    [[nodiscard]] std::uint32_t scale_num() const noexcept { return scale_num_; }
    [[nodiscard]] std::uint32_t scale_den() const noexcept { return scale_den_; }
    // Scale 0 pauses (manual 17, "Counterparts by name"), any other value is the scale rounded to six decimals.
    bool set_time_scale(double scale) noexcept;
    [[nodiscard]] double time_scale() const noexcept { return paused_ ? 0.0 : static_cast<double>(scale_num_) / static_cast<double>(scale_den_); }
    [[nodiscard]] double elapsed_seconds() const noexcept { return static_cast<double>(clock_.elapsed_ns(clock_.step) + own_ns_) / static_cast<double>(kNanosecondsPerSecond); }  // Time.time
    [[nodiscard]] double fixed_delta() const noexcept { return 1.0 / static_cast<double>(clock_.base_hz); }  // Time.fixedDeltaTime
    // Time.captureFramerate: every frame() counts as 1 / hz seconds (nth_frame_ns) whatever the driver passes; 0 turns it off.
    void set_capture_framerate(std::uint32_t hz) noexcept { if (hz != capture_hz_) { capture_hz_ = hz; capture_frames_ = 0; } }
    [[nodiscard]] std::uint32_t capture_framerate() const noexcept { return capture_hz_; }
    // Time.unscaledDeltaTime: the real seconds the last frame() counted (1 / hz under a capture rate, after the frame cap), 0 while a host holds
    [[nodiscard]] double frame_seconds() const noexcept { return held_ ? 0.0 : capture_hz_ != 0 ? 1.0 / static_cast<double>(capture_hz_) : static_cast<double>(frame_ns_) / static_cast<double>(kNanosecondsPerSecond); }
    // Drivers stop and pause at this step (0 clears it); a reached step stops the next call.
    void stop_at(std::uint64_t step) noexcept { stop_ = step; }
    // A time at or before the epoch stops now instead of meaning "no stop point".
    void stop_at_utc(std::int64_t utc_ns) noexcept;
    [[nodiscard]] std::uint64_t stop_step() const noexcept { return stop_; }
    Pacing pacing;

    // Host records (commands outside a step) play back at the next step start; pause keeps them.
    FrameResult frame(std::int64_t real_ns);
    // A frame whose steps an explicit driver ran (a frame-stepped test runner): counts it and runs Presentation with real_ns.
    void present(std::int64_t real_ns);
    void present(std::int64_t real_ns, double alpha);  // at a given render alpha: 1 shows the last step's state, as a paused step tool does
    // Unbounded headless drivers; they stop early at a stop point.
    std::uint64_t step_once() { return run(1); }
    std::uint64_t run(std::uint64_t steps);
    std::uint64_t run_until(std::uint64_t step);
    std::uint64_t run_until_utc(std::int64_t utc_ns);
    PacedResult run_paced(std::uint64_t steps);
    // Runs the Predicted group again for base step `k` without moving the clock: a networked client resimulating ticks after a
    // correction (manual 27). Systems run when `k` falls on their period; next_due and run counts of the schedule stay.
    void predict(std::uint64_t k);
    // Gives the running step the number `k`, between steps the next one (manual 17, "A step with another number"): a networked client
    // takes its server's. Tick::elapsed and elapsed_seconds() go on without the jump, but for the Predicted group, whose time is the step's.
    void follow_step(std::uint64_t k) noexcept;
    [[nodiscard]] double alpha() const noexcept;
    // During a step: the base steps still planned in the same frame(), 0 on its last and outside frame() (run, step_once).
    [[nodiscard]] std::uint32_t steps_after() const noexcept { return steps_after_; }

    [[nodiscard]] TimeState state() const noexcept;
    bool restore(const TimeState& s, std::string& error);
    [[nodiscard]] const Stats& stats() const noexcept JAGE_LIFETIMEBOUND { return stats_; }
    // The observer outlives its attachment; null detaches.
    void set_observer(StepObserver* o) noexcept { observer_ = o; }
    [[nodiscard]] StepObserver* observer() const noexcept { return observer_; }
    [[nodiscard]] bool recording() const noexcept { return recording_; }
    void set_recording(bool on) noexcept { recording_ = on; }

private:
    struct Record;
    static void each_chunk(ecs::World& w, ecs::ChunkView& v, void* record);
    void run_step();
    void run_group(Group g, std::uint64_t k, const Tick* presentation, bool again = false);
    void run_presentation(std::int64_t real_ns, double frame_alpha);
    void flush(std::size_t& phase_count, bool& dirty, bool playback);
    void commit_add(std::unique_ptr<Record> r);
    void commit_remove(SystemId id);
    void apply_pending();
    void sync_target() noexcept;
    void reschedule() noexcept;
    bool reached_stop() noexcept;

    ecs::World& world_;
    Clock clock_;
    std::vector<std::unique_ptr<Record>> records_;
    std::vector<std::unique_ptr<Record>> pending_adds_;
    std::vector<SystemId> pending_removes_;
    std::vector<std::uint32_t> order_[5];   // record indices per group, sorted by (order, registration)
    std::vector<ecs::SystemDesc> phase_;    // the chunk systems of the running phase, swapped in from their records
    std::vector<Record*> phase_records_;    // which record each phase_ slot holds (swapped back after the phase)
    std::int64_t target_ = 0;               // real-time target in simulated nanoseconds since the epoch
    std::int64_t remainder_ = 0;            // of target_, in 1 / scale_den nanoseconds
    std::int64_t own_ns_ = 0;               // what the world's own time stands off its step's since follow_step
    std::uint64_t step_serial_ = 0;         // odd while a step runs
    std::uint64_t stop_ = 0;
    std::uint32_t scale_num_ = 1, scale_den_ = 1;
    std::uint32_t capture_hz_ = 0;
    std::uint64_t capture_frames_ = 0;
    std::int64_t frame_ns_ = 0;  // the real nanoseconds the last frame() counted
    Pace pace_ = Pace::RealTime;
    bool paused_ = false;
    bool held_ = false;
    bool recording_ = false;
    Stats stats_;
    StepObserver* observer_ = nullptr;
    std::vector<std::shared_ptr<void>> attached_;  // the state of the registered world systems
    bool attaching_ = false;
    std::uint32_t steps_after_ = 0;
    std::atomic<std::uint32_t> executing_{0};
    std::atomic<std::thread::id> executing_thread_{};
    std::atomic<bool> in_chunk_phase_{false};
    std::atomic<bool> predicting_{false};
};

struct DatasetRef {
    std::string id, version, licence, hash;
    friend bool operator==(const DatasetRef&, const DatasetRef&) = default;
};

// A scenario builds its start state into an empty world and adds its systems; it outlives the runs.
class ScenarioData {
public:
    virtual ~ScenarioData() = default;
    // Host state outside the world; load_state leaves the scenario unchanged when it refuses.
    virtual void save_state(std::vector<std::uint8_t>& out) const { (void)out; }
    virtual bool load_state(std::span<const std::uint8_t> bytes, std::string& error);
    // Whether reseed works; sim::restore with a seed refuses a scenario that cannot, before it changes anything.
    [[nodiscard]] virtual bool can_reseed() const noexcept { return false; }
    // Called after the state and the world are restored: draws from the streams of `seed` from the next step on and sets `seed`.
    virtual bool reseed(std::uint64_t seed, std::string& error);
    // a pure function of the state, read between steps on the driving thread
    virtual void outcome(core::json::Object& out) const { (void)out; }
    std::string scenario;
    std::uint64_t seed = 0;
    std::uint64_t entities = 0;
    core::json::Value params;  // the parameter set (an object), null when built without one
    std::vector<DatasetRef> datasets;
};
struct Scenario {
    std::string_view name;
    std::string_view summary;
    std::uint32_t base_hz = kDefaultBaseHz;  // the rate the scenario is written for (jage sim uses it unless --hz says otherwise)
    std::unique_ptr<ScenarioData> (*create)(Simulation& sim, ecs::World& w, std::uint64_t seed, std::size_t entities, std::string& error) = nullptr;
    // refuses unknown or ill-fitting parameters with the reason
    std::unique_ptr<ScenarioData> (*create_with)(Simulation& sim, ecs::World& w, std::uint64_t seed, std::size_t entities, const core::json::Value& params,
                                                 std::string& error) = nullptr;
    std::string_view params_doc;  // for `jage sim scenarios` and the manual
};
struct ScenarioRegistration { explicit ScenarioRegistration(const Scenario& s) noexcept; };
[[nodiscard]] std::span<const Scenario> scenarios() noexcept;  // sorted by name
// Also adapts an ECS determinism scenario (one phase per base step): its hashes equal `jage world`.
[[nodiscard]] std::unique_ptr<ScenarioData> create_scenario(std::string_view name, Simulation& sim, ecs::World& w, std::uint64_t seed,
                                                            std::size_t entities, std::string& error, const core::json::Value& params = {});
[[nodiscard]] bool scenario_exists(std::string_view name) noexcept;
[[nodiscard]] std::uint32_t scenario_base_hz(std::string_view name) noexcept;

// Sections: TIME, SCEN (u32 name length, name, u64 seed, u64 entities), SDAT, SPRM.
constexpr std::uint32_t kTimeSection = ecs::snapshot_tag("TIME");
constexpr std::uint32_t kScenarioSection = ecs::snapshot_tag("SCEN");
constexpr std::uint32_t kScenarioStateSection = ecs::snapshot_tag("SDAT");
// the parameter set as deterministic JSON text
constexpr std::uint32_t kScenarioParamsSection = ecs::snapshot_tag("SPRM");
[[nodiscard]] bool capture(const Simulation& sim, const ScenarioData* scenario, std::vector<std::uint8_t>& out, std::string& error);
[[nodiscard]] bool capture(const Simulation& sim, const ScenarioData* scenario, const TimeState& time, std::vector<std::uint8_t>& out, std::string& error);

struct RestoreOptions {
    bool fork = false;         // map the snapshot's chunk images copy-on-write (ecs::fork) instead of copying them
    bool reseed = false;       // build (restore_scenario) or continue (restore, ScenarioData::reseed) with `seed`, what-if branches and resets
    std::uint64_t seed = 0;
};
// All or nothing: a refused snapshot, base rate or scenario state changes nothing.
[[nodiscard]] bool restore(const std::shared_ptr<const ecs::Snapshot>& s, Simulation& sim, ScenarioData* scenario, std::string& error,
                           const RestoreOptions& o = {});
// Builds the snapshot's scenario over `w` and restores the state; nullptr and `error` on refusal.
[[nodiscard]] std::unique_ptr<ScenarioData> restore_scenario(const std::shared_ptr<const ecs::Snapshot>& s, Simulation& sim, ecs::World& w,
                                                             std::string& error, const RestoreOptions& o = {});
struct SnapshotScenario {
    std::string name;
    std::uint64_t seed = 0, entities = 0;
    core::json::Value params;  // null when the snapshot carries no parameter set
};
[[nodiscard]] bool snapshot_scenario(const ecs::Snapshot& s, SnapshotScenario& out, std::string& error);
[[nodiscard]] bool snapshot_time(const ecs::Snapshot& s, TimeState& out, std::string& error);

}  // namespace jage::sim

// Time types in the schema so the C# surface carries the exact C++ layout.
JAGE_SCHEMA_TRAITS_NAMED(jage::sim::Clock, "SimClock");
JAGE_SCHEMA_TRAITS_NAMED(jage::sim::Tick, "SimTick");
JAGE_SCHEMA_TRAITS_NAMED(jage::sim::SimulationLod, "SimulationLod");
JAGE_SCHEMA_TRAITS_NAMED(jage::sim::TimeState, "SimTimeState");

JAGE_FP_STRICT_END
