// The comparison of bench records with stored baselines, the baseline writer and the data check (manual 02, "Bench comparison").
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>

#include "bench_internal.hpp"
#include "jage/core/bench.hpp"
#include "jage/core/stats.hpp"

namespace jage::core {
namespace {

using bench_detail::all_values;
using bench_detail::element;
using bench_detail::file_exists;
using bench_detail::Kind;
using bench_detail::Member;
using bench_detail::members;
using bench_detail::read_json_file;
using bench_detail::write_json_file;
using json::Array;
using json::Object;
using json::Value;

enum class RuleKind : std::uint8_t { Exact, Timing, Size, Limit };

struct Rule {
    std::string metric, case_name, machine;
    RuleKind kind = RuleKind::Timing;
    double percent = 0, spread_factor = 0, max = 0;
};

struct Gate {
    std::int64_t runs = 1;
    double foreign_cpu_max = 1;
    ThermalState thermal_max = ThermalState::Critical;
    double stale_percent = 0, stale_spread = 0;
    BenchCalm calm;
    std::vector<Rule> rules;
    std::vector<std::pair<std::string, std::string>> cases;  // name, scene
    std::vector<const Value*> case_values;
    std::vector<std::string> machines;
};

struct Metric {
    bool text = false;
    double number = 0;
    std::string str;
};
using Metrics = std::map<std::string, Metric>;

std::string fmt(double v) {
    char b[48];
    std::snprintf(b, sizeof b, "%.4g", v);
    return b;
}

std::string text_of(const Metric& m) { return m.text ? m.str : json::shortest_number(m.number); }

bool glob(std::string_view pattern, std::string_view text) {
    std::size_t p = 0, t = 0, star = std::string_view::npos, mark = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') { star = p++; mark = t; }
        else if (p < pattern.size() && pattern[p] == text[t]) { ++p; ++t; }
        else if (star != std::string_view::npos) { p = star + 1; t = ++mark; }
        else return false;
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

bool ticket_key(std::string_view k) {
    const std::size_t dash = k.find('-');
    if (dash == std::string_view::npos || dash == 0 || dash + 1 == k.size()) return false;
    for (std::size_t i = 0; i < dash; ++i)
        if (!((k[i] >= 'A' && k[i] <= 'Z') || (i > 0 && k[i] >= '0' && k[i] <= '9'))) return false;
    for (std::size_t i = dash + 1; i < k.size(); ++i)
        if (k[i] < '0' || k[i] > '9') return false;
    return true;
}

bool thermal_of(std::string_view name, ThermalState& out) {
    for (const ThermalState s : {ThermalState::Unknown, ThermalState::Nominal, ThermalState::Light, ThermalState::Moderate, ThermalState::Severe, ThermalState::Critical})
        if (thermal_state_name(s) == name) { out = s; return true; }
    return false;
}

const Value& at(const Value& v, std::string_view key) {
    static const Value none;
    const Value* x = v.find(key);
    return x != nullptr ? *x : none;
}

std::string str(const Value& v, std::string_view key) { return at(v, key).as_string(); }
bool same(const Value& a, const Value& b) { return json::write(a) == json::write(b); }

// a metric measured on a clock: a limit on it is a timing finding
bool is_time(std::string_view metric) { return metric.find("_ms") != std::string_view::npos; }

double median(std::vector<double> v) { return quantile_nearest_rank(v, 0.5); }

double spread_of(const std::vector<double>& v) { return v.empty() ? 0.0 : *std::max_element(v.begin(), v.end()) - *std::min_element(v.begin(), v.end()); }

// ---- the gate file

constexpr std::string_view kThermalNames[] = {"unknown", "nominal", "light", "moderate", "severe", "critical"};
constexpr std::string_view kRuleKinds[] = {"exact", "timing", "size", "limit"};
constexpr Member kGate[] = {{"format", Kind::Text}, {"version", Kind::Integer}, {"note", Kind::Text, true}, {"runs", Kind::Integer}, {"prime", Kind::Integer},
                            {"valid", Kind::Object}, {"calm", Kind::Object}, {"stale", Kind::Object}, {"rules", Kind::Array}, {"cases", Kind::Array}, {"machines", Kind::Object}};
constexpr Member kValid[] = {{"foreign_cpu_max", Kind::Number}, {"thermal_max", Kind::Text, false, kThermalNames}};
constexpr Member kCalm[] = {{"foreign_cpu_max", Kind::Number}, {"sample_ms", Kind::Integer}, {"hold_ms", Kind::Integer}, {"wait_s", Kind::Integer}};
constexpr Member kStale[] = {{"percent", Kind::Number}, {"spread_factor", Kind::Number}};
constexpr Member kRuleExact[] = {{"metric", Kind::Text}, {"kind", Kind::Text, false, kRuleKinds}, {"case", Kind::Text, true}, {"machine", Kind::Text, true}};
constexpr Member kRuleSpread[] = {{"metric", Kind::Text}, {"kind", Kind::Text, false, kRuleKinds}, {"percent", Kind::Number}, {"spread_factor", Kind::Number}, {"case", Kind::Text, true}, {"machine", Kind::Text, true}};
constexpr Member kRuleLimit[] = {{"metric", Kind::Text}, {"kind", Kind::Text, false, kRuleKinds}, {"max", Kind::Number}, {"case", Kind::Text, true}, {"machine", Kind::Text, true}};
constexpr Member kCase[] = {{"name", Kind::Text}, {"scene", Kind::Text}, {"parameters", Kind::Object, true}, {"steps", Kind::Integer, true}, {"warmup", Kind::Integer, true},
                            {"width", Kind::Integer, true}, {"height", Kind::Integer, true}, {"tier", Kind::Text, true}};
constexpr Member kGateMachine[] = {{"skip", Kind::Array}};
constexpr Member kSkip[] = {{"case", Kind::Text}, {"reason", Kind::Text}};

bool parse_gate(const Value& g, Gate& out, std::string& error) {
    if (!bench_document_head(g, "jage-bench-gate", 1, error) || !members(g, "", kGate, error) || !members(at(g, "valid"), "valid", kValid, error) ||
        !members(at(g, "calm"), "calm", kCalm, error) || !members(at(g, "stale"), "stale", kStale, error))
        return false;
    out.runs = at(g, "runs").as_int();
    if (out.runs < 1) { error = "runs is a count of one at least"; return false; }
    (void)thermal_of(str(at(g, "valid"), "thermal_max"), out.thermal_max);
    out.foreign_cpu_max = at(at(g, "valid"), "foreign_cpu_max").as_double();
    out.stale_percent = at(at(g, "stale"), "percent").as_double();
    out.stale_spread = at(at(g, "stale"), "spread_factor").as_double();
    const Value& c = at(g, "calm");
    out.calm = BenchCalm{at(c, "foreign_cpu_max").as_double(), at(c, "sample_ms").as_int(), at(c, "hold_ms").as_int(), at(c, "wait_s").as_int()};
    if (out.calm.sample_ms < 1 || out.calm.hold_ms < 0 || out.calm.wait_s < 0) { error = "calm.sample_ms is 1 at least, calm.hold_ms and calm.wait_s 0 at least"; return false; }
    const Array& rules = at(g, "rules").as_array();
    for (std::size_t i = 0; i < rules.size(); ++i) {
        const std::string path = element("rules", i);
        const std::string kind = rules[i].type() == json::Type::Object ? str(rules[i], "kind") : std::string();
        Rule rule;
        if (kind == "exact") rule.kind = RuleKind::Exact;
        else if (kind == "timing") rule.kind = RuleKind::Timing;
        else if (kind == "size") rule.kind = RuleKind::Size;
        else if (kind == "limit") rule.kind = RuleKind::Limit;
        else { error = path + ".kind is " + kind + ", not one of exact, timing, size, limit"; return false; }
        const std::span<const Member> schema = rule.kind == RuleKind::Exact ? std::span<const Member>(kRuleExact)
                                             : rule.kind == RuleKind::Limit ? std::span<const Member>(kRuleLimit)
                                                                            : std::span<const Member>(kRuleSpread);
        if (!members(rules[i], path, schema, error)) return false;
        rule.metric = str(rules[i], "metric");
        rule.case_name = str(rules[i], "case");
        rule.machine = str(rules[i], "machine");
        rule.percent = at(rules[i], "percent").as_double();
        rule.spread_factor = at(rules[i], "spread_factor").as_double();
        rule.max = at(rules[i], "max").as_double();
        if (rule.metric.empty()) { error = path + ".metric is empty"; return false; }
        out.rules.push_back(std::move(rule));
    }
    const Array& cases = at(g, "cases").as_array();
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const std::string path = element("cases", i);
        if (!members(cases[i], path, kCase, error)) return false;
        if (const Value* p = cases[i].find("parameters"); p != nullptr && !all_values(*p, path + ".parameters", Kind::Text, error)) return false;
        const std::string name = str(cases[i], "name");
        if (!bench_name_valid(name)) { error = path + ".name " + name + " is not [a-z0-9-]+"; return false; }
        if (std::any_of(out.cases.begin(), out.cases.end(), [&](const auto& x) { return x.first == name; })) { error = path + ": the case " + name + " is named twice"; return false; }
        out.cases.emplace_back(name, str(cases[i], "scene"));
        out.case_values.push_back(&cases[i]);
    }
    const Object& machines = at(g, "machines").as_object();
    for (const auto& [name, m] : machines) {
        const std::string path = "machines." + name;
        if (!bench_name_valid(name)) { error = path + ": the name is not [a-z0-9-]+"; return false; }
        if (!members(m, path, kGateMachine, error)) return false;
        const Array& skip = at(m, "skip").as_array();
        for (std::size_t i = 0; i < skip.size(); ++i)
            if (!members(skip[i], element(path + ".skip", i), kSkip, error)) return false;
        out.machines.push_back(name);
    }
    return true;
}

// the first rule of the kinds asked for that names the metric, for this case and machine
const Rule* rule_for(const Gate& g, std::string_view metric, std::string_view case_name, std::string_view machine, bool limits) {
    for (const Rule& r : g.rules) {
        if ((r.kind == RuleKind::Limit) != limits) continue;
        if (!r.case_name.empty() && r.case_name != case_name) continue;
        if (!r.machine.empty() && r.machine != machine) continue;
        if (glob(r.metric, metric)) return &r;
    }
    return nullptr;
}

// ---- records

Metrics flatten(const Value& record) {
    Metrics out;
    const auto number = [&](std::string name, const Value& v) { if (v.is_number()) out[std::move(name)] = Metric{false, v.as_double(), {}}; };
    const Value& m = at(record, "metrics");
    number("load_ms", at(m, "load_ms"));
    for (const char* group : {"frame_ms", "gpu_frame_ms"})
        if (const Value& gv = at(m, group); gv.type() == json::Type::Object)
            for (const auto& [k, v] : gv.as_object()) number(std::string(group) + "." + k, v);
    const Array& gpu_passes = at(m, "gpu_passes").as_array();
    for (const Value& p : gpu_passes) number("gpu_pass." + str(p, "name") + ".p50_ms", at(p, "p50_ms"));
    const Array& cpu_zones = at(m, "cpu_zones").as_array();
    for (const Value& z : cpu_zones) number("cpu_zone." + str(z, "path") + ".mean_ms", at(z, "mean_ms"));
    if (const Value& counters = at(m, "counters"); counters.type() == json::Type::Object)
        for (const auto& [name, c] : counters.as_object())
            for (const auto& [k, v] : c.as_object()) number("counter." + name + "." + k, v);
    const Value& mem = at(m, "memory");
    number("memory.device_bytes", at(mem, "device_bytes"));
    if (const Value& parts = at(mem, "parts"); parts.type() == json::Type::Object)
        for (const auto& [k, v] : parts.as_object()) number("memory.part." + k, v);
    if (const Value& results = at(record, "results"); results.type() == json::Type::Object)
        for (const auto& [k, v] : results.as_object()) out["result." + k] = Metric{true, 0, v.as_string()};
    return out;
}

// what makes two runs comparable: the first field that differs with both values; an empty field when none does
struct Difference {
    std::string field, a, b;
};

std::string line_of(const Value& v) {
    std::string s = json::write_line(v);
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

Difference difference(const Value& a, const Value& b) {
    for (const char* f : {"scene", "parameters", "run"})
        if (!same(at(a, f), at(b, f))) return {f, line_of(at(a, f)), line_of(at(b, f))};
    for (const char* f : {"type", "profile", "sanitizer"})
        if (!same(at(at(a, "build"), f), at(at(b, "build"), f))) return {"build." + std::string(f), line_of(at(at(a, "build"), f)), line_of(at(at(b, "build"), f))};
    return {};
}

std::string hardware(const Value& machine) {
    return str(machine, "model") + ", " + std::to_string(at(machine, "cores").as_int()) + " cores, " + std::to_string(at(machine, "memory_bytes").as_int()) + " bytes, " +
           (str(machine, "gpu").empty() ? std::string("no GPU") : str(machine, "gpu")) + " (" + str(machine, "backend") + ")";
}

bool same_hardware(const Value& a, const Value& b) {
    for (const char* f : {"model", "cores", "memory_bytes", "gpu", "backend"})
        if (!same(at(a, f), at(b, f))) return false;
    return true;
}

// the reason a record does not count, empty when it does
std::string invalid(const Gate& g, const Value& record) {
    const Value& c = at(record, "conditions");
    const double foreign = at(c, "foreign_cpu").as_double();
    if (foreign > g.foreign_cpu_max) return "other processes used " + fmt(foreign * 100) + " % of the cores (at most " + fmt(g.foreign_cpu_max * 100) + " %)";
    for (const char* f : {"thermal_before", "thermal_after"}) {
        ThermalState s = ThermalState::Unknown;
        if (thermal_of(str(c, f), s) && s > g.thermal_max) return std::string(f) + " " + str(c, f) + " (at most " + std::string(thermal_state_name(g.thermal_max)) + ")";
    }
    return {};
}

// what a valid record could not show: an unknown CPU share or thermal state
std::string unseen(const Value& record) {
    const Value& c = at(record, "conditions");
    std::string out;
    if (at(c, "foreign_cpu").as_double() < 0) out = "the foreign CPU share";
    if (str(c, "thermal_before") == "unknown" || str(c, "thermal_after") == "unknown") out += (out.empty() ? "" : " and ") + std::string("the thermal state");
    return out;
}

struct Group {
    std::string case_name;
    std::vector<const BenchFile*> records;
};

std::vector<Group> by_case(std::span<const BenchFile> records) {
    std::vector<Group> out;
    for (const BenchFile& r : records) {
        const std::string c = str(r.value, "case");
        auto g = std::find_if(out.begin(), out.end(), [&](const Group& x) { return x.case_name == c; });
        if (g == out.end()) { out.push_back(Group{c, {}}); g = out.end() - 1; }
        g->records.push_back(&r);
    }
    std::sort(out.begin(), out.end(), [](const Group& a, const Group& b) { return a.case_name < b.case_name; });
    return out;
}

BenchVerdict bad(std::string line) {
    BenchVerdict v;
    v.code = 2;
    v.lines.push_back("bench: " + std::move(line));
    return v;
}

// every record validates, no file is named twice and no two records are one run given twice
bool usable(std::span<const BenchFile> records, BenchVerdict& v) {
    for (std::size_t i = 0; i < records.size(); ++i) {
        std::string error;
        if (!validate_bench_record(records[i].value, error)) { v = bad(records[i].path + ": " + error); return false; }
        for (std::size_t j = 0; j < i; ++j) {
            if (records[j].path == records[i].path) { v = bad(records[i].path + " is named twice"); return false; }
            if (same(at(records[j].value, "metrics"), at(records[i].value, "metrics"))) {
                v = bad(records[j].path + " and " + records[i].path + " hold the same metrics: one run given twice");
                return false;
            }
        }
    }
    return true;
}

// ---- the one judgement of a number against stored runs, for compare, baseline and check

bool worse(double now, const std::vector<double>& ref, double percent, double factor) {
    const double was = median(ref), spread = spread_of(ref);
    return now > was * (1 + percent / 100.0) && now > was + factor * spread;
}

std::string finding(const std::string& case_name, const std::string& metric, double now, const std::vector<double>& ref, const Rule& r) {
    const double was = median(ref), spread = spread_of(ref);
    const double limit_percent = was * (1 + r.percent / 100.0), limit_spread = was + r.spread_factor * spread;
    return case_name + " " + metric + ": " + fmt(now) + " against the baseline " + fmt(was) + " (runs " + fmt(*std::min_element(ref.begin(), ref.end())) + " to " +
           fmt(*std::max_element(ref.begin(), ref.end())) + "), threshold: worse by more than " + fmt(r.percent) + " % (" + fmt(limit_percent) + ") and by more than " +
           fmt(r.spread_factor) + " x the spread " + fmt(spread) + " (" + fmt(limit_spread) + ")";
}

std::vector<double> numbers(const Value& list) {
    std::vector<double> v;
    if (list.type() == json::Type::Array)
        for (const Value& x : list.as_array()) v.push_back(x.as_double());
    return v;
}

// ---- baseline files

constexpr Member kBaseline[] = {{"format", Kind::Text}, {"version", Kind::Integer}, {"record_version", Kind::Integer}, {"case", Kind::Text}, {"ticket", Kind::Text},
                                {"machine", Kind::Object}, {"scene", Kind::Text}, {"parameters", Kind::Object}, {"run", Kind::Object}, {"build", Kind::Object},
                                {"metrics", Kind::Object}, {"exact", Kind::Object}, {"replaced", Kind::ObjectOrNull}, {"accepted", Kind::Array}};
constexpr Member kBaselineMachine[] = {{"name", Kind::Text}, {"model", Kind::Text}, {"processor", Kind::Text}, {"cores", Kind::Integer}, {"memory_bytes", Kind::Integer},
                                       {"os", Kind::Text}, {"gpu", Kind::Text}, {"backend", Kind::Text}};
constexpr Member kBaselineRun[] = {{"steps", Kind::Integer}, {"warmup", Kind::Integer}, {"width", Kind::Integer}, {"height", Kind::Integer}, {"tier", Kind::Text},
                                   {"surface", Kind::Text}, {"fixed_hz", Kind::Integer}};
constexpr Member kBaselineBuild[] = {{"commit", Kind::Text}, {"type", Kind::Text}, {"compiler", Kind::Text}, {"profile", Kind::Text}, {"sanitizer", Kind::Text}};
constexpr Member kReplaced[] = {{"commit", Kind::Text}, {"metrics", Kind::Object}, {"exact", Kind::Object}};
constexpr Member kAccepted[] = {{"metric", Kind::Text}, {"was", Kind::Any}, {"now", Kind::Any}, {"ticket", Kind::Text}};

bool number_lists(const Value& v, std::string_view path, std::string& error) {
    for (const auto& [metric, list] : v.as_object()) {
        bool ok = list.type() == json::Type::Array && !list.as_array().empty();
        if (ok)
            for (const Value& x : list.as_array()) ok = ok && x.is_number();
        if (!ok) { error = std::string(path) + "." + metric + " is not a list of numbers"; return false; }
    }
    return true;
}

// a baseline file read strictly: the head first, then every member
bool valid_baseline(const Value& b, std::string& error) {
    if (!bench_document_head(b, "jage-bench-baseline", 1, error) || !members(b, "", kBaseline, error) || !members(at(b, "machine"), "machine", kBaselineMachine, error) ||
        !members(at(b, "run"), "run", kBaselineRun, error) || !members(at(b, "build"), "build", kBaselineBuild, error) ||
        !all_values(at(b, "parameters"), "parameters", Kind::Text, error) || !all_values(at(b, "exact"), "exact", Kind::Text, error) || !number_lists(at(b, "metrics"), "metrics", error))
        return false;
    if (const Value& r = at(b, "replaced"); r.type() == json::Type::Object &&
        (!members(r, "replaced", kReplaced, error) || !number_lists(at(r, "metrics"), "replaced.metrics", error) || !all_values(at(r, "exact"), "replaced.exact", Kind::Text, error)))
        return false;
    const Array& accepted = at(b, "accepted").as_array();
    for (std::size_t i = 0; i < accepted.size(); ++i)
        if (!members(accepted[i], element("accepted", i), kAccepted, error)) return false;
    return true;
}

// The regressions of `now` (number lists and exact texts) against `was` by the gate's rules: a worse number, a changed exact value and a
// metric that `was` holds and `now` lacks. The one rule for baseline and check.
std::vector<std::pair<std::string, std::string>> regressions(const Gate& gate, std::string_view case_name, std::string_view machine, const Value& was_metrics,
                                                             const Value& was_exact, const std::map<std::string, std::vector<double>>& now_metrics,
                                                             const std::map<std::string, std::string>& now_exact) {
    std::vector<std::pair<std::string, std::string>> out;  // metric, "was against now"
    if (was_metrics.type() == json::Type::Object)
        for (const auto& [metric, list] : was_metrics.as_object()) {
            const Rule* r = rule_for(gate, metric, case_name, machine, false);
            if (r == nullptr || r->kind == RuleKind::Exact) continue;
            const std::vector<double> ref = numbers(list);
            const auto it = now_metrics.find(metric);
            if (it == now_metrics.end()) { out.emplace_back(metric, fmt(median(ref)) + " against absent"); continue; }
            if (worse(median(it->second), ref, r->percent, r->spread_factor)) out.emplace_back(metric, fmt(median(ref)) + " against " + fmt(median(it->second)));
        }
    if (was_exact.type() == json::Type::Object)
        for (const auto& [metric, value] : was_exact.as_object()) {
            const auto it = now_exact.find(metric);
            if (it == now_exact.end()) out.emplace_back(metric, value.as_string() + " against absent");
            else if (it->second != value.as_string()) out.emplace_back(metric, value.as_string() + " against " + it->second);
        }
    return out;
}

Value verdict_value(std::string_view machine, const std::vector<std::pair<std::string, std::pair<std::string, std::vector<std::string>>>>& cases) {
    Object o;
    o.emplace_back("format", Value("jage-bench-verdict"));
    o.emplace_back("version", Value(std::int64_t{1}));
    o.emplace_back("machine", Value(machine));
    Array list;
    for (const auto& [name, status_lines] : cases) {
        Object c;
        c.emplace_back("case", Value(name));
        c.emplace_back("status", Value(status_lines.first));
        Array lines;
        for (const std::string& l : status_lines.second) lines.emplace_back(l);
        c.emplace_back("lines", Value(std::move(lines)));
        list.emplace_back(std::move(c));
    }
    o.emplace_back("cases", Value(std::move(list)));
    return Value(std::move(o));
}

}  // namespace

std::string bench_baseline_path(std::string_view baselines, std::string_view machine, std::string_view case_name) {
    return std::string(baselines) + "/" + std::string(machine) + "." + std::string(case_name) + ".json";
}

BenchVerdict compare_bench_records(const Value& gate_value, std::string_view baselines, std::string_view machine_given, std::span<const BenchFile> records,
                                   bool timing_asserted) {
    Gate gate;
    std::string error;
    if (!parse_gate(gate_value, gate, error)) return bad(error);
    BenchVerdict v;
    if (records.empty()) return bad("name the records");
    if (!usable(records, v)) return v;
    const std::string machine = str(at(records.front().value, "machine"), "name");
    for (const BenchFile& r : records) {
        const std::string other = str(at(r.value, "machine"), "name");
        if (other != machine) return bad("the records are of " + machine + " and " + other + ": compare one machine");
        if (!bench_name_valid(str(r.value, "case"))) return bad(r.path + ": the case " + str(r.value, "case") + " is not [a-z0-9-]+: name it with --case");
        if (!at(at(r.value, "conditions"), "timing_asserted").as_bool()) timing_asserted = false;
    }
    if (!machine_given.empty() && machine_given != machine) return bad("the records are of " + machine + ", not of " + std::string(machine_given));
    bool any_regression = false, any_not_measured = false;
    std::vector<std::pair<std::string, std::pair<std::string, std::vector<std::string>>>> cases;
    for (const Group& group : by_case(records)) {
        std::vector<std::string> lines;
        std::string status = "held";
        const auto say = [&](std::string line) { v.lines.push_back(line); lines.push_back(std::move(line)); };
        const Value& first = group.records.front()->value;
        for (const BenchFile* r : group.records) {
            if (const Difference d = difference(r->value, first); !d.field.empty()) return bad(group.case_name + ": the records ran with " + d.field + " " + d.a + " and " + d.b);
            if (!same_hardware(at(r->value, "machine"), at(first, "machine"))) return bad(group.case_name + ": " + r->path + " ran on " + hardware(at(r->value, "machine")) + ", " +
                                                                                           group.records.front()->path + " on " + hardware(at(first, "machine")));
        }
        std::vector<const BenchFile*> valid;
        for (const BenchFile* r : group.records) {
            const std::string why = invalid(gate, r->value);
            if (why.empty()) valid.push_back(r);
            else say("dropped " + r->path + ": " + why);
            if (const std::string blind = unseen(r->value); why.empty() && !blind.empty()) say("note " + r->path + ": " + blind + " is unknown here, the record counts");
        }
        std::vector<Metrics> flats;
        for (const BenchFile* r : valid) flats.push_back(flatten(r->value));
        const auto values_of = [&](const std::string& metric) {
            std::vector<double> out;
            for (const Metrics& f : flats)
                if (const auto it = f.find(metric); it != f.end() && !it->second.text) out.push_back(it->second.number);
            return out;
        };
        if (static_cast<std::int64_t>(valid.size()) < gate.runs) {
            say("not measured " + group.case_name + ": " + std::to_string(valid.size()) + " valid records, the gate takes the median of " + std::to_string(gate.runs));
            cases.push_back({group.case_name, {"not_measured", lines}});
            any_not_measured = true;
            continue;
        }
        // limits hold with or without a baseline; a limit on a time is a timing finding
        std::map<std::string, bool> seen;
        for (const Metrics& f : flats)
            for (const auto& [metric, m] : f) seen.emplace(metric, false);
        for (const auto& [metric, unused] : seen) {
            const Rule* r = rule_for(gate, metric, group.case_name, machine, true);
            const std::vector<double> vals = values_of(metric);
            if (r == nullptr || vals.empty()) continue;
            if (const double now = median(vals); now > r->max) {
                const std::string text = "LIMIT " + group.case_name + " " + metric + ": " + fmt(now) + ", threshold: at most " + fmt(r->max);
                if (is_time(metric) && !timing_asserted) say("reported (JAGE_TIMING_ASSERT=0) " + text);
                else { say(text); status = "regression"; }
            }
        }
        const std::string path = bench_baseline_path(baselines, machine, group.case_name);
        if (!file_exists(path)) {
            say("no baseline for " + machine + ": recorded only (" + group.case_name + ", " + std::to_string(group.records.size()) + " records)");
            if (status == "held") status = "recorded";
            any_regression = any_regression || status == "regression";
            cases.push_back({group.case_name, {status, lines}});
            continue;
        }
        Value base;
        if (!read_json_file(path, base, error)) return bad(error);
        if (!valid_baseline(base, error)) return bad(path + ": " + error);
        if (at(base, "record_version").as_int() != at(first, "version").as_int())
            return bad("the baseline of " + group.case_name + " on " + machine + " holds record version " + std::to_string(at(base, "record_version").as_int()) + ", the records are version " +
                       std::to_string(at(first, "version").as_int()) + ": measure the baseline again (jage bench baseline)");
        if (const Difference d = difference(first, base); !d.field.empty()) return bad(group.case_name + ": the records ran with " + d.field + " " + d.a + ", the baseline with " + d.b);
        for (const BenchFile* r : group.records)
            if (!same_hardware(at(r->value, "machine"), at(base, "machine")))
                return bad("the baseline of " + machine + " was measured on " + hardware(at(base, "machine")) + "; " + r->path + " is of " + hardware(at(r->value, "machine")));
        if (str(at(first, "machine"), "os") != str(at(base, "machine"), "os"))
            say("note " + group.case_name + ": the baseline ran on " + str(at(base, "machine"), "os") + ", the records on " + str(at(first, "machine"), "os"));
        bool stale = false;
        const Value& base_metrics = at(base, "metrics");
        for (const auto& [metric, list] : base_metrics.as_object()) {
            const Rule* r = rule_for(gate, metric, group.case_name, machine, false);
            if (r == nullptr || r->kind == RuleKind::Exact) continue;
            const std::vector<double> ref = numbers(list), vals = values_of(metric);
            if (vals.empty()) { say("REGRESSION " + group.case_name + " " + metric + ": in the baseline, in no record"); status = "regression"; continue; }
            const double now = median(vals), was = median(ref), spread = spread_of(ref);
            if (worse(now, ref, r->percent, r->spread_factor)) {
                if (r->kind == RuleKind::Timing && !timing_asserted) say("reported (JAGE_TIMING_ASSERT=0) " + finding(group.case_name, metric, now, ref, *r));
                else { say("REGRESSION " + finding(group.case_name, metric, now, ref, *r)); status = "regression"; }
            } else if (now < was * (1 - gate.stale_percent / 100.0) && now < was - gate.stale_spread * spread) {
                say("stale " + group.case_name + " " + metric + ": " + fmt(now) + " against the baseline " + fmt(was) + ": faster, the baseline can be measured again");
                stale = true;
            }
        }
        const Value& base_exact = at(base, "exact");
        for (const auto& [metric, expected] : base_exact.as_object()) {
            const Rule* r = rule_for(gate, metric, group.case_name, machine, false);
            if (r == nullptr || r->kind != RuleKind::Exact) continue;
            bool found = false;
            for (const Metrics& f : flats) {
                const auto it = f.find(metric);
                if (it == f.end()) continue;
                found = true;
                if (text_of(it->second) != expected.as_string()) {
                    say("REGRESSION " + group.case_name + " " + metric + ": " + text_of(it->second) + " against the baseline " + expected.as_string() + ", threshold: equal");
                    status = "regression";
                    break;
                }
            }
            if (!found) { say("REGRESSION " + group.case_name + " " + metric + ": in the baseline, in no record"); status = "regression"; }
        }
        for (const auto& [metric, unused] : seen) {
            const Rule* r = rule_for(gate, metric, group.case_name, machine, false);
            if (r == nullptr) continue;
            const bool in_base = r->kind == RuleKind::Exact ? base_exact.find(metric) != nullptr : base_metrics.find(metric) != nullptr;
            if (!in_base) say("note " + group.case_name + " " + metric + ": not in the baseline");
        }
        if (status == "held" && stale) status = "stale";
        say(group.case_name + " on " + machine + ": " + status + " (" + std::to_string(valid.size()) + " records)");
        any_regression = any_regression || status == "regression";
        cases.push_back({group.case_name, {status, lines}});
    }
    v.code = any_regression ? 1 : any_not_measured ? 3 : 0;
    v.verdict = verdict_value(machine, cases);
    return v;
}

BenchVerdict write_bench_baselines(const Value& gate_value, std::string_view baselines, std::string_view ticket, bool accept_regression, std::span<const BenchFile> records) {
    Gate gate;
    std::string error;
    if (!parse_gate(gate_value, gate, error)) return bad(error);
    if (!ticket_key(ticket)) return bad("--ticket takes a ticket key such as GAME-1180, not '" + std::string(ticket) + "'");
    BenchVerdict v;
    if (records.empty()) return bad("name the records");
    if (!usable(records, v)) return v;
    // every case is judged before any file is written: all are written or none
    std::vector<std::pair<std::string, Value>> files;
    for (const Group& group : by_case(records)) {
        const Value& first = group.records.front()->value;
        const std::string machine = str(at(first, "machine"), "name");
        if (!bench_name_valid(group.case_name)) return bad("the case " + group.case_name + " is not [a-z0-9-]+: name it with --case");
        for (const BenchFile* r : group.records) {
            if (str(at(r->value, "machine"), "name") != machine) return bad(group.case_name + ": the records are of " + machine + " and " + str(at(r->value, "machine"), "name"));
            if (str(at(r->value, "build"), "commit") != str(at(first, "build"), "commit")) return bad(group.case_name + ": the records are of the commits " + str(at(first, "build"), "commit") + " and " + str(at(r->value, "build"), "commit"));
            if (const Difference d = difference(r->value, first); !d.field.empty()) return bad(group.case_name + ": the records ran with " + d.field + " " + d.a + " and " + d.b);
            if (!same_hardware(at(r->value, "machine"), at(first, "machine"))) return bad(group.case_name + ": the records ran on other hardware");
        }
        std::vector<const BenchFile*> valid;
        for (const BenchFile* r : group.records)
            if (invalid(gate, r->value).empty()) valid.push_back(r);
        if (static_cast<std::int64_t>(valid.size()) < gate.runs)
            return bad(group.case_name + ": " + std::to_string(valid.size()) + " valid records, a baseline takes " + std::to_string(gate.runs));
        std::vector<Metrics> flats;
        for (const BenchFile* r : valid) flats.push_back(flatten(r->value));
        std::map<std::string, std::vector<double>> metrics;
        std::map<std::string, std::string> exact;
        for (const auto& [metric, m] : flats.front()) {
            const Rule* r = rule_for(gate, metric, group.case_name, machine, false);
            if (r == nullptr) continue;
            if (r->kind == RuleKind::Exact) {
                std::string seen;
                bool equal = true;
                for (const Metrics& f : flats) {
                    const auto it = f.find(metric);
                    const std::string t = it != f.end() ? text_of(it->second) : std::string("absent");
                    seen += (seen.empty() ? "" : ", ") + t;
                    equal = equal && t == text_of(m);
                }
                if (!equal) {
                    v.code = 1;
                    v.lines.push_back("bench: " + group.case_name + " " + metric + " differs between the runs (" + seen + "): it is not exact, give it a percent rule");
                    return v;
                }
                exact[metric] = text_of(m);
            } else {
                for (const Metrics& f : flats)
                    if (const auto it = f.find(metric); it != f.end() && !it->second.text) metrics[metric].push_back(it->second.number);
            }
        }
        const std::string path = bench_baseline_path(baselines, machine, group.case_name);
        Value replaced, old;
        Array accepted;
        if (file_exists(path)) {
            if (!read_json_file(path, old, error)) return bad(error);
            if (!valid_baseline(old, error)) return bad(path + ": " + error);
            const auto worse_ones = regressions(gate, group.case_name, machine, at(old, "metrics"), at(old, "exact"), metrics, exact);
            if (!worse_ones.empty() && !accept_regression) {
                std::string list;
                for (const auto& [metric, text] : worse_ones) list += (list.empty() ? "" : "; ") + group.case_name + " " + metric + ": " + text;
                v.code = 1;
                v.lines.push_back("bench: the new baseline of " + group.case_name + " on " + machine + " is worse (" + list + "); --accept-regression writes it with the ticket");
                return v;
            }
            for (const auto& [metric, text] : worse_ones) {
                Object a;
                a.emplace_back("metric", Value(metric));
                const std::size_t split = text.find(" against ");
                a.emplace_back("was", Value(text.substr(0, split)));
                a.emplace_back("now", Value(text.substr(split + 9)));
                a.emplace_back("ticket", Value(ticket));
                accepted.emplace_back(std::move(a));
            }
            Object r;
            r.emplace_back("commit", Value(str(at(old, "build"), "commit")));
            r.emplace_back("metrics", at(old, "metrics"));
            r.emplace_back("exact", at(old, "exact"));
            replaced = Value(std::move(r));
        }
        Object b;
        b.emplace_back("format", Value("jage-bench-baseline"));
        b.emplace_back("version", Value(std::int64_t{1}));
        b.emplace_back("record_version", at(first, "version"));
        b.emplace_back("case", Value(group.case_name));
        b.emplace_back("ticket", Value(ticket));
        Object m;
        for (const char* f : {"name", "model", "processor", "cores", "memory_bytes", "os", "gpu", "backend"}) m.emplace_back(f, at(at(first, "machine"), f));
        b.emplace_back("machine", Value(std::move(m)));
        b.emplace_back("scene", at(first, "scene"));
        b.emplace_back("parameters", at(first, "parameters"));
        b.emplace_back("run", at(first, "run"));
        Object build;
        for (const char* f : {"commit", "type", "compiler", "profile", "sanitizer"}) build.emplace_back(f, at(at(first, "build"), f));
        b.emplace_back("build", Value(std::move(build)));
        Object mv;
        for (const auto& [metric, list] : metrics) {
            Array a;
            for (const double x : list) a.emplace_back(x);
            mv.emplace_back(metric, Value(std::move(a)));
        }
        b.emplace_back("metrics", Value(std::move(mv)));
        Object ev;
        for (const auto& [metric, text] : exact) ev.emplace_back(metric, Value(text));
        b.emplace_back("exact", Value(std::move(ev)));
        const std::size_t accepted_count = accepted.size();
        b.emplace_back("replaced", std::move(replaced));
        b.emplace_back("accepted", Value(std::move(accepted)));
        files.emplace_back(path, Value(std::move(b)));
        v.lines.push_back("wrote " + path + (accepted_count == 0 ? std::string() : " with " + std::to_string(accepted_count) + " accepted regressions"));
    }
    for (const auto& [path, document] : files)
        if (!write_json_file(path, document)) { v.code = 1; v.lines.push_back("bench: cannot write " + path); return v; }
    return v;
}

BenchVerdict check_bench_data(const Value& gate_value, std::string_view baselines, std::span<const std::string> files) {
    Gate gate;
    std::string error;
    if (!parse_gate(gate_value, gate, error)) return bad(error);
    BenchVerdict v;
    const auto problem = [&](std::string line) { v.lines.push_back(std::move(line)); v.code = 1; };
    for (std::size_t i = 0; i < gate.cases.size(); ++i) {
        const auto& [name, scene_name] = gate.cases[i];
        const BenchScene* scene = find_bench_scene(scene_name);
        if (scene == nullptr) { problem("gate: the case " + name + " runs the scene " + scene_name + ", which this build does not register"); continue; }
        const Value& params = at(*gate.case_values[i], "parameters");
        if (params.type() == json::Type::Object)
            for (const auto& [k, x] : params.as_object())
                if (std::none_of(scene->parameters.begin(), scene->parameters.end(), [&](const BenchParameter& p) { return p.name == k; }))
                    problem("gate: the case " + name + " sets " + k + ", which " + scene_name + " does not have");
    }
    std::size_t checked = 0;
    std::vector<std::string> known;
    for (const std::string& machine : gate.machines)
        for (const auto& [case_name, scene_name] : gate.cases) {
            const std::string path = bench_baseline_path(baselines, machine, case_name);
            known.push_back(machine + "." + case_name + ".json");
            if (!file_exists(path)) continue;
            ++checked;
            Value b;
            if (!read_json_file(path, b, error)) { problem(error); continue; }
            if (!valid_baseline(b, error)) { problem(path + ": " + error); continue; }
            if (at(b, "record_version").as_int() != 1) problem(path + ": record version " + std::to_string(at(b, "record_version").as_int()) + ", this binary writes 1");
            if (str(b, "case") != case_name || str(at(b, "machine"), "name") != machine) problem(path + ": holds the case " + str(b, "case") + " of " + str(at(b, "machine"), "name"));
            const Object& b_metrics = at(b, "metrics").as_object();
            for (const auto& [metric, list] : b_metrics)
                if (static_cast<std::int64_t>(numbers(list).size()) < gate.runs) problem(path + " " + metric + ": " + std::to_string(numbers(list).size()) + " values, the gate takes " + std::to_string(gate.runs));
            const Array& accepted = at(b, "accepted").as_array();
            for (const Value& a : accepted)
                if (!ticket_key(str(a, "ticket"))) problem(path + ": the accepted " + str(a, "metric") + " has no ticket key");
            const Value& replaced = at(b, "replaced");
            if (replaced.type() != json::Type::Object) continue;
            std::map<std::string, std::vector<double>> now_metrics;
            for (const auto& [metric, list] : b_metrics) now_metrics[metric] = numbers(list);
            std::map<std::string, std::string> now_exact;
            const Object& b_exact = at(b, "exact").as_object();
            for (const auto& [metric, text] : b_exact) now_exact[metric] = text.as_string();
            for (const auto& [metric, text] : regressions(gate, case_name, machine, at(replaced, "metrics"), at(replaced, "exact"), now_metrics, now_exact)) {
                const bool ok = std::any_of(accepted.begin(), accepted.end(), [&](const Value& a) { return str(a, "metric") == metric && ticket_key(str(a, "ticket")); });
                if (!ok) problem(path + " " + metric + ": " + text + " is worse than the replaced baseline and no accepted entry names it");
            }
        }
    // files the caller listed in the baselines folder that belong to no machine and case of the gate
    for (const std::string& f : files) {
        const std::size_t slash = f.find_last_of("/\\");
        const std::string name = slash == std::string::npos ? f : f.substr(slash + 1);
        if (std::find(known.begin(), known.end(), name) == known.end()) problem(f + ": belongs to no machine and case of the gate file");
    }
    if (v.code == 0) v.lines.push_back("bench data: " + std::to_string(gate.cases.size()) + " cases, " + std::to_string(gate.machines.size()) + " machines, " + std::to_string(checked) + " baselines");
    return v;
}

bool bench_gate_case(const Value& gate, std::string_view case_name, BenchCalm& calm, std::string& scene, BenchOptions& o, std::string& error) {
    Gate g;
    if (!parse_gate(gate, g, error)) return false;
    calm = g.calm;
    for (std::size_t i = 0; i < g.cases.size(); ++i) {
        if (g.cases[i].first != case_name) continue;
        const Value& c = *g.case_values[i];
        scene = g.cases[i].second;
        o.case_name = std::string(case_name);
        if (const Value* p = c.find("parameters"))
            for (const auto& [k, x] : p->as_object()) o.parameters.emplace_back(k, x.as_string());
        const auto count = [&](std::string_view key) { const Value* x = c.find(key); return x != nullptr ? x->as_int() : 0; };
        for (const char* key : {"steps", "warmup", "width", "height"})
            if (count(key) < 0 || count(key) > static_cast<std::int64_t>(kBenchMaxSteps)) { error = "the case " + std::string(case_name) + " has " + key + " " + std::to_string(count(key)); return false; }
        o.steps = static_cast<std::uint32_t>(count("steps"));
        o.warmup = c.find("warmup") != nullptr ? count("warmup") : -1;
        o.width = static_cast<std::uint32_t>(std::min<std::int64_t>(count("width"), 16384));
        o.height = static_cast<std::uint32_t>(std::min<std::int64_t>(count("height"), 16384));
        o.tier = str(c, "tier");
        return true;
    }
    error = "the gate file has no case " + std::string(case_name);
    return false;
}

bool bench_gate_cases(const Value& gate, std::string_view machine, Value& cases, std::string& error) {
    Gate g;
    if (!parse_gate(gate, g, error)) return false;
    const Value* m = at(gate, "machines").find(machine);
    Array list;
    for (std::size_t i = 0; i < g.cases.size(); ++i) {
        Object c;
        c.emplace_back("name", Value(g.cases[i].first));
        c.emplace_back("scene", Value(g.cases[i].second));
        std::string reason;
        if (m != nullptr) {
            const Array& skip = at(*m, "skip").as_array();
            for (const Value& s : skip)
                if (str(s, "case") == g.cases[i].first) reason = str(s, "reason");
        }
        c.emplace_back("skip", reason.empty() ? Value() : Value(reason));
        list.emplace_back(std::move(c));
    }
    cases = Value(std::move(list));
    return true;
}

}  // namespace jage::core
