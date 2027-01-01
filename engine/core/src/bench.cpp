#include "jage/core/bench.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>

#include "bench_internal.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/file_access.hpp"
#include "jage/core/rng.hpp"

namespace jage::core {
namespace {

const MachineSource*& source_slot() noexcept {
    static const MachineSource* s = nullptr;
    return s;
}

bool listed(std::span<const std::string_view> list, std::string_view name) {
    return std::find(list.begin(), list.end(), name) != list.end();
}

}  // namespace

constinit Registry<BenchScene> bench_scene_registry{"bench scenes", "core", [](const BenchScene& s) noexcept { return s.name; }};

std::span<const BenchScene> bench_scenes() noexcept { return bench_scene_registry.all(); }

const BenchScene* find_bench_scene(std::string_view name) noexcept { return bench_scene_registry.find(name); }

std::string_view thermal_state_name(ThermalState state) noexcept {
    switch (state) {
        case ThermalState::Nominal: return "nominal";
        case ThermalState::Light: return "light";
        case ThermalState::Moderate: return "moderate";
        case ThermalState::Severe: return "severe";
        case ThermalState::Critical: return "critical";
        case ThermalState::Unknown: break;
    }
    return "unknown";
}

void set_machine_source(const MachineSource* source) noexcept { source_slot() = source; }
const MachineSource* machine_source() noexcept { return source_slot(); }

bool bench_name_valid(std::string_view name) noexcept {
    return !name.empty() && std::all_of(name.begin(), name.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

std::string bench_machine_name(std::string_view given) {
    if (!given.empty()) return std::string(given);
    if (const char* env = std::getenv("JAGE_BENCH_MACHINE"); env != nullptr && *env != '\0') return env;
    const MachineSource* s = machine_source();
    const std::string model = s != nullptr && s->facts != nullptr ? s->facts().model : std::string();
    std::string slug;
    for (const char c : model) {
        const bool keep = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        const bool upper = c >= 'A' && c <= 'Z';
        if (keep || upper) slug += upper ? static_cast<char>(c - 'A' + 'a') : c;
        else if (!slug.empty() && slug.back() != '-') slug += '-';
    }
    while (!slug.empty() && slug.back() == '-') slug.pop_back();
    return slug.empty() ? std::string("unknown") : slug;
}

bool bench_document_head(const json::Value& d, std::string_view format, std::int64_t version, std::string& error) {
    const std::string want(format);
    if (d.type() != json::Type::Object || d.as_object().empty() || d.as_object()[0].first != "format" || d.as_object()[0].second.type() != json::Type::String) {
        error = "not a " + want + " document: format is not its first member";
        return false;
    }
    if (d.as_object()[0].second.as_string() != format) { error = "not a " + want + " document (format " + d.as_object()[0].second.as_string() + ")"; return false; }
    if (d.as_object().size() < 2 || d.as_object()[1].first != "version" || d.as_object()[1].second.type() != json::Type::Int) {
        error = want + ": version is not its second member";
        return false;
    }
    if (const std::int64_t v = d.as_object()[1].second.as_int(); v != version) {
        error = want + " version " + std::to_string(v) + ", this binary reads version " + std::to_string(version) + ": use the jage of the file's commit";
        return false;
    }
    return true;
}

bool make_bench_setup(const BenchScene& scene, const BenchOptions& o, BenchSetup& setup, std::string& error) {
    setup = BenchSetup{};
    const std::string name(scene.name);
    for (const auto& [key, value] : o.parameters) {
        const bool declared = std::any_of(scene.parameters.begin(), scene.parameters.end(), [&](const BenchParameter& p) { return p.name == key; });
        if (!declared) { error = name + " has no parameter " + key; return false; }
        if (std::count_if(o.parameters.begin(), o.parameters.end(), [&](const auto& x) { return x.first == key; }) > 1) { error = name + ": the parameter " + key + " is given twice"; return false; }
        (void)value;
    }
    for (const BenchParameter& p : scene.parameters) {
        std::string value(p.value);
        for (const auto& [key, given] : o.parameters)
            if (key == p.name) value = given;
        setup.parameters.emplace_back(std::string(p.name), std::move(value));
    }
    const bool bad_default = scene.tiers.empty() ? !scene.default_tier.empty() : !listed(scene.tiers, scene.default_tier);
    if (bad_default) {
        error = name + " registers the default tier " + std::string(scene.default_tier) + ", which is not one of its tiers";
        return false;
    }
    if (o.tier.empty()) setup.tier = std::string(scene.default_tier);
    else if (scene.tiers.empty()) { error = name + " has no tier"; return false; }
    else if (setup.tier = named_choice(scene.tiers, o.tier); setup.tier.empty()) { error = name + " has the tiers " + bench_detail::joined(scene.tiers); return false; }
    setup.steps = o.steps != 0 ? o.steps : scene.steps;
    if (o.warmup > static_cast<std::int64_t>(kBenchMaxSteps)) { error = "warm-up and measured steps together are at most " + std::to_string(kBenchMaxSteps); return false; }
    setup.warmup = o.warmup >= 0 ? static_cast<std::uint32_t>(o.warmup) : scene.warmup;
    if (setup.steps == 0) { error = "a run measures one step at least"; return false; }
    if (static_cast<std::uint64_t>(setup.steps) + setup.warmup > kBenchMaxSteps) { error = "warm-up and measured steps together are at most " + std::to_string(kBenchMaxSteps); return false; }
    if ((o.width != 0 || o.height != 0) && scene.width == 0) { error = name + " draws nothing: it takes no --size"; return false; }
    setup.width = o.width != 0 ? o.width : scene.width;
    setup.height = o.height != 0 ? o.height : scene.height;
    setup.case_name = o.case_name.empty() ? name : o.case_name;
    if (!o.case_name.empty() && !bench_name_valid(o.case_name)) { error = "the case name " + o.case_name + " is not [a-z0-9-]+"; return false; }
    setup.scene = name;
    setup.subsystem = std::string(scene.subsystem);
    setup.product = std::string(scene.product);
    setup.machine = bench_machine_name(o.machine);
    if (!bench_name_valid(setup.machine)) { error = "the machine name " + setup.machine + " is not [a-z0-9-]+"; return false; }
    setup.device = o.device;
    setup.cpu_zones = o.cpu_zones;
    if (o.long_frames && !o.cpu_zones) { error = "--long-frames needs CPU zones"; return false; }
    setup.long_frames = o.long_frames;
    setup.clock = o.clock != nullptr ? o.clock : &now;
    return true;
}

BenchOutcome run_bench_scene(const BenchScene& scene, const BenchOptions& options, json::Value& record, std::string& error) {
    BenchSetup setup;
    if (!make_bench_setup(scene, options, setup, error)) return BenchOutcome::Failed;
    return run_bench_setup(scene, setup, record, error);
}

BenchOutcome run_bench_setup(const BenchScene& scene, const BenchSetup& setup, json::Value& record, std::string& error) {
    // without zones the run records as a built player without the development mark does: no ring, every zone returns at once
    const bool always = profiler_always();
    if (!setup.cpu_zones) set_profiler_always(false);
    else profiler_attach();
    BenchOutcome outcome = BenchOutcome::Failed;
    {
        reset();
        BenchSession session(setup);
        std::string scene_error;
        outcome = scene.run(session, scene.user, scene_error);
        if (outcome != BenchOutcome::Ran) error = std::string(scene.name) + ": " + (scene_error.empty() ? std::string("the scene failed") : scene_error);
        else if (!session.finish(record, error)) { error = std::string(scene.name) + ": " + error; outcome = BenchOutcome::Failed; }
    }
    if (!setup.cpu_zones) set_profiler_always(always);
    else profiler_detach();
    return outcome;
}

namespace {

constexpr auto kRegistryNames = [] {
    std::array<std::array<char, 10>, 1000> names{};
    for (std::size_t i = 0; i < names.size(); ++i)
        names[i] = {'e', 'n', 't', 'r', 'y', '-', '0', static_cast<char>('0' + i / 100), static_cast<char>('0' + i / 10 % 10), static_cast<char>('0' + i % 10)};
    return names;
}();

BenchOutcome bench_registry(BenchSession& session, const void*, std::string& error) {
    static std::mutex mutex;
    const std::lock_guard lock(mutex);
    static std::optional<Registration<std::string_view>> nodes[kRegistryNames.size()];
    bench_detail::RegistrySample registry;
    for (std::size_t i = 0; i < kRegistryNames.size(); ++i)
        nodes[i].emplace(registry, std::string_view(kRegistryNames[i].data(), kRegistryNames[i].size()));
    const auto table = registry.all();
    session.loaded();
    if (table.size() != kRegistryNames.size()) {
        error = "the registry did not keep every entry";
        return BenchOutcome::Failed;
    }
    std::array<std::string_view, kRegistryNames.size()> keys;
    std::copy(table.begin(), table.end(), keys.begin());
    auto rng = Rng::stream(1, "core/registry");
    shuffle<std::string_view>(keys, rng);
    std::size_t found = 0;
    while (session.begin_step()) {
        found = 0;
        for (const auto key : keys) {
            const auto* entry = registry.find(key);
            if (entry && *entry == key) ++found;
        }
        std::size_t walked = 0;
        for (const auto key : registry.all()) {
            const auto& expected = kRegistryNames[walked];
            if (key != std::string_view(expected.data(), expected.size())) break;
            ++walked;
        }
        session.end_step();
        if (found != keys.size() || walked != keys.size()) {
            error = "lookup or ordered walk missed a registry entry";
            return BenchOutcome::Failed;
        }
    }
    session.result("found", std::to_string(found));
    return BenchOutcome::Ran;
}

}  // namespace

JAGE_BENCH_SCENE({.name = "core/registry", .subsystem = "core", .product = "engine", .summary = "1000 shuffled lookups and one ordered walk of a static registry",
                  .steps = 200, .warmup = 20, .run = &bench_registry});

}  // namespace jage::core

namespace jage::core::bench_detail {
namespace {

bool holds(const json::Value& v, Kind k) {
    switch (k) {
        case Kind::Text: return v.type() == json::Type::String;
        case Kind::Integer: return v.type() == json::Type::Int;
        case Kind::Number: return v.is_number();
        case Kind::Bool: return v.type() == json::Type::Bool;
        case Kind::Object: return v.type() == json::Type::Object;
        case Kind::Array: return v.type() == json::Type::Array;
        case Kind::Any: return true;
        case Kind::ObjectOrNull: return v.type() == json::Type::Object || v.is_null();
    }
    return false;
}

std::string member_path(std::string_view path, std::string_view name) { return path.empty() ? std::string(name) : std::string(path) + "." + std::string(name); }

}  // namespace

bool members(const json::Value& v, std::string_view path, std::span<const Member> schema, std::string& error) {
    if (v.type() != json::Type::Object) { error = (path.empty() ? std::string("the document") : std::string(path)) + " is not an object"; return false; }
    for (const auto& [k, x] : v.as_object()) {
        const auto m = std::find_if(schema.begin(), schema.end(), [&](const Member& s) { return s.name == k; });
        if (m == schema.end()) { error = "unknown member " + member_path(path, k); return false; }
        if (!holds(x, m->kind)) { error = member_path(path, k) + " has the wrong type"; return false; }
        if (!m->texts.empty() && std::find(m->texts.begin(), m->texts.end(), x.as_string()) == m->texts.end()) {
            error = member_path(path, k) + " is " + x.as_string() + ", not one of " + joined(m->texts);
            return false;
        }
    }
    for (const Member& m : schema)
        if (!m.optional && v.find(m.name) == nullptr) { error = member_path(path, m.name) + " is missing"; return false; }
    return true;
}

bool all_values(const json::Value& v, std::string_view path, Kind kind, std::string& error) {
    for (const auto& [key, x] : v.as_object())
        if (!holds(x, kind)) { error = member_path(path, key) + " has the wrong type"; return false; }
    return true;
}

std::string element(std::string_view path, std::size_t index) { return std::string(path) + "[" + std::to_string(index) + "]"; }

bool read_json_file(const std::string& path, json::Value& out, std::string& error) {
    std::string text;
    if (!read_file_text(path, text)) { error = "cannot read " + path; return false; }
    json::ParseError pe;
    if (!json::parse(text, out, pe)) { error = path + ": " + pe.message; return false; }
    return true;
}

bool file_exists(const std::string& path) {
    std::string text;
    return read_file_text(path, text);
}

bool write_json_file(const std::string& path, const json::Value& document) { return write_file_text(path, json::write(document)); }

std::string joined(std::span<const std::string_view> list) {
    std::string out;
    for (const std::string_view x : list) out += (out.empty() ? "" : ", ") + std::string(x);
    return out;
}

}  // namespace jage::core::bench_detail
