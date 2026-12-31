#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/vfx/graph_compile.hpp"
#include "jage/vfx/graph_ops.hpp"
#include "jage/vfx/vfx.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The CPU form of a VFX graph (manual 49, "The CPU form"): the compiled program run by the batched interpreter on the job system,
// state as one array per stored attribute component, records for the expansion, distance sorting and GPU events as a loop.
namespace jage::vfx::graph {

// The words a spawn's source attributes take, in the system's source_attributes order.
struct SourceLayout {
    std::vector<std::string> names;
    std::vector<std::uint32_t> widths, offsets;
    std::uint32_t words = 0;
};

enum class RecordSort : std::uint8_t { Off, Distance, YoungestFirst, OldestFirst };

// A program prepared to run: registers placed, state laid out, the budget row's tier overrides applied.
struct RunPlan {
    struct Output {
        ExecSection ops;
        bool enabled = true, axes = false, strip = false, repeat = false;
        RecordSort sort = RecordSort::Off;
        std::string node;
        GraphOutputDraw look;                          // the settings with the row's overrides; the frame's port values are the defaults
        std::string material, texture, normal_map, positive_lightmap, negative_lightmap, mesh;  // the asset references as written
        float max_size_cap = 1;                        // the row's max_size_on_screen
    };
    struct System {
        ExecSection initialize, update;
        std::vector<Output> outputs;
        std::uint32_t capacity = 0, components = 0, strips = 0;
        std::vector<std::uint32_t> component_base;  // per layout attribute: its first component array
        SourceLayout source;
        bool world = false, enabled = true, has_update = false;
        std::uint32_t event_level = 0;  // longest path from a spawner
        bool event_fed = false;  // spawned by GPU events: its window is its whole ring and a spawn takes only dead slots
        double max_lifetime = 0;
        bool immortal = false;
        double spawn_scale = 1;  // the row's spawn_scale, which the spawner applies to its counts
    };
    const Program* program = nullptr;
    ExecSection frame;
    std::uint32_t event_depth = 0;
    std::vector<System> systems;
    std::vector<std::uint32_t> defaults;  // the property block with every property's default
    std::uint32_t max_lane_words = 0;     // the largest batch register block of any section
};
struct RunOptions {
    std::string_view row;        // the budget row whose tier overrides apply (desktop, low, mobile, web); empty: none
    std::uint32_t capacity = 0;  // every system's capacity instead of the program's, 0: the program's
};
// False with the reason when the program cannot run (an op without arguments it needs, a capacity of 0).
// `g` is the document the program was compiled from: its properties' defaults fill the property block.
[[nodiscard]] bool make_plan(const Program& p, const Graph& g, const RunOptions& options, RunPlan& out, std::string& error);

// Writes one property of a block (a copy of RunPlan::defaults) by id or name; false when none, a curve or gradient, or the width differs.
bool set_property(const RunPlan& plan, std::vector<std::uint32_t>& block, std::string_view id_or_name, std::span<const double> value);

// One spawn of a system this frame: `count` particles that read `source` (SourceLayout's words) as their source attributes.
// Its particles take spawnIndex k and spawnTime dt (k + 0.5) / n among the frame's n spawns of the system, as the GPU form's do.
struct SpawnRequest {
    std::uint32_t count = 0;
    std::span<const std::uint32_t> source;
};

// What one output drew this frame, in draw order, with the particle id of each record and the records' bounds.
struct OutputRecords {
    std::vector<std::uint8_t> strip_start;
    std::vector<std::uint32_t> strip_points;  // strip-major, from oldest, record index plus one, zero for a gap
    std::uint32_t strips = 0;
    bool repeat = false;
    std::vector<ExpandRecord> records;
    std::vector<std::uint32_t> ids;
    std::array<float, 3> lo{}, hi{};
    float size = 0;  // the largest size component of its records
};
struct SystemStats {
    std::uint32_t alive = 0, spawned = 0, dropped = 0, events = 0, events_dropped = 0;
    std::uint64_t state_bytes = 0;
};

// One effect instance's CPU form: the systems' rings and arrays, the outputs' records and the reused work buffers.
struct GraphState {
    struct Spawn { double until = 0; std::uint32_t first = 0, count = 0; };
    struct System {
        std::vector<std::uint32_t> words;  // components x capacity
        std::vector<std::uint32_t*> columns;
        std::vector<std::uint8_t> alive, born;
        std::vector<std::uint32_t> strip_heads;
        std::vector<std::uint64_t> strip_parents;
        std::vector<std::uint8_t> strip_start;
        std::vector<std::uint32_t> serials;  // the particle id of each slot's particle
        std::uint32_t serial = 0;
        std::vector<Spawn> spawns;
        std::vector<OutputRecords> outputs;
        SystemStats stats;
        // this frame's spawns: slot, serial, source record, index and count in its request, time; and the source words
        std::vector<std::uint32_t> spawn_slot, spawn_serial, spawn_record, spawn_index;
        std::vector<float> spawn_count, spawn_time;
        std::vector<std::uint8_t> spawn_live;
        std::vector<std::uint32_t> source_words;
        std::uint32_t window_first = 0, window = 0;  // the slots that may hold a particle of an earlier frame: window from window_first
        std::vector<std::uint32_t> uniform_init, uniform_update;
        std::vector<std::vector<std::uint32_t>> uniform_outputs;
    };
    double elapsed = 0;
    std::uint64_t frames = 0;
    std::vector<System> systems;
    std::vector<std::uint32_t> properties;  // this frame's property block, the frame values written into it
    std::vector<std::uint32_t> frame_regs;
    struct Task { std::uint32_t system = 0, output = 0, first = 0, count = 0, kind = 0; };
    std::vector<Task> tasks;
    struct Scratch {
        std::vector<std::uint32_t> lanes;
    };
    std::vector<Scratch> scratch;
    std::vector<std::vector<ExecBatch::Event>> task_events;
    std::vector<std::vector<std::uint32_t>> task_event_words;
    std::vector<float> task_records;
    std::vector<std::uint8_t> task_visible;
    std::vector<std::uint32_t> task_ids;
    std::vector<std::uint32_t> sort_bits, sort_bits_tmp, order, order_tmp, sorted_ids;
    std::vector<ExpandRecord> sorted;
};
void reset(const RunPlan& plan, GraphState& state);

// One frame's inputs.
struct StepInput {
    float dt = 0;
    std::uint32_t seed = 0;
    std::array<float, 16> local_to_world{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, world_to_local{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    std::array<float, 16> view{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    std::array<float, kCameraFloats> camera{0, 0, 0, 0, 0, -1, 0, 1, 0, 1, 0, 0, 60, 0.1f, 1000, 1, 1, 1};
    weather::GustRows wind = scene_wind_rows();         // Scene Wind's air
    float wind_exposure = 1;
    std::span<const std::vector<SpawnRequest>> spawns;  // per system; a system without an entry spawns nothing from the CPU
    std::span<const std::uint32_t> properties;           // the property block; empty: RunPlan::defaults
    std::span<const std::uint32_t> asset_handles;
    std::span<const float> tables;                 // gTables with curve and gradient overrides; empty: the program's
    std::span<const std::uint32_t> table_offsets;  // gpu_table_offsets of the program
    const WorldCollider* world = nullptr;
    const ShapeMesh* (*mesh)(const void* user, std::uint32_t handle) = nullptr;
    const void* mesh_user = nullptr;
    bool view_sort = false;  // the renderer orders distance outputs for each camera
    bool records = true;  // make the outputs' records and sort them
    bool jobs = true;     // batches on the job system (when it runs), else on the calling thread
    std::span<const std::uint8_t> skip;  // per system: 1 when another form simulates it (it keeps its state and takes no spawn)
};
// One frame: the frame section, each system's ring and update, the GPU events, the spawns' initialize, the outputs' records.
void step(const RunPlan& plan, GraphState& state, const StepInput& in);
// The property block and the frame section alone, at `total` seconds since play (step runs it first): the spawners and the GPU form read them.
ExecFrame evaluate_frame(const RunPlan& plan, GraphState& state, const StepInput& in, double total);
// Component `component` of frame register `reg` after evaluate_frame or step.
[[nodiscard]] std::uint32_t frame_word(const RunPlan& plan, const GraphState& state, std::uint32_t reg, std::uint32_t component) noexcept;
// Empties one system's ring and arrays (a system that moves between the forms starts a new ring).
void reset_system(const RunPlan& plan, GraphState& state, std::size_t system);

// FNV-1a over every system's ring and the words of its live particles in slot order (manual 49, "The CPU form").
[[nodiscard]] std::uint64_t state_hash(const RunPlan& plan, const GraphState& state);
// The words of one stored attribute of one live particle (false when the system has no such attribute or the slot is dead).
[[nodiscard]] bool read_attribute(const RunPlan& plan, const GraphState& state, std::uint32_t system, std::uint32_t slot, std::string_view name, std::vector<float>& out);

// The CPU form's cost: every system at `particles`, spawning what dies, measured over `frames` after the ring filled.
struct GraphBenchReport {
    std::uint32_t particles = 0, frames = 0, workers = 0;
    double step_ms = 0;              // the mean step, records included
    double particles_per_ms = 0;     // live particles a millisecond of step
    double us_per_10k = 0;           // microseconds a step takes per 10 000 live particles
    double one_thread_us_per_10k = 0;  // the same on one thread in its CPU time, independent of the machine's load
};
[[nodiscard]] bool bench_cpu(const Graph& g, std::uint32_t particles, std::uint32_t frames, GraphBenchReport& out, std::string& error);

}  // namespace jage::vfx::graph

JAGE_FP_STRICT_END
