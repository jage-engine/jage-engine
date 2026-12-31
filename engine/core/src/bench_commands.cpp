// `jage bench`: list, run, validate, compare, baseline, check, each a parse, a compute and a print function (manual 02, "Bench scenes").
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "bench_internal.hpp"
#include "jage/core/markdown.hpp"
#include "jage/core/bench.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/docs.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/timing.hpp"

namespace jage::core {
namespace {

using json::Array;
using json::Object;
using json::Value;

// A subcommand that produced no result: its code (1 refused, 2 usage, 3 not measured, 4 unsupported) and the reason.
struct Failure {
    int code = 0;
    std::string message;
};

std::string_view status_of(int code) noexcept { return code == 2 ? "usage" : code == 3 ? "not_measured" : code == 4 ? "unsupported" : "refused"; }

bool parse_count(std::string_view text, std::uint32_t& out) {
    if (text.empty() || text.size() > 9 || text.find_first_not_of("0123456789") != std::string_view::npos) return false;
    out = static_cast<std::uint32_t>(std::strtoul(std::string(text).c_str(), nullptr, 10));
    return true;
}

bool parse_size(std::string_view text, std::uint32_t& w, std::uint32_t& h) {
    const std::size_t x = text.find('x');
    return x != std::string_view::npos && parse_count(text.substr(0, x), w) && parse_count(text.substr(x + 1), h) && w > 0 && h > 0 && w <= 16384 && h <= 16384;
}

using bench_detail::joined;
using bench_detail::read_json_file;
using bench_detail::write_json_file;

Value head(std::string_view format) {
    Object o;
    o.emplace_back("format", Value(format));
    o.emplace_back("version", Value(std::int64_t{1}));
    return Value(std::move(o));
}

void print_document(const Value& v) { std::fputs(json::write(v).c_str(), stdout); }

// ---- list

struct ListOptions {
    std::string gate, machine;
};

bool parse_bench_list(std::span<const std::string_view> args, ListOptions& o, std::string& error) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        if (args[i] == "--gate" && has) o.gate = std::string(args[++i]);
        else if (args[i] == "--machine" && has) o.machine = std::string(args[++i]);
        else { error = "unknown or incomplete argument " + std::string(args[i]); return false; }
    }
    if (!o.machine.empty() && o.gate.empty()) { error = "--machine lists a gate's cases: give --gate"; return false; }
    return true;
}

Value scene_value(const BenchScene& s) {
    Object o;
    o.emplace_back("name", Value(s.name));
    o.emplace_back("subsystem", Value(s.subsystem));
    o.emplace_back("product", Value(s.product));
    o.emplace_back("summary", Value(s.summary));
    o.emplace_back("steps", Value(static_cast<std::int64_t>(s.steps)));
    o.emplace_back("warmup", Value(static_cast<std::int64_t>(s.warmup)));
    o.emplace_back("width", Value(static_cast<std::int64_t>(s.width)));
    o.emplace_back("height", Value(static_cast<std::int64_t>(s.height)));
    Array tiers;
    for (const std::string_view t : s.tiers) tiers.emplace_back(t);
    o.emplace_back("tiers", Value(std::move(tiers)));
    o.emplace_back("default_tier", Value(s.default_tier));
    Array params;
    for (const BenchParameter& p : s.parameters) {
        Object x;
        x.emplace_back("name", Value(p.name));
        x.emplace_back("default", Value(p.value));
        x.emplace_back("summary", Value(p.summary));
        params.emplace_back(std::move(x));
    }
    o.emplace_back("parameters", Value(std::move(params)));
    return Value(std::move(o));
}

bool compute_bench_list(const ListOptions& o, Value& result, Failure& f) {
    if (o.gate.empty()) {
        result = head("jage-bench-scenes");
        Array list;
        for (const BenchScene& s : bench_scenes()) list.push_back(scene_value(s));
        result.as_object().emplace_back("scenes", Value(std::move(list)));
        return true;
    }
    Value gate, cases;
    if (!read_json_file(o.gate, gate, f.message) || !bench_gate_cases(gate, o.machine, cases, f.message)) {
        f.message = o.gate + ": " + f.message;
        f.code = 2;
        return false;
    }
    result = head("jage-bench-cases");
    result.as_object().emplace_back("machine", Value(o.machine));
    result.as_object().emplace_back("cases", std::move(cases));
    return true;
}

void print_bench_list(const Value& r, bool as_json) {
    if (as_json) { print_document(r); return; }
    if (const Value* scenes = r.find("scenes"))
        for (const Value& s : scenes->as_array())
            std::printf("%s  %s  %lld steps after %lld: %s\n", s.find("name")->as_string().c_str(), s.find("product")->as_string().c_str(), static_cast<long long>(s.find("steps")->as_int()),
                        static_cast<long long>(s.find("warmup")->as_int()), s.find("summary")->as_string().c_str());
    if (const Value* cases = r.find("cases"))
        for (const Value& c : cases->as_array())
            std::printf("%s  %s%s%s\n", c.find("name")->as_string().c_str(), c.find("scene")->as_string().c_str(), c.find("skip")->is_null() ? "" : "  skipped: ",
                        c.find("skip")->is_null() ? "" : c.find("skip")->as_string().c_str());
}

// ---- run

struct RunOptions {
    std::string scene, gate, out, gated_case;  // gated_case: --case with --gate, resolved by compute from the gate file
    BenchOptions bench;
};

bool parse_bench_run(std::span<const std::string_view> args, RunOptions& o, std::string& error) {
    bool set_by_case = false;  // an option the gate's case sets
    std::string named_case;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string_view a = args[i], next = has ? args[i + 1] : std::string_view();
        std::uint32_t n = 0;
        if (a == "--case" && has && !next.empty()) { named_case = std::string(next); ++i; }
        else if (a == "--param" && has && next.find('=') != std::string_view::npos && next.find('=') > 0) {
            o.bench.parameters.emplace_back(std::string(next.substr(0, next.find('='))), std::string(next.substr(next.find('=') + 1)));
            set_by_case = true;
            ++i;
        } else if (a == "--steps" && has) {
            if (!parse_count(next, n) || n == 0) { error = "a run measures one step at least"; return false; }
            o.bench.steps = n;
            set_by_case = true;
            ++i;
        } else if (a == "--warmup" && has && parse_count(next, n)) { o.bench.warmup = n; set_by_case = true; ++i; }
        else if (a == "--size" && has) {
            if (!parse_size(next, o.bench.width, o.bench.height)) { error = "--size is WxH"; return false; }
            set_by_case = true;
            ++i;
        } else if (a == "--tier" && has) { o.bench.tier = std::string(next); set_by_case = true; ++i; }
        else if (a == "--machine" && has && !next.empty()) { o.bench.machine = std::string(next); ++i; }
        else if (a == "--device" && has && !next.empty()) { o.bench.device = std::string(next); ++i; }
        else if (a == "--long-frames") o.bench.long_frames = true;
        else if (a == "--cpu-zones" && has && (next == "on" || next == "off")) { o.bench.cpu_zones = next == "on"; ++i; }
        else if (a == "--gate" && has && !next.empty()) { o.gate = std::string(next); ++i; }
        else if (a == "--out" && has && !next.empty()) { o.out = std::string(next); ++i; }
        else if (!a.starts_with("--") && o.scene.empty()) o.scene = std::string(a);
        else { error = "unknown or incomplete argument " + std::string(a); return false; }
    }
    if (!o.gate.empty() && !named_case.empty()) {
        if (set_by_case || !o.scene.empty()) { error = "a run of the gate's case " + named_case + " takes its scene, parameters, steps, warm-up, size and tier from the gate file"; return false; }
        o.gated_case = named_case;
        return true;
    }
    if (!o.gate.empty()) { error = "--gate runs a case of the gate file: give --case"; return false; }
    o.bench.case_name = named_case;
    if (o.scene.empty()) { error = "name a scene (jage bench list), or --gate <file> --case <name>"; return false; }
    return true;
}

bool compute_bench_run(const RunOptions& o, Value& record, Failure& f) {
    // a gated run: the gate file is read and parsed once, for the case and the calm thresholds
    std::string scene_name = o.scene;
    BenchOptions options = o.bench;
    BenchCalm calm;
    if (!o.gated_case.empty()) {
        Value gate;
        if (!read_json_file(o.gate, gate, f.message) || !bench_gate_case(gate, o.gated_case, calm, scene_name, options, f.message)) { f = {2, o.gate + ": " + f.message}; return false; }
        options.machine = o.bench.machine;
        options.device = o.bench.device;
        options.cpu_zones = o.bench.cpu_zones;
        options.long_frames = o.bench.long_frames;
        options.clock = o.bench.clock;
    }
    const BenchScene* scene = find_bench_scene(scene_name);
    if (scene == nullptr) { f = {2, "no scene " + scene_name + " (jage bench list)"}; return false; }
    BenchSetup setup;
    if (!make_bench_setup(*scene, options, setup, f.message)) { f.code = 2; return false; }
    if (!o.gated_case.empty()) {
        std::string note;
        if (!wait_bench_calm(calm, f.message, note)) { f.code = 3; return false; }
        if (!note.empty()) emit(Severity::Warning, "core", "bench: " + note);
    }
    switch (run_bench_setup(*scene, setup, record, f.message)) {
        case BenchOutcome::Unsupported: f.code = 4; return false;
        case BenchOutcome::BadInput: f.code = 2; return false;
        case BenchOutcome::Failed: f.code = 1; return false;
        case BenchOutcome::Ran: break;
    }
    if (!o.out.empty() && !write_json_file(o.out, record)) { f = {1, "cannot write " + o.out}; return false; }
    return true;
}

void print_bench_run(const Value& record, const RunOptions& o, bool as_json) {
    if (as_json) { print_document(record); return; }
    if (const auto* details = record.find("facts")->find("long_frames"); details && details->find("verdict")) {
        std::printf("%s\n", details->find("verdict")->as_string().c_str());
        return;
    }
    std::printf("%s%s%s\n", bench_summary_line(record).c_str(), o.out.empty() ? "" : ": ", o.out.c_str());
}

// ---- validate

bool parse_bench_validate(std::span<const std::string_view> args, std::vector<std::string>& files, std::string& error) {
    for (const std::string_view a : args) {
        if (a.starts_with("--")) { error = "unknown argument " + std::string(a); return false; }
        files.emplace_back(a);
    }
    if (files.empty()) { error = "name the records"; return false; }
    return true;
}

bool compute_bench_validate(const std::vector<std::string>& files, Value& result, Failure& f) {
    result = head("jage-bench-validation");
    Array rows;
    bool all = true;
    for (const std::string& file : files) {
        Value r;
        std::string error;
        const bool ok = read_json_file(file, r, error) && validate_bench_record(r, error);
        all = all && ok;
        Object row;
        row.emplace_back("file", Value(file));
        row.emplace_back("valid", Value(ok));
        row.emplace_back("error", Value(error));
        rows.emplace_back(std::move(row));
    }
    result.as_object().emplace_back("records", Value(std::move(rows)));
    if (!all) f = {2, "a record does not validate"};
    return true;
}

void print_bench_validate(const Value& r, bool as_json) {
    if (as_json) { print_document(r); return; }
    for (const Value& row : r.find("records")->as_array())
        std::printf("%s: %s\n", row.find("file")->as_string().c_str(), row.find("valid")->as_bool() ? "valid" : row.find("error")->as_string().c_str());
}

// ---- compare, baseline, check

struct DataOptions {
    std::string gate, baselines, machine, out, ticket;
    bool accept = false;
    std::vector<std::string> files;
};

bool parse_bench_data(std::span<const std::string_view> args, std::string_view sub, DataOptions& o, std::string& error) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string_view a = args[i];
        if (a == "--gate" && has) o.gate = std::string(args[++i]);
        else if (a == "--baselines" && has) o.baselines = std::string(args[++i]);
        else if (a == "--machine" && has && sub == "compare") o.machine = std::string(args[++i]);
        else if (a == "--out" && has && sub == "compare") o.out = std::string(args[++i]);
        else if (a == "--ticket" && has && sub == "baseline") o.ticket = std::string(args[++i]);
        else if (a == "--accept-regression" && sub == "baseline") o.accept = true;
        else if (!a.starts_with("--")) o.files.emplace_back(a);
        else { error = "unknown or incomplete argument " + std::string(a); return false; }
    }
    if (o.gate.empty() || o.baselines.empty()) { error = "--gate and --baselines are needed"; return false; }
    if (sub != "check" && o.files.empty()) { error = "name the records"; return false; }
    if (sub == "baseline" && o.ticket.empty()) { error = "--ticket <KEY> names the ticket the baseline changes under"; return false; }
    return true;
}

bool compute_bench_data(std::string_view sub, const DataOptions& o, BenchVerdict& v, Failure& f) {
    Value gate;
    if (!read_json_file(o.gate, gate, f.message)) { f.code = 2; return false; }
    std::vector<BenchFile> records;
    if (sub != "check")
        for (const std::string& file : o.files) {
            BenchFile r;
            r.path = file;
            if (!read_json_file(file, r.value, f.message)) { f.code = 2; return false; }
            records.push_back(std::move(r));
        }
    v = sub == "compare" ? compare_bench_records(gate, o.baselines, o.machine, records, timing_asserted())
      : sub == "baseline" ? write_bench_baselines(gate, o.baselines, o.ticket, o.accept, records)
                          : check_bench_data(gate, o.baselines, o.files);
    for (const std::string& line : v.lines)
        if (line.starts_with("bench: ")) f.message += (f.message.empty() ? "" : "; ") + line.substr(7);
    if (v.code == 2 || (v.code == 1 && !f.message.empty())) { f.code = v.code; return false; }
    if (v.verdict.is_null()) {
        v.verdict = head("jage-bench-verdict");
        v.verdict.as_object().emplace_back("machine", Value(o.machine));
        v.verdict.as_object().emplace_back("cases", Value(Array{}));
    }
    Array lines;
    for (const std::string& line : v.lines)
        if (!line.starts_with("bench: ")) lines.emplace_back(line);
    v.verdict.as_object().emplace_back("lines", Value(std::move(lines)));
    if (!o.out.empty() && !write_json_file(o.out, v.verdict)) { f = {1, "cannot write " + o.out}; return false; }
    return true;
}

void print_bench_data(const BenchVerdict& v, bool as_json) {
    if (as_json) { print_document(v.verdict); return; }
    for (const std::string& line : v.lines)
        if (!line.starts_with("bench: ")) std::printf("%s\n", line.c_str());
}

// ---- the command

int fail(const Failure& f, bool as_json) {
    emit(Severity::Error, "core", "bench: " + f.message);
    if (as_json) {
        Object e;
        e.emplace_back("code", Value(static_cast<std::int64_t>(f.code)));
        e.emplace_back("status", Value(status_of(f.code)));
        e.emplace_back("message", Value(f.message));
        Object o;
        o.emplace_back("error", Value(std::move(e)));
        print_document(Value(std::move(o)));
    }
    return f.code;
}

int cmd_bench(std::span<const std::string_view> all) {
    std::vector<std::string_view> args;
    bool as_json = false;
    for (const std::string_view a : all) {
        if (a == "--json") as_json = true;
        else args.push_back(a);
    }
    if (args.empty()) return fail({2, "list, run, validate, compare, baseline or check"}, as_json);
    const std::string_view sub = args[0];
    const std::span<const std::string_view> rest = std::span<const std::string_view>(args).subspan(1);
    Failure f;
    if (sub == "list") {
        ListOptions o;
        Value r;
        if (!parse_bench_list(rest, o, f.message)) return fail({2, f.message}, as_json);
        if (!compute_bench_list(o, r, f)) return fail(f, as_json);
        print_bench_list(r, as_json);
        return 0;
    }
    if (sub == "run") {
        RunOptions o;
        Value record;
        if (!parse_bench_run(rest, o, f.message)) return fail({2, f.message}, as_json);
        if (!compute_bench_run(o, record, f)) return fail(f, as_json);
        print_bench_run(record, o, as_json);
        return 0;
    }
    if (sub == "validate") {
        std::vector<std::string> files;
        Value r;
        if (!parse_bench_validate(rest, files, f.message)) return fail({2, f.message}, as_json);
        (void)compute_bench_validate(files, r, f);
        print_bench_validate(r, as_json);
        return f.code;
    }
    if (sub == "compare" || sub == "baseline" || sub == "check") {
        DataOptions o;
        BenchVerdict v;
        if (!parse_bench_data(rest, sub, o, f.message)) return fail({2, f.message}, as_json);
        if (!compute_bench_data(sub, o, v, f)) return fail(f, as_json);
        print_bench_data(v, as_json);
        return v.code;
    }
    return fail({2, "unknown subcommand " + std::string(sub) + ": list, run, validate, compare, baseline or check"}, as_json);
}

void docs_bench(std::string& out) {
    out += "# jage bench scenes\n\nGenerated by `jage docs` from the bench scene registry (`JAGE_BENCH_SCENE`); do not edit.\n\n";
    out += "| Scene | Subsystem | Product | Steps | Warm-up | Size | Tiers | Summary |\n|---|---|---|---|---|---|---|---|\n";
    for (const BenchScene& s : bench_scenes())
        out += "| `" + std::string(s.name) + "` | " + std::string(s.subsystem) + " | " + std::string(s.product) + " | " + std::to_string(s.steps) + " | " +
               std::to_string(s.warmup) + " | " + (s.width == 0 ? std::string("none") : std::to_string(s.width) + "x" + std::to_string(s.height)) + " | " +
               (s.tiers.empty() ? std::string("none") : joined(s.tiers) + " (default " + std::string(s.default_tier) + ")") + " | " + std::string(s.summary) + " |\n";
    out += "\n## Parameters\n\n| Scene | Parameter | Default | Summary |\n|---|---|---|---|\n";
    for (const BenchScene& s : bench_scenes())
        for (const BenchParameter& p : s.parameters)
            out += "| `" + std::string(s.name) + "` | `" + std::string(p.name) + "` | " + (p.value.empty() ? std::string("none") : "`" + markdown_table_cell(p.value) + "`") + " | " + markdown_table_cell(p.summary) + " |\n";
}

// a scene on a stepped clock: step k lasts k ms, so the record's figures are known
Nanoseconds g_probe_ns = 0;
Nanoseconds probe_clock() { return g_probe_ns; }

BenchOutcome probe_scene(BenchSession& s, const void*, std::string&) {
    g_probe_ns += 5'000'000;
    s.loaded();
    std::int64_t k = 0;
    while (s.begin_step()) {
        ++k;
        g_probe_ns += k * 1'000'000;
        s.end_step();
        s.counter("k", k);
    }
    return BenchOutcome::Ran;
}

bool probe_bench_record() {
    const BenchScene scene{.name = "probe/stepped", .subsystem = "core", .product = "engine", .summary = "", .steps = 10, .warmup = 2, .run = &probe_scene};
    BenchOptions o;
    o.clock = &probe_clock;
    o.cpu_zones = false;
    o.machine = "probe";
    g_probe_ns = 0;
    Value record;
    std::string error;
    if (run_bench_scene(scene, o, record, error) != BenchOutcome::Ran) { emit(Severity::Error, "core", "bench: " + error); return false; }
    if (!validate_bench_record(record, error)) { emit(Severity::Error, "core", "bench: the probe's record does not validate: " + error); return false; }
    const Value& m = *record.find("metrics");
    const bool ok = m.find("load_ms")->as_double() == 5.0 && m.find("frame_ms")->find("p50")->as_double() == 7.0 && m.find("frame_ms")->find("max")->as_double() == 12.0;
    if (!ok) emit(Severity::Error, "core", "bench: the probe scene's record has other figures than its clock gave");
    return ok;
}

}  // namespace

bool wait_bench_calm(const BenchCalm& calm, std::string& why, std::string& note) {
    const MachineSource* s = machine_source();
    note.clear();
    if (s == nullptr || s->thermal == nullptr || s->thermal() == ThermalState::Unknown) note = "the thermal state is unknown here";
    if (s == nullptr || s->cpu == nullptr || !s->cpu().known) {
        note += (note.empty() ? "" : "; ") + std::string("the CPU times are unknown here: only the measuring lock guards the run");
        return true;
    }
    if (calm.wait_s <= 0) return true;
    const auto start = std::chrono::steady_clock::now();
    std::int64_t calm_ms = 0;
    double share = 0;
    for (;;) {
        const CpuTimes a = s->cpu();
        std::this_thread::sleep_for(std::chrono::milliseconds(calm.sample_ms));
        const CpuTimes b = s->cpu();
        // a sample in which the system's counters did not move says nothing: it neither starts nor breaks a calm stretch
        if (b.total_ns > a.total_ns && b.busy_ns >= a.busy_ns) {
            share = static_cast<double>((b.busy_ns - a.busy_ns) - (b.process_ns - a.process_ns)) / static_cast<double>(b.total_ns - a.total_ns);
            calm_ms = share <= calm.foreign_cpu_max ? calm_ms + calm.sample_ms : 0;
        }
        if (calm_ms >= calm.hold_ms) return true;
        const double waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (waited >= static_cast<double>(calm.wait_s)) {
            char text[160];
            const MachineFacts f = s->facts != nullptr ? s->facts() : MachineFacts{};
            std::snprintf(text, sizeof text, "not measured: other processes use %.0f %% of %u cores after %.0f s", share * 100, f.cores, waited);
            why = text;
            return false;
        }
    }
}

std::string bench_summary_line(const Value& record) {
    const Value* m = record.find("metrics");
    const auto find_num = [&](std::string_view group, std::string_view key) -> const Value* {
        const Value* g = m != nullptr ? m->find(group) : nullptr;
        return g != nullptr ? g->find(key) : nullptr;
    };
    const auto num = [&](std::string_view group, std::string_view key) {
        const Value* x = find_num(group, key);
        return x != nullptr ? x->as_double() : 0.0;
    };
    char gpu[48], mem[48], b[320];
    if (const Value* g = find_num("gpu_frame_ms", "p50")) std::snprintf(gpu, sizeof gpu, "GPU p50 %.3f ms", g->as_double());
    else std::snprintf(gpu, sizeof gpu, "GPU p50 not measured");
    if (const Value* d = find_num("memory", "device_bytes")) std::snprintf(mem, sizeof mem, "device memory %.1f MiB", d->as_double() / 1048576.0);
    else std::snprintf(mem, sizeof mem, "device memory not measured");
    const Value* c = record.find("case");
    std::snprintf(b, sizeof b, "%s: frame p50 %.3f ms, p99 %.3f ms, %s, load %.1f ms, %s", c != nullptr ? c->as_string().c_str() : "?",
                  num("frame_ms", "p50"), num("frame_ms", "p99"), gpu, m != nullptr && m->find("load_ms") != nullptr ? m->find("load_ms")->as_double() : 0.0, mem);
    return b;
}

}  // namespace jage::core

JAGE_COMMAND("bench", "core",
             "bench scenes: run one for fixed steps into one JSON record (frame time percentiles, GPU pass times, CPU zones, device memory, load time, machine, build), compare records with the stored baselines of the machine, store a baseline under a ticket, check the gate data",
             "list [--gate <file> [--machine <name>]] | run <scene> [--case <name>] [--param <name>=<value>]... [--steps N] [--warmup N] [--size WxH] [--tier <name>] [--machine <name>] [--device <name>] [--cpu-zones on|off] [--long-frames] [--out <file>] | run --gate <file> --case <name> [--machine <name>] [--device <name>] [--cpu-zones on|off] [--long-frames] [--out <file>] | validate <record>... | compare --gate <file> --baselines <dir> [--machine <name>] [--out <file>] <record>... | baseline --gate <file> --baselines <dir> --ticket <KEY> [--accept-regression] <record>... | check --gate <file> --baselines <dir> [<file>...]; --json prints one document",
             &jage::core::cmd_bench, Runs,
             {.values = "machine case steps warmup size tier device cpu-zones ticket",
              .paths = "gate out baselines param",
              .flags = "long-frames accept-regression json"});
JAGE_DOCS_SECTION("bench.md", &jage::core::docs_bench);
JAGE_TEST_SCENE_PROBE("bench-record", "core", &jage::core::probe_bench_record);
