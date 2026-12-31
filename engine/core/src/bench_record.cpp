// The bench session and its record, format jage-bench-record version 1 (manual 02, "Bench records").
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "bench_internal.hpp"
#include "jage/core/bench.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/stats.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/timing.hpp"
#include "jage/core/version.hpp"

namespace jage::core {
namespace {

using json::Array;
using json::Object;
using json::Value;

constexpr std::uint64_t kCaptureEvery = 16;  // a thread ring holds 4096 zones: the zones of 16 steps of the engine's scenes

CpuTimes cpu_now() noexcept {
    const MachineSource* s = machine_source();
    return s != nullptr && s->cpu != nullptr ? s->cpu() : CpuTimes{};
}

ThermalState thermal_now(const BenchSetup& setup) noexcept {
    if (setup.thermal != nullptr) return setup.thermal();
    const MachineSource* s = machine_source();
    return s != nullptr && s->thermal != nullptr ? s->thermal() : ThermalState::Unknown;
}

// a reading of the machine source, -1 where it has none
std::int64_t read(std::uint64_t (*fn)() noexcept) noexcept { return fn != nullptr ? static_cast<std::int64_t>(fn()) : -1; }

// the mean and the maximum are taken from the left in step order before the quantiles reorder the copy
Value stats(std::vector<double> v) {
    double sum = 0, most = 0;
    for (const double x : v) {
        sum += x;
        most = std::max(most, x);
    }
    const double mean = v.empty() ? 0.0 : sum / static_cast<double>(v.size());
    Object o;
    o.emplace_back("p50", Value(quantile_nearest_rank(v, 0.50)));
    o.emplace_back("p95", Value(quantile_nearest_rank(v, 0.95)));
    o.emplace_back("p99", Value(quantile_nearest_rank(v, 0.99)));
    o.emplace_back("max", Value(most));
    o.emplace_back("mean", Value(mean));
    return Value(std::move(o));
}

void put(Object& o, std::string_view name, Value v) {
    for (auto& [k, x] : o)
        if (k == name) { x = std::move(v); return; }
    o.emplace_back(std::string(name), std::move(v));
}

std::string_view surface_name(BenchSession::Surface s) noexcept {
    return s == BenchSession::Surface::Offscreen ? "offscreen" : s == BenchSession::Surface::Window ? "window" : "none";
}

}  // namespace

BenchSession::BenchSession(const BenchSetup& setup)
    : setup_(setup), total_(static_cast<std::uint64_t>(setup.warmup) + setup.steps), counters_(std::make_unique<Channels>()), passes_(std::make_unique<Channels>()) {
    if (setup.long_frames) long_frames_ = std::make_unique<LongFrames>();
    step_ns_.assign(static_cast<std::size_t>(total_), 0);
    gpu_frame_ns_.assign(static_cast<std::size_t>(total_), 0);
    counters_->storage.reserve(kChannels);
    passes_->storage.reserve(kChannels);
    session_bytes_ = sizeof(BenchSession) + 2 * sizeof(Channels) + 2 * total_ * sizeof(std::int64_t);
    load_before_ = load_average_1min();
    thermal_before_ = thermal_now(setup_);
    start_ = setup_.clock();
}

std::string_view BenchSession::text(std::string_view parameter) const noexcept {
    for (const auto& [k, v] : setup_.parameters)
        if (k == parameter) return v;
    return {};
}

bool BenchSession::integer(std::string_view parameter, std::int64_t low, std::int64_t high, std::int64_t& out, std::string& error) const {
    const std::string value(text(parameter));
    char* end = nullptr;
    const long long v = value.empty() ? 0 : std::strtoll(value.c_str(), &end, 10);
    if (value.empty() || end == nullptr || *end != '\0' || v < low || v > high) {
        error = std::string(parameter) + " is " + std::to_string(low) + " to " + std::to_string(high);
        return false;
    }
    out = v;
    return true;
}

void BenchSession::backend(std::string_view backend_name, std::string_view gpu, bool gpu_timestamps, Surface surface) {
    backend_ = backend_name;
    gpu_ = gpu;
    gpu_timestamps_ = gpu_timestamps;
    surface_ = surface;
}

void BenchSession::set_thermal_source(ThermalState (*source)() noexcept) noexcept {
    setup_.thermal = source;
    if (ended_ == 0 && !in_step_) thermal_before_ = thermal_now(setup_);
}

void BenchSession::set_product(std::string_view product_name) {
    if (!product_name.empty()) setup_.product.assign(product_name);
}

void BenchSession::set_parameter(std::string_view name, std::string_view value) {
    for (auto& [k, v] : setup_.parameters) {
        if (k == name) { v.assign(value); return; }
    }
    setup_.parameters.emplace_back(std::string(name), std::string(value));
}

void BenchSession::omit_parameter(std::string_view name) {
    std::erase_if(setup_.parameters, [&](const auto& kv) { return kv.first == name; });
}

void BenchSession::load_time(Nanoseconds ns, bool from_process) noexcept {
    load_ns_ = std::max<Nanoseconds>(ns, 0);
    load_from_process_ = from_process;
}

void BenchSession::fail(const char* message) noexcept {
    if (protocol_error_ == nullptr) protocol_error_ = message;
}

void BenchSession::loaded() {
    if (load_ns_ < 0) load_ns_ = setup_.clock() - start_;
}

bool BenchSession::begin_step() {
    if (in_step_) { fail("begin_step inside a step"); return false; }
    if (ended_ >= total_ || protocol_error_ != nullptr) return false;
    loaded();
    step_ = ended_;
    if (setup_.mark_frames) mark_frame();
    step_frame_ = current_frame();
    if (step_ == setup_.warmup) {
        zones_from_ = step_frame_;
        cpu_before_ = cpu_now();
    }
    if (step_ >= setup_.warmup) has_measured_frame_ = true;
    in_step_ = true;
    if (long_frames_ && step_ >= setup_.warmup) long_frames_->begin(step_);
    begin_zone("bench.step", "core");
    step_start_ = setup_.clock();
    return true;
}

void BenchSession::end_step() {
    const Nanoseconds t = setup_.clock();
    if (!in_step_) { fail("end_step without begin_step"); return; }
    end_zone();
    step_ns_[static_cast<std::size_t>(step_)] = t - step_start_;
    if (long_frames_ && step_ >= setup_.warmup) long_frames_->end(t - step_start_);
    in_step_ = false;
    ++ended_;
    if (ended_ == total_) cpu_after_ = cpu_now();
    if (setup_.cpu_zones && step_ >= setup_.warmup) {
        const std::uint64_t measured = step_ - setup_.warmup + 1;
        if (setup_.mark_frames) {
            if (measured % kCaptureEvery == 0 || measured == setup_.steps) {
                const std::uint64_t end = step_frame_ + 1;
                zones_complete_ = zones_.add(capture(), zones_from_, end) && zones_complete_;
                zones_from_ = end;
            }
        } else if (measured % kCaptureEvery == 0 && step_frame_ > zones_from_) {
            zones_complete_ = zones_.add(capture(), zones_from_, step_frame_) && zones_complete_;
            zones_from_ = step_frame_;
        }
    }
}

std::int64_t* BenchSession::channel(Channels& table, std::string_view name, std::uint64_t index) noexcept {
    if (index >= total_) return nullptr;
    if (name.size() > kNameBytes) {
        if (!table.long_name) { table.long_name = true; table.long_text.assign(name); }
        return nullptr;
    }
    std::size_t at = static_cast<std::size_t>(fnv1a64(name) % kChannels);
    for (std::size_t probe = 0; probe < kChannels; ++probe, at = (at + 1) % kChannels) {
        Channel& c = table.slots[at];
        if (c.used && std::string_view(c.name, c.length) == name) return &c.samples[static_cast<std::size_t>(index)];
        if (c.used) continue;
        if (table.storage.size() == table.storage.capacity()) break;
        table.storage.emplace_back(static_cast<std::size_t>(total_), 0);
        table.bytes += total_ * sizeof(std::int64_t);
        std::memcpy(c.name, name.data(), name.size());
        c.length = static_cast<std::uint8_t>(name.size());
        c.samples = table.storage.back().data();
        c.used = true;
        ++table.count;
        return &c.samples[static_cast<std::size_t>(index)];
    }
    table.full = true;
    return nullptr;
}

void BenchSession::gpu_pass(std::uint64_t step_index, std::string_view name, std::uint64_t ns) noexcept {
    if (ns == 0 || step_index >= total_) return;
    if (std::int64_t* s = channel(*passes_, name, step_index)) {
        *s += static_cast<std::int64_t>(ns);
        gpu_frame_ns_[static_cast<std::size_t>(step_index)] += static_cast<std::int64_t>(ns);
    }
}

void BenchSession::counter(std::string_view name, std::int64_t value) noexcept {
    if (in_step_) { fail("a report inside a step"); return; }
    if (ended_ == 0) { fail("a counter before the first step"); return; }
    if (std::int64_t* s = channel(*counters_, name, ended_ - 1)) *s = value;
}

void BenchSession::memory(std::uint64_t device_bytes) {
    if (in_step_) { fail("a report inside a step"); return; }
    device_bytes_ = device_bytes;
}

void BenchSession::memory_part(std::string_view name, std::uint64_t bytes) {
    if (in_step_) { fail("a report inside a step"); return; }
    put(parts_, name, Value(bytes));
}

void BenchSession::result(std::string_view name, std::string_view value) {
    if (in_step_) { fail("a report inside a step"); return; }
    put(results_, name, Value(value));
}

void BenchSession::fact(std::string_view name, Value value) {
    if (in_step_) { fail("a report inside a step"); return; }
    put(facts_, name, std::move(value));
}

bool BenchSession::finish(Value& record, std::string& error) {
    if (in_step_) fail("the scene returned inside a step");
    if (protocol_error_ != nullptr) { error = protocol_error_; return false; }
    for (Channels* t : {counters_.get(), passes_.get()}) {
        if (t->full) { error = "more than 256 counters and passes"; return false; }
        if (t->long_name) { error = "the name " + t->long_text + " is longer than 63 bytes"; return false; }
    }
    const std::uint64_t measured = ended_ > setup_.warmup ? ended_ - setup_.warmup : 0;
    if (ended_ < total_) { error = "the scene ended after " + std::to_string(measured) + " of " + std::to_string(setup_.steps) + " measured steps"; return false; }
    if (setup_.cpu_zones && !setup_.mark_frames && has_measured_frame_ && zones_from_ <= step_frame_) {
        const std::uint64_t end = step_frame_ + 1;
        zones_complete_ = zones_.add(capture(), zones_from_, end) && zones_complete_;
        zones_from_ = end;
    }
    const MachineSource* source = machine_source();
    const MachineFacts facts = source != nullptr && source->facts != nullptr ? source->facts() : MachineFacts{};
    const auto ms = [](std::int64_t ns) { return static_cast<double>(ns) / 1e6; };
    std::vector<double> frames, gpu_frames;
    for (std::uint64_t i = setup_.warmup; i < total_; ++i) {
        frames.push_back(ms(step_ns_[static_cast<std::size_t>(i)]));
        gpu_frames.push_back(ms(gpu_frame_ns_[static_cast<std::size_t>(i)]));
    }

    Object o;
    o.emplace_back("format", Value("jage-bench-record"));
    o.emplace_back("version", Value(std::int64_t{1}));
    o.emplace_back("case", Value(setup_.case_name));
    o.emplace_back("scene", Value(setup_.scene));
    o.emplace_back("subsystem", Value(setup_.subsystem));
    o.emplace_back("product", Value(setup_.product));
    Object parameters;
    for (const auto& [k, v] : setup_.parameters) parameters.emplace_back(k, Value(v));
    o.emplace_back("parameters", Value(std::move(parameters)));
    Object run;
    run.emplace_back("steps", Value(static_cast<std::int64_t>(setup_.steps)));
    run.emplace_back("warmup", Value(static_cast<std::int64_t>(setup_.warmup)));
    run.emplace_back("width", Value(static_cast<std::int64_t>(setup_.width)));
    run.emplace_back("height", Value(static_cast<std::int64_t>(setup_.height)));
    run.emplace_back("tier", Value(setup_.tier));
    run.emplace_back("surface", Value(surface_name(surface_)));
    run.emplace_back("fixed_hz", Value(static_cast<std::int64_t>(fixed_hz_)));
    o.emplace_back("run", Value(std::move(run)));
    Object build;
    build.emplace_back("version", Value(version_string()));
    build.emplace_back("commit", Value(build_commit()));
    build.emplace_back("type", Value(build_type()));
    build.emplace_back("compiler", Value(build_compiler()));
    build.emplace_back("profile", Value(profile_name()));
    build.emplace_back("sanitizer", Value(build_sanitizer()));
    o.emplace_back("build", Value(std::move(build)));
    Object machine;
    machine.emplace_back("name", Value(setup_.machine));
    machine.emplace_back("platform", Value(facts.platform.empty() ? std::string(build_platform()) : facts.platform));
    machine.emplace_back("model", Value(facts.model));
    machine.emplace_back("processor", Value(facts.processor));
    machine.emplace_back("cores", Value(static_cast<std::int64_t>(facts.cores)));
    machine.emplace_back("memory_bytes", Value(facts.memory_bytes));
    machine.emplace_back("os", Value(facts.os));
    machine.emplace_back("gpu", Value(gpu_));
    machine.emplace_back("backend", Value(backend_));
    machine.emplace_back("device", Value(setup_.device));
    o.emplace_back("machine", Value(std::move(machine)));

    Object metrics;
    metrics.emplace_back("load_ms", Value(ms(std::max<Nanoseconds>(load_ns_, 0))));
    metrics.emplace_back("load_from", Value(load_from_process_ ? "process" : "scene"));
    metrics.emplace_back("frame_ms", stats(frames));
    if (gpu_timestamps_) metrics.emplace_back("gpu_frame_ms", stats(gpu_frames));
    std::vector<const Channel*> passes;
    for (const Channel& c : passes_->slots)
        if (c.used) passes.push_back(&c);
    std::sort(passes.begin(), passes.end(), [](const Channel* a, const Channel* b) { return std::string_view(a->name, a->length) < std::string_view(b->name, b->length); });
    Array pass_rows;
    if (gpu_timestamps_)
        for (const Channel* c : passes) {
            std::vector<double> v;
            std::int64_t frames_with = 0;
            for (std::uint64_t i = setup_.warmup; i < total_; ++i) {
                v.push_back(ms(c->samples[i]));
                if (c->samples[i] != 0) ++frames_with;
            }
            Object p;
            p.emplace_back("name", Value(std::string(c->name, c->length)));
            p.emplace_back("p50_ms", Value(quantile_nearest_rank(v, 0.5)));
            p.emplace_back("p95_ms", Value(quantile_nearest_rank(v, 0.95)));
            p.emplace_back("frames", Value(frames_with));
            pass_rows.emplace_back(std::move(p));
        }
    metrics.emplace_back("gpu_passes", Value(std::move(pass_rows)));
    Array zone_rows;
    if (setup_.cpu_zones)
        for (const ZoneRow& row : zones_.rows()) {
            Object z;
            z.emplace_back("path", Value(row.path));
            z.emplace_back("subsystem", Value(row.subsystem));
            z.emplace_back("mean_ms", Value(row.mean_ns / 1e6));
            z.emplace_back("p50_ms", Value(row.p50_ns / 1e6));
            z.emplace_back("p99_ms", Value(row.p99_ns / 1e6));
            z.emplace_back("self_ms", Value(row.self_ns / 1e6));
            z.emplace_back("calls", Value(row.calls_per_frame));
            zone_rows.emplace_back(std::move(z));
        }
    metrics.emplace_back("cpu_zones", Value(std::move(zone_rows)));
    std::vector<const Channel*> counters;
    for (const Channel& c : counters_->slots)
        if (c.used) counters.push_back(&c);
    std::sort(counters.begin(), counters.end(), [](const Channel* a, const Channel* b) { return std::string_view(a->name, a->length) < std::string_view(b->name, b->length); });
    Object counter_rows;
    for (const Channel* c : counters) {
        std::vector<std::int64_t> v(c->samples + setup_.warmup, c->samples + total_);
        const std::int64_t last = v.empty() ? 0 : v.back();
        const std::int64_t most = v.empty() ? 0 : *std::max_element(v.begin(), v.end());
        Object x;
        x.emplace_back("p50", Value(quantile_nearest_rank(v, 0.5)));
        x.emplace_back("max", Value(most));
        x.emplace_back("last", Value(last));
        counter_rows.emplace_back(std::string(c->name, c->length), Value(std::move(x)));
    }
    metrics.emplace_back("counters", Value(std::move(counter_rows)));
    Object memory_object;
    if (device_bytes_.has_value()) memory_object.emplace_back("device_bytes", Value(*device_bytes_));
    memory_object.emplace_back("parts", Value(std::move(parts_)));
    memory_object.emplace_back("footprint_bytes", Value(source != nullptr ? read(source->footprint) : std::int64_t{-1}));
    memory_object.emplace_back("footprint_peak_bytes", Value(source != nullptr ? read(source->footprint_peak) : std::int64_t{-1}));
    metrics.emplace_back("memory", Value(std::move(memory_object)));
    o.emplace_back("metrics", Value(std::move(metrics)));
    o.emplace_back("results", Value(std::move(results_)));
    if (long_frames_) fact("long_frames", long_frames_->report());
    o.emplace_back("facts", Value(std::move(facts_)));

    Object conditions;
    conditions.emplace_back("load_before", Value(load_before_));
    conditions.emplace_back("load_after", Value(load_average_1min()));
    // a counter that stood or went back (macOS counts ticks in 32 bits and wraps after about a month) gives no share: -1
    double foreign = -1;
    const std::int64_t busy = cpu_after_.busy_ns - cpu_before_.busy_ns, total = cpu_after_.total_ns - cpu_before_.total_ns, own = cpu_after_.process_ns - cpu_before_.process_ns;
    if (cpu_before_.known && cpu_after_.known && total > 0 && busy > 0 && own >= 0) foreign = std::clamp(static_cast<double>(busy - own) / static_cast<double>(total), 0.0, 1.0);
    conditions.emplace_back("foreign_cpu", Value(foreign));
    conditions.emplace_back("thermal_before", Value(thermal_state_name(thermal_before_)));
    conditions.emplace_back("thermal_after", Value(thermal_state_name(thermal_now(setup_))));
    conditions.emplace_back("timing_asserted", Value(timing_asserted()));
    conditions.emplace_back("cpu_zones", Value(setup_.cpu_zones));
    conditions.emplace_back("cpu_zones_complete", Value(setup_.cpu_zones && zones_complete_));
    conditions.emplace_back("gpu_timestamps", Value(gpu_timestamps_));
    const std::string_view device_memory = device_bytes_.has_value() ? "measured" : backend_ == "none" ? "no_device" : "not_reported";
    conditions.emplace_back("device_memory", Value(device_memory));
    conditions.emplace_back("session_bytes", Value(session_bytes_ + counters_->bytes + passes_->bytes));
    o.emplace_back("conditions", Value(std::move(conditions)));
    record = Value(std::move(o));
    return true;
}

// ---- the validator: every object of the schema with exactly its keys

namespace {

using bench_detail::Kind;
using bench_detail::Member;
using bench_detail::all_values;
using bench_detail::element;
using bench_detail::members;

constexpr std::string_view kSurfaces[] = {"none", "offscreen", "window"};
constexpr std::string_view kLoadFrom[] = {"scene", "process"};
constexpr std::string_view kThermal[] = {"unknown", "nominal", "light", "moderate", "severe", "critical"};
constexpr std::string_view kDeviceMemory[] = {"measured", "no_device", "not_reported"};

constexpr Member kTop[] = {{"format", Kind::Text}, {"version", Kind::Integer}, {"case", Kind::Text}, {"scene", Kind::Text}, {"subsystem", Kind::Text},
                           {"product", Kind::Text}, {"parameters", Kind::Object}, {"run", Kind::Object}, {"build", Kind::Object}, {"machine", Kind::Object},
                           {"metrics", Kind::Object}, {"results", Kind::Object}, {"facts", Kind::Object}, {"conditions", Kind::Object}};
constexpr Member kRun[] = {{"steps", Kind::Integer}, {"warmup", Kind::Integer}, {"width", Kind::Integer}, {"height", Kind::Integer},
                           {"tier", Kind::Text}, {"surface", Kind::Text, false, kSurfaces}, {"fixed_hz", Kind::Integer}};
constexpr Member kBuild[] = {{"version", Kind::Text}, {"commit", Kind::Text}, {"type", Kind::Text}, {"compiler", Kind::Text}, {"profile", Kind::Text}, {"sanitizer", Kind::Text}};
constexpr Member kMachine[] = {{"name", Kind::Text}, {"platform", Kind::Text}, {"model", Kind::Text}, {"processor", Kind::Text}, {"cores", Kind::Integer},
                               {"memory_bytes", Kind::Integer}, {"os", Kind::Text}, {"gpu", Kind::Text}, {"backend", Kind::Text}, {"device", Kind::Text}};
constexpr Member kMetrics[] = {{"load_ms", Kind::Number}, {"load_from", Kind::Text, false, kLoadFrom}, {"frame_ms", Kind::Object}, {"gpu_frame_ms", Kind::Object, true},
                               {"gpu_passes", Kind::Array}, {"cpu_zones", Kind::Array}, {"counters", Kind::Object}, {"memory", Kind::Object}};
constexpr Member kStats[] = {{"p50", Kind::Number}, {"p95", Kind::Number}, {"p99", Kind::Number}, {"max", Kind::Number}, {"mean", Kind::Number}};
constexpr Member kPass[] = {{"name", Kind::Text}, {"p50_ms", Kind::Number}, {"p95_ms", Kind::Number}, {"frames", Kind::Integer}};
constexpr Member kZone[] = {{"path", Kind::Text}, {"subsystem", Kind::Text}, {"mean_ms", Kind::Number}, {"p50_ms", Kind::Number}, {"p99_ms", Kind::Number},
                            {"self_ms", Kind::Number}, {"calls", Kind::Number}};
constexpr Member kCounter[] = {{"p50", Kind::Integer}, {"max", Kind::Integer}, {"last", Kind::Integer}};
constexpr Member kMemory[] = {{"device_bytes", Kind::Integer, true}, {"parts", Kind::Object}, {"footprint_bytes", Kind::Integer}, {"footprint_peak_bytes", Kind::Integer}};
constexpr Member kConditions[] = {{"load_before", Kind::Number}, {"load_after", Kind::Number}, {"foreign_cpu", Kind::Number}, {"thermal_before", Kind::Text, false, kThermal},
                                  {"thermal_after", Kind::Text, false, kThermal}, {"timing_asserted", Kind::Bool}, {"cpu_zones", Kind::Bool}, {"cpu_zones_complete", Kind::Bool},
                                  {"gpu_timestamps", Kind::Bool}, {"device_memory", Kind::Text, false, kDeviceMemory}, {"session_bytes", Kind::Integer}};

}  // namespace

bool validate_bench_record(const Value& r, std::string& error) {
    if (!bench_document_head(r, "jage-bench-record", 1, error)) return false;
    if (!members(r, "", kTop, error) || !members(*r.find("run"), "run", kRun, error) || !members(*r.find("build"), "build", kBuild, error) ||
        !members(*r.find("machine"), "machine", kMachine, error) || !members(*r.find("conditions"), "conditions", kConditions, error))
        return false;
    if (!all_values(*r.find("parameters"), "parameters", Kind::Text, error) || !all_values(*r.find("results"), "results", Kind::Text, error)) return false;
    const Value& m = *r.find("metrics");
    if (!members(m, "metrics", kMetrics, error) || !members(*m.find("frame_ms"), "metrics.frame_ms", kStats, error)) return false;
    if (const Value* g = m.find("gpu_frame_ms"); g != nullptr && !members(*g, "metrics.gpu_frame_ms", kStats, error)) return false;
    const Array& passes = m.find("gpu_passes")->as_array();
    for (std::size_t i = 0; i < passes.size(); ++i)
        if (!members(passes[i], element("metrics.gpu_passes", i), kPass, error)) return false;
    const Array& zones = m.find("cpu_zones")->as_array();
    for (std::size_t i = 0; i < zones.size(); ++i)
        if (!members(zones[i], element("metrics.cpu_zones", i), kZone, error)) return false;
    for (const auto& [name, c] : m.find("counters")->as_object())
        if (!members(c, "metrics.counters." + name, kCounter, error)) return false;
    const Value& mem = *m.find("memory");
    if (!members(mem, "metrics.memory", kMemory, error) || !all_values(*mem.find("parts"), "metrics.memory.parts", Kind::Integer, error)) return false;
    const bool has_device_bytes = mem.find("device_bytes") != nullptr;
    const bool is_measured = r.find("conditions")->find("device_memory")->as_string() == "measured";
    if (has_device_bytes != is_measured) {
        error = "metrics.memory.device_bytes is present exactly when conditions.device_memory is measured";
        return false;
    }
    return true;
}

}  // namespace jage::core
