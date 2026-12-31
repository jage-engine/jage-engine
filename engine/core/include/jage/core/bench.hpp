#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/long_frames.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/registry.hpp"
#include "jage/core/zone_table.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::core {

// Bench scenes, the session that measures one run of one, its record and the comparison with stored baselines (manual 02, "Bench scenes").

enum class BenchOutcome : std::uint8_t { Ran, Unsupported, Failed, BadInput };  // BadInput: the scene refused a parameter's value
struct BenchParameter { std::string_view name, value, summary; };  // value: the default, as text
class BenchSession;
using BenchFn = BenchOutcome (*)(BenchSession& session, const void* user, std::string& error);

struct BenchScene {
    std::string_view name;        // "<subsystem or module>/<scene>"
    std::string_view subsystem;   // the registering subsystem or module
    std::string_view product;     // "engine", or the product or module the scene belongs to
    std::string_view summary;
    std::uint32_t steps = 0, warmup = 0;  // defaults
    std::uint32_t width = 0, height = 0;  // default frame size; 0: the scene draws nothing
    std::span<const std::string_view> tiers{};     // any order; empty: the scene has no tier
    std::string_view default_tier{};               // one of tiers; empty exactly when tiers is empty
    std::span<const BenchParameter> parameters{};  // every parameter the scene reads
    BenchFn run = nullptr;
    const void* user = nullptr;   // passed to run: one function serves several registrations
};

// The bench scenes, one static registry of core (section "Static registries"): a name registered twice keeps the first by site.
extern Registry<BenchScene> bench_scene_registry;
[[nodiscard]] std::span<const BenchScene> bench_scenes() noexcept;  // sorted by name
[[nodiscard]] const BenchScene* find_bench_scene(std::string_view name) noexcept;

// The machine's facts, read by the platform layer, which installs its source at static initialisation (manual 04, "Machine source").
struct MachineFacts {
    std::string platform, model, processor, os;
    std::uint32_t cores = 0;  // logical
    std::uint64_t memory_bytes = 0;
};
struct CpuTimes {
    std::int64_t process_ns = 0, busy_ns = 0, total_ns = 0;  // busy and total over all cores
    bool known = false;
};
enum class ThermalState : std::uint8_t { Unknown, Nominal, Light, Moderate, Severe, Critical };
[[nodiscard]] std::string_view thermal_state_name(ThermalState state) noexcept;
struct MachineSource {
    MachineFacts (*facts)() = nullptr;
    CpuTimes (*cpu)() noexcept = nullptr;
    ThermalState (*thermal)() noexcept = nullptr;
    std::uint64_t (*footprint)() noexcept = nullptr;        // the process footprint now
    std::uint64_t (*footprint_peak)() noexcept = nullptr;   // its peak since the start
};
void set_machine_source(const MachineSource* source) noexcept;  // null: nothing known
[[nodiscard]] const MachineSource* machine_source() noexcept;
// A machine or case name: [a-z0-9-]+, so a baseline file <machine>.<case>.json names both unambiguously.
[[nodiscard]] bool bench_name_valid(std::string_view name) noexcept;
// The baseline key: the name given, else JAGE_BENCH_MACHINE, else the hardware model as a slug ("Mac17,16" gives "mac17-16").
[[nodiscard]] std::string bench_machine_name(std::string_view given);

// What one run is, fixed before it starts.
struct BenchSetup {
    std::string case_name, scene, subsystem, product, machine, device;
    std::uint32_t steps = 0, warmup = 0, width = 0, height = 0;
    std::string tier;                                              // "" where the scene has none
    std::vector<std::pair<std::string, std::string>> parameters;  // every declared parameter with its effective value
    bool cpu_zones = true;
    bool long_frames = false;
    bool mark_frames = true;        // begin_step marks a profiler frame; false where the host marks its own (the player)
    Nanoseconds (*clock)() = &now;  // tests inject a stepped clock
    ThermalState (*thermal)() noexcept = nullptr;  // optional thermal reader over the machine source (Android player)
};

class BenchSession final {
public:
    enum class Surface : std::uint8_t { None, Offscreen, Window };
    static constexpr std::size_t kChannels = 256;
    static constexpr std::size_t kNameBytes = 63;

    explicit BenchSession(const BenchSetup& setup);  // allocates every per-step buffer here
    BenchSession(const BenchSession&) = delete;
    BenchSession& operator=(const BenchSession&) = delete;

    [[nodiscard]] const BenchSetup& setup() const noexcept { return setup_; }
    [[nodiscard]] std::string_view text(std::string_view parameter) const noexcept;  // the effective value, "" for an undeclared name
    [[nodiscard]] bool integer(std::string_view parameter, std::int64_t low, std::int64_t high, std::int64_t& out, std::string& error) const;

    void backend(std::string_view backend_name, std::string_view gpu, bool gpu_timestamps, Surface surface);
    void fixed_hz(std::uint32_t hz) noexcept { fixed_hz_ = hz; }  // steps per simulated second; 0: no clock
    void set_mark_frames(bool on) noexcept { setup_.mark_frames = on; }
    void set_thermal_source(ThermalState (*source)() noexcept) noexcept;
    void set_product(std::string_view product_name);
    void set_parameter(std::string_view name, std::string_view value);
    void omit_parameter(std::string_view name);
    void load_time(Nanoseconds ns, bool from_process = false) noexcept;

    // Phases, on the stepping thread.
    void loaded();                    // ends the load time; once
    [[nodiscard]] bool begin_step();  // false when warmup + steps have run
    void end_step();
    [[nodiscard]] std::uint64_t step() const noexcept { return step_; }  // the step begun last, warm-up included

    // Reports, outside a step. gpu_pass from one reporting thread; the others from the stepping thread.
    void gpu_pass(std::uint64_t step_index, std::string_view name, std::uint64_t ns) noexcept;
    void counter(std::string_view name, std::int64_t value) noexcept;  // of the step ended last
    void memory(std::uint64_t device_bytes);  // once, after the last step: the bytes the device reports by name
    void memory_part(std::string_view name, std::uint64_t bytes);
    void result(std::string_view name, std::string_view value);  // compared exactly
    void fact(std::string_view name, json::Value value);         // recorded, never compared

    [[nodiscard]] const ZoneTable& zones() const noexcept { return zones_; }  // complete after the last end_step (or finish when mark_frames is false)
    [[nodiscard]] bool finish(json::Value& record, std::string& error);

private:
    struct Channel {
        char name[kNameBytes + 1] = {};
        std::uint8_t length = 0;
        std::int64_t* samples = nullptr;  // one per step, 0 where the step reported nothing
        std::uint64_t reported = 0;       // steps with a report
        bool used = false;
    };
    struct Channels {
        Channel slots[kChannels];
        std::vector<std::vector<std::int64_t>> storage;  // the samples, made with a channel's first report
        std::size_t count = 0;
        bool full = false, long_name = false;
        std::string long_text;
        std::uint64_t bytes = 0;  // the sample arrays made so far: each table counts its own, so the two threads write apart
    };
    std::int64_t* channel(Channels& table, std::string_view name, std::uint64_t index) noexcept;
    void fail(const char* message) noexcept;

    std::unique_ptr<LongFrames> long_frames_;
    BenchSetup setup_;
    std::uint64_t total_ = 0;  // warmup + steps
    std::vector<std::int64_t> step_ns_, gpu_frame_ns_;
    std::unique_ptr<Channels> counters_, passes_;
    Nanoseconds start_ = 0, load_ns_ = -1, step_start_ = 0;
    bool load_from_process_ = false;
    std::uint64_t step_ = 0, ended_ = 0, step_frame_ = 0;
    bool in_step_ = false, has_measured_frame_ = false;
    const char* protocol_error_ = nullptr;
    std::string backend_ = "none", gpu_;
    bool gpu_timestamps_ = false;
    Surface surface_ = Surface::None;
    std::uint32_t fixed_hz_ = 0;
    std::optional<std::uint64_t> device_bytes_;
    json::Object parts_, results_, facts_;
    ZoneTable zones_;
    bool zones_complete_ = true;
    std::uint64_t zones_from_ = 0;
    CpuTimes cpu_before_, cpu_after_;
    ThermalState thermal_before_ = ThermalState::Unknown;
    double load_before_ = -1;
    std::uint64_t session_bytes_ = 0;
};

struct BenchOptions {
    std::string case_name;  // "": the scene's name
    std::vector<std::pair<std::string, std::string>> parameters;
    std::uint32_t steps = 0;    // 0: the scene's
    std::int64_t warmup = -1;   // negative: the scene's
    std::uint32_t width = 0, height = 0;  // 0: the scene's
    std::string tier;           // "": the scene's default
    std::string machine, device;
    bool cpu_zones = true;
    bool long_frames = false;
    Nanoseconds (*clock)() = &now;
};
// The setup of a run; false with the message (exit code 2 of `jage bench`) for an unknown parameter or tier, or no step.
[[nodiscard]] bool make_bench_setup(const BenchScene& scene, const BenchOptions& options, BenchSetup& setup, std::string& error);
[[nodiscard]] BenchOutcome run_bench_scene(const BenchScene& scene, const BenchOptions& options, json::Value& record, std::string& error);
// The run of a setup made by make_bench_setup.
[[nodiscard]] BenchOutcome run_bench_setup(const BenchScene& scene, const BenchSetup& setup, json::Value& record, std::string& error);
// Warm-up and measured steps of one run together at most: the session's two per-step buffers stay under 16 MiB.
inline constexpr std::uint64_t kBenchMaxSteps = 1'000'000;
[[nodiscard]] bool validate_bench_record(const json::Value& record, std::string& error);
// The head of every bench document: `format` and `version` its first two members, checked in that order, so a newer file is refused by
// its version before any other member is read.
[[nodiscard]] bool bench_document_head(const json::Value& document, std::string_view format, std::int64_t version, std::string& error);

// The gate file (jage-bench-gate, version 1) read strictly: an unknown or missing member, a wrong type, another format or version refused.
struct BenchCalm {
    double foreign_cpu_max = 0;
    std::int64_t sample_ms = 0, hold_ms = 0, wait_s = 0;
};
// One read of a gate for a gated run: its calm thresholds and the case's scene, parameters, steps, warm-up, size and tier.
[[nodiscard]] bool bench_gate_case(const json::Value& gate, std::string_view case_name, BenchCalm& calm, std::string& scene, BenchOptions& options, std::string& error);
// The gate's cases with a machine's skips, for `jage bench list --gate`.
[[nodiscard]] bool bench_gate_cases(const json::Value& gate, std::string_view machine, json::Value& cases, std::string& error);
// Waits up to calm.wait_s until other processes used at most calm.foreign_cpu_max of the cores for calm.hold_ms; false with the reason.
// `note` says what the wait could not see: CPU times or a thermal state the machine does not report.
[[nodiscard]] bool wait_bench_calm(const BenchCalm& calm, std::string& why, std::string& note);

// The comparison and the baselines (manual 02, "Bench comparison"). Codes as `jage bench`: 0 done, 1 finding, 2 bad input, 3 not measured.
struct BenchFile {
    std::string path;
    json::Value value;
};
struct BenchVerdict {
    int code = 0;
    std::vector<std::string> lines;  // the findings; a line that starts with "bench: " is a refusal
    json::Value verdict;             // jage-bench-verdict, version 1
};
// <baselines>/<machine>.<case>.json
[[nodiscard]] std::string bench_baseline_path(std::string_view baselines, std::string_view machine, std::string_view case_name);
[[nodiscard]] BenchVerdict compare_bench_records(const json::Value& gate, std::string_view baselines, std::string_view machine,
                                                 std::span<const BenchFile> records, bool timing_asserted);
[[nodiscard]] BenchVerdict write_bench_baselines(const json::Value& gate, std::string_view baselines, std::string_view ticket, bool accept_regression,
                                                 std::span<const BenchFile> records);
// Every machine of the gate times every case whose baseline file exists; `files` are the folder's files the caller listed, for orphans.
[[nodiscard]] BenchVerdict check_bench_data(const json::Value& gate, std::string_view baselines, std::span<const std::string> files);
// "<case>: frame p50 <ms>, p99 <ms>, GPU p50 <ms>, load <ms>, engine memory <MiB>"
[[nodiscard]] std::string bench_summary_line(const json::Value& record);

}  // namespace jage::core

// JAGE_BENCH_SCENE({.name = "core/json", .subsystem = "core", ...}): one bench scene, by name.
#define JAGE_BENCH_SCENE(...) JAGE_REGISTER(::jage::core::bench_scene_registry, ::jage::core::BenchScene __VA_ARGS__)

JAGE_FP_STRICT_END
