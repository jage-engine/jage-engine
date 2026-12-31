#include "jage/sim/run.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <limits>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/version.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/schema/schema.hpp"

namespace jage::sim {
namespace {
RunSettingsSource settings_source;
}

void set_run_settings_source(RunSettingsSource source) { settings_source = source; }

namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr char kLogMagic[8] = {'J', 'A', 'G', 'E', 'R', 'L', 'O', 'G'};
constexpr std::string_view kManifestFile = "manifest.json";
constexpr std::string_view kLogFile = "inputs.jagerun";
constexpr std::string_view kKeyframeDir = "keyframes";
constexpr std::string_view kKeyframeExt = ".jagesnap";
constexpr std::uint64_t kMinInputBytes = 5;  // varint distance, varint size, entry of three varints

void put_u32(std::vector<std::uint8_t>& b, std::uint32_t v) { const auto* p = reinterpret_cast<const std::uint8_t*>(&v); b.insert(b.end(), p, p + 4); }
void put_u64(std::vector<std::uint8_t>& b, std::uint64_t v) { const auto* p = reinterpret_cast<const std::uint8_t*>(&v); b.insert(b.end(), p, p + 8); }
void put_var(std::vector<std::uint8_t>& b, std::uint64_t v) {
    while (v >= 0x80) { b.push_back(static_cast<std::uint8_t>(v | 0x80)); v >>= 7; }
    b.push_back(static_cast<std::uint8_t>(v));
}
template <typename T> T read_le(std::span<const std::uint8_t> b, std::size_t at) {
    T v{};
    std::memcpy(&v, b.data() + at, sizeof(T));
    return v;
}
// unsigned LEB128 of at most 10 bytes inside [pos, end); false when truncated or above 64 bits
bool get_var(std::span<const std::uint8_t> b, std::size_t& pos, std::size_t end, std::uint64_t& v) {
    v = 0;
    for (unsigned shift = 0; shift < 64 && pos < end; shift += 7) {
        const std::uint8_t byte = b[pos++];
        if (shift == 63 && byte > 1) return false;
        v |= static_cast<std::uint64_t>(byte & 0x7F) << shift;
        if ((byte & 0x80) == 0) return true;
    }
    return false;
}

std::uint64_t log_checksum(std::span<const std::uint8_t> b) {
    const std::uint64_t head = core::xxh64(b.data(), 56, kRunLogChecksumSeed);
    return core::xxh64(b.data() + kRunLogHeaderBytes, b.size() - kRunLogHeaderBytes, head);
}

std::string keyframe_file(std::uint64_t step) {
    char name[64];
    std::snprintf(name, sizeof name, "%012llu", static_cast<unsigned long long>(step));
    return std::string(kKeyframeDir) + "/" + name + std::string(kKeyframeExt);
}

// a file named by a manifest stays inside the recording: the log's own name or keyframes/<12 digits>.jagesnap
bool safe_log_name(std::string_view n) {
    if (n.empty() || n.size() > 128 || n == "." || n == "..") return false;
    for (const char c : n)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_')) return false;
    return true;
}
bool keyframe_name_ok(std::string_view n, std::uint64_t step) { return n == keyframe_file(step); }

std::string hex(std::uint64_t v) { return ecs::hash_text(v); }  // "0x" and 16 digits
Value params_object(const Value& params) { return params.is_null() ? Value(Object{}) : params; }
bool parse_hex(std::string_view s, std::uint64_t& v) {
    if (s.size() != 18 || !s.starts_with("0x")) return false;
    const auto [p, ec] = std::from_chars(s.data() + 2, s.data() + s.size(), v, 16);
    return ec == std::errc() && p == s.data() + s.size();
}
bool parse_u64_text(std::string_view s, std::uint64_t& v) {
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    return ec == std::errc() && p == s.data() + s.size() && !s.empty();
}

}  // namespace


std::unique_ptr<RunLog> RunLog::open(std::vector<std::uint8_t> bytes, std::string& error) {
    JAGE_PROFILE_ZONE("run-log-open", "sim");
    auto fail = [&](std::string why) { error = "run log: " + std::move(why); return nullptr; };
    if (bytes.size() < kRunLogHeaderBytes) return fail("shorter than its header (truncated)");
    if (std::memcmp(bytes.data(), kLogMagic, 8) != 0) return fail("bad magic (not a JAGE run log)");
    const std::span<const std::uint8_t> b(bytes);
    const auto format = read_le<std::uint32_t>(b, 8);
    if (format != kRunLogFormat) return fail("format version " + std::to_string(format) + " is not " + std::to_string(kRunLogFormat));
    const auto total = read_le<std::uint64_t>(b, 48);
    if (total != bytes.size()) return fail(std::to_string(bytes.size()) + " bytes where the header says " + std::to_string(total) + " (truncated or extended)");
    if (log_checksum(b) != read_le<std::uint64_t>(b, 56)) return fail("checksum mismatch (corrupted)");
    auto log = std::unique_ptr<RunLog>(new RunLog());
    log->base_hz_ = read_le<std::uint32_t>(b, 12);
    log->first_ = read_le<std::uint64_t>(b, 16);
    log->steps_ = read_le<std::uint64_t>(b, 24);
    log->hash_every_ = read_le<std::uint32_t>(b, 32);
    const auto reserved = read_le<std::uint32_t>(b, 36);
    const auto input_steps = read_le<std::uint64_t>(b, 40);
    if (log->base_hz_ == 0 || log->base_hz_ > kMaxBaseHz) return fail("base rate " + std::to_string(log->base_hz_) + " Hz out of range");
    if (log->hash_every_ == 0 || reserved != 0) return fail("a header field is out of range");
    if (log->steps_ >= std::numeric_limits<std::uint64_t>::max() - log->first_) return fail("the step range overflows");
    std::size_t pos = kRunLogHeaderBytes;
    if (bytes.size() - pos < 4) return fail("the tables are truncated");
    const auto tables = read_le<std::uint32_t>(b, pos);
    pos += 4;
    if (tables > bytes.size() - pos) return fail("the tables are truncated");
    if (!log->reader_.read_tables(b.subspan(pos, tables), error)) return nullptr;
    pos += tables;
    const std::uint64_t hashes = log->steps_ / log->hash_every_;
    if (hashes > (bytes.size() - pos) / 8) return fail("the hashes are truncated");
    log->hashes_at_ = pos;
    pos += static_cast<std::size_t>(hashes) * 8;
    if (input_steps > bytes.size() - pos) return fail("the inputs are truncated");
    // an input takes at least kMinInputBytes of the file: the header's count reserves no more than the bytes can hold
    log->inputs_.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(input_steps, (bytes.size() - pos) / kMinInputBytes)));
    std::uint64_t step = log->first_;
    for (std::uint64_t i = 0; i < input_steps; ++i) {
        std::uint64_t delta = 0, size = 0;
        if (!get_var(b, pos, bytes.size(), delta) || !get_var(b, pos, bytes.size(), size)) return fail("the inputs are truncated");
        // the last entry may name the last step + 1: host records pending when the recording finished
        if (delta == 0 || delta > log->last_step() + 1 - step) return fail("an input names a step outside the run or out of order");
        if (size == 0 || size > bytes.size() - pos) return fail("an input entry is truncated");
        step += delta;
        const auto entry = b.subspan(pos, static_cast<std::size_t>(size));
        if (!log->reader_.check(entry, error)) { error = "run log: step " + std::to_string(step) + ": " + error; return nullptr; }
        log->inputs_.push_back(Input{step, pos, static_cast<std::size_t>(size)});
        pos += static_cast<std::size_t>(size);
    }
    if (pos != bytes.size()) return fail("bytes after the last input");
    log->bytes_ = std::move(bytes);
    return log;
}

bool RunLog::hash_at(std::uint64_t step, std::uint64_t& hash) const noexcept {
    if (step <= first_ || step > last_step() || (step - first_) % hash_every_ != 0) return false;
    const std::uint64_t i = (step - first_) / hash_every_ - 1;
    std::memcpy(&hash, bytes_.data() + hashes_at_ + static_cast<std::size_t>(i) * 8, 8);
    return true;
}

std::span<const std::uint8_t> RunLog::inputs_at(std::uint64_t step) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = std::lower_bound(inputs_.begin(), inputs_.end(), step, [](const Input& in, std::uint64_t s) { return in.step < s; });
    if (it == inputs_.end() || it->step != step) return {};
    return std::span<const std::uint8_t>(bytes_).subspan(it->offset, it->size);
}

std::vector<std::uint64_t> RunLog::input_step_list() const {
    std::vector<std::uint64_t> out;
    out.reserve(inputs_.size());
    for (const Input& in : inputs_) out.push_back(in.step);
    return out;
}


namespace {

Value datasets_json(const std::vector<DatasetRef>& ds) {
    Array a;
    for (const DatasetRef& d : ds) {
        Object o;
        o.emplace_back("id", Value(d.id));
        o.emplace_back("version", Value(d.version));
        o.emplace_back("licence", Value(d.licence));
        o.emplace_back("hash", Value(d.hash));
        a.emplace_back(Value(std::move(o)));
    }
    return Value(std::move(a));
}

// typed reads with a path in the error
struct Reader {
    std::string& error;
    const Value* member(const Value& o, std::string_view key, core::json::Type t, std::string_view path) {
        const Value* v = o.type() == core::json::Type::Object ? o.find(key) : nullptr;
        if (v == nullptr || v->type() != t) {
            if (error.empty()) error = "run manifest: " + std::string(path) + "." + std::string(key) + " is missing or not a" + (t == core::json::Type::String ? " text" : t == core::json::Type::Int ? "n integer" : t == core::json::Type::Array ? "n array" : t == core::json::Type::Bool ? " boolean" : "n object");
            return nullptr;
        }
        return v;
    }
    bool text(const Value& o, std::string_view key, std::string& out, std::string_view path) {
        const Value* v = member(o, key, core::json::Type::String, path);
        if (v == nullptr) return false;
        out = v->as_string();
        return true;
    }
    template <typename T> bool integer(const Value& o, std::string_view key, T& out, std::string_view path) {
        const Value* v = member(o, key, core::json::Type::Int, path);
        if (v == nullptr) return false;
        const std::int64_t i = v->as_int();
        if (i < static_cast<std::int64_t>(std::numeric_limits<T>::min()) || (i > 0 && static_cast<std::uint64_t>(i) > static_cast<std::uint64_t>(std::numeric_limits<T>::max()))) {
            error = "run manifest: " + std::string(path) + "." + std::string(key) + " is out of range";
            return false;
        }
        out = static_cast<T>(i);
        return true;
    }
    bool hash(const Value& o, std::string_view key, std::uint64_t& out, std::string_view path) {
        std::string t;
        if (!text(o, key, t, path)) return false;
        if (parse_hex(t, out)) return true;
        error = "run manifest: " + std::string(path) + "." + std::string(key) + " is not a hash like 0x0123456789abcdef";
        return false;
    }
    bool datasets(const Value& o, std::string_view key, std::vector<DatasetRef>& out, std::string_view path) {
        const Value* a = member(o, key, core::json::Type::Array, path);
        if (a == nullptr) return false;
        for (const Value& d : a->as_array()) {
            DatasetRef r;
            if (!text(d, "id", r.id, "dataset") || !text(d, "version", r.version, "dataset") || !text(d, "licence", r.licence, "dataset") || !text(d, "hash", r.hash, "dataset")) return false;
            out.push_back(std::move(r));
        }
        return true;
    }
};

}  // namespace

std::string manifest_json(const RunManifest& m) {
    Object root;
    root.emplace_back("format", Value("jage-run"));
    root.emplace_back("version", Value(static_cast<std::int64_t>(kRunManifestVersion)));
    Object engine;
    engine.emplace_back("version", Value(m.engine_version));
    engine.emplace_back("commit", Value(m.engine_commit));
    engine.emplace_back("profile", Value(m.profile));
    root.emplace_back("engine", Value(std::move(engine)));
    Array modules;
    for (const ModuleRef& r : m.modules) {
        Object o;
        o.emplace_back("name", Value(r.name));
        o.emplace_back("version", Value(r.version));
        o.emplace_back("commit", Value(r.commit));
        modules.emplace_back(Value(std::move(o)));
    }
    root.emplace_back("modules", Value(std::move(modules)));
    Object build;
    build.emplace_back("platform", Value(m.platform));
    build.emplace_back("compiler", Value(m.compiler));
    root.emplace_back("build", Value(std::move(build)));
    Object scenario;
    scenario.emplace_back("name", Value(m.scenario));
    scenario.emplace_back("seed", Value(std::to_string(m.seed)));
    scenario.emplace_back("entities", Value(std::to_string(m.entities)));
    scenario.emplace_back("params", params_object(m.params));
    scenario.emplace_back("hash", Value(hex(m.scenario_hash)));
    root.emplace_back("scenario", Value(std::move(scenario)));
    root.emplace_back("host", Value(m.host));
    if (!m.settings.empty()) {
        Array changes;
        for (const auto& [step, values] : m.settings) {
            Object settings;
            for (const auto& [key, value] : values) settings.emplace_back(key, value);
            changes.emplace_back(Object{{"step", step}, {"values", std::move(settings)}});
        }
        root.emplace_back("settings", std::move(changes));
    }
    Object datasets;
    datasets.emplace_back("scenario", datasets_json(m.scenario_datasets));
    datasets.emplace_back("host", datasets_json(m.host_datasets));
    root.emplace_back("datasets", Value(std::move(datasets)));
    Array systems;
    for (const SystemRef& r : m.systems) {
        Object o;
        o.emplace_back("name", Value(r.name));
        o.emplace_back("subsystem", Value(r.subsystem));
        o.emplace_back("group", Value(r.group));
        o.emplace_back("hz", Value(static_cast<std::int64_t>(r.hz)));
        o.emplace_back("phase", Value(static_cast<std::int64_t>(r.phase)));
        o.emplace_back("order", Value(static_cast<std::int64_t>(r.order)));
        o.emplace_back("main_thread", Value(r.main));
        systems.emplace_back(Value(std::move(o)));
    }
    root.emplace_back("systems", Value(std::move(systems)));
    Object clock;
    clock.emplace_back("base_hz", Value(static_cast<std::int64_t>(m.base_hz)));
    clock.emplace_back("epoch", Value(format_utc(m.epoch_ns)));
    clock.emplace_back("epoch_ns", Value(m.epoch_ns));
    clock.emplace_back("first_step", Value(static_cast<std::int64_t>(m.first_step)));
    clock.emplace_back("last_step", Value(static_cast<std::int64_t>(m.last_step)));
    root.emplace_back("clock", Value(std::move(clock)));
    Object log;
    log.emplace_back("file", Value(m.log_file));
    log.emplace_back("bytes", Value(static_cast<std::int64_t>(m.log_bytes)));
    log.emplace_back("xxh64", Value(hex(m.log_xxh64)));
    log.emplace_back("hash_every", Value(static_cast<std::int64_t>(m.hash_every)));
    log.emplace_back("input_steps", Value(static_cast<std::int64_t>(m.input_steps)));
    root.emplace_back("log", Value(std::move(log)));
    Object keyframes;
    keyframes.emplace_back("every", Value(static_cast<std::int64_t>(m.keyframe_every)));
    Array list;
    for (const KeyframeRef& k : m.keyframes) {
        Object o;
        o.emplace_back("step", Value(static_cast<std::int64_t>(k.step)));
        o.emplace_back("file", Value(k.file));
        o.emplace_back("bytes", Value(static_cast<std::int64_t>(k.bytes)));
        o.emplace_back("xxh64", Value(hex(k.xxh64)));
        o.emplace_back("world_hash", Value(hex(k.world_hash)));
        list.emplace_back(Value(std::move(o)));
    }
    keyframes.emplace_back("list", Value(std::move(list)));
    root.emplace_back("keyframes", Value(std::move(keyframes)));
    Object hashes;
    hashes.emplace_back("start", Value(hex(m.start_hash)));
    hashes.emplace_back("final", Value(hex(m.final_hash)));
    root.emplace_back("world_hash", Value(std::move(hashes)));
    Object recording;
    recording.emplace_back("workers", Value(static_cast<std::int64_t>(m.workers)));
    recording.emplace_back("execution", Value(m.execution));
    root.emplace_back("recording", Value(std::move(recording)));
    return core::json::write(Value(std::move(root)));
}

bool parse_manifest(std::string_view text, RunManifest& out, std::string& error) {
    Value v;
    core::json::ParseError pe;
    if (!core::json::parse(text, v, pe)) { error = "run manifest: line " + std::to_string(pe.line) + ": " + pe.message; return false; }
    error.clear();
    Reader r{error};
    std::string format;
    std::uint32_t version = 0;
    if (!r.text(v, "format", format, "manifest") || !r.integer(v, "version", version, "manifest")) return false;
    if (format != "jage-run") { error = "run manifest: format " + format + " is not jage-run"; return false; }
    if (version != kRunManifestVersion) { error = "run manifest: version " + std::to_string(version) + " is not " + std::to_string(kRunManifestVersion); return false; }
    RunManifest m;
    const Value* engine = r.member(v, "engine", core::json::Type::Object, "manifest");
    const Value* modules = r.member(v, "modules", core::json::Type::Array, "manifest");
    const Value* build = r.member(v, "build", core::json::Type::Object, "manifest");
    const Value* scenario = r.member(v, "scenario", core::json::Type::Object, "manifest");
    const Value* datasets = r.member(v, "datasets", core::json::Type::Object, "manifest");
    const Value* systems = r.member(v, "systems", core::json::Type::Array, "manifest");
    const Value* clock = r.member(v, "clock", core::json::Type::Object, "manifest");
    const Value* run = r.member(v, "recording", core::json::Type::Object, "manifest");
    const Value* log = r.member(v, "log", core::json::Type::Object, "manifest");
    const Value* keyframes = r.member(v, "keyframes", core::json::Type::Object, "manifest");
    const Value* hashes = r.member(v, "world_hash", core::json::Type::Object, "manifest");
    if (engine == nullptr || modules == nullptr || build == nullptr || scenario == nullptr || datasets == nullptr || systems == nullptr || clock == nullptr || run == nullptr ||
        log == nullptr || keyframes == nullptr || hashes == nullptr)
        return false;
    if (!r.text(*engine, "version", m.engine_version, "engine") || !r.text(*engine, "commit", m.engine_commit, "engine") || !r.text(*engine, "profile", m.profile, "engine")) return false;
    for (const Value& mod : modules->as_array()) {
        ModuleRef ref;
        if (!r.text(mod, "name", ref.name, "module") || !r.text(mod, "version", ref.version, "module") || !r.text(mod, "commit", ref.commit, "module")) return false;
        m.modules.push_back(std::move(ref));
    }
    if (!r.text(*build, "platform", m.platform, "build") || !r.text(*build, "compiler", m.compiler, "build")) return false;
    std::string seed, entities;
    if (!r.text(*scenario, "name", m.scenario, "scenario") || !r.text(*scenario, "seed", seed, "scenario") || !r.text(*scenario, "entities", entities, "scenario") ||
        !r.hash(*scenario, "hash", m.scenario_hash, "scenario"))
        return false;
    if (!parse_u64_text(seed, m.seed) || !parse_u64_text(entities, m.entities)) { error = "run manifest: scenario.seed and scenario.entities are decimal texts"; return false; }
    const Value* params = r.member(*scenario, "params", core::json::Type::Object, "scenario");
    if (params == nullptr) return false;
    m.params = *params;
    if (!r.datasets(*datasets, "scenario", m.scenario_datasets, "datasets") || !r.datasets(*datasets, "host", m.host_datasets, "datasets")) return false;
    for (const Value& sy : systems->as_array()) {
        SystemRef ref;
        const Value* main = r.member(sy, "main_thread", core::json::Type::Bool, "system");
        if (main == nullptr || !r.text(sy, "name", ref.name, "system") || !r.text(sy, "subsystem", ref.subsystem, "system") || !r.text(sy, "group", ref.group, "system") ||
            !r.integer(sy, "hz", ref.hz, "system") || !r.integer(sy, "phase", ref.phase, "system") || !r.integer(sy, "order", ref.order, "system"))
            return false;
        ref.main = main->as_bool();
        m.systems.push_back(std::move(ref));
    }
    std::string epoch;
    if (!r.integer(*clock, "base_hz", m.base_hz, "clock") || !r.text(*clock, "epoch", epoch, "clock") || !r.integer(*clock, "epoch_ns", m.epoch_ns, "clock") ||
        !r.integer(*clock, "first_step", m.first_step, "clock") || !r.integer(*clock, "last_step", m.last_step, "clock"))
        return false;
    if (m.base_hz == 0 || m.base_hz > kMaxBaseHz || m.last_step < m.first_step) { error = "run manifest: the clock is out of range"; return false; }
    if (const auto* changes = v.find("settings")) {
        error = "run manifest: invalid simulation settings";
        if (changes->type() != core::json::Type::Array) return false;
        for (const auto& item : changes->as_array()) {
            const auto* values = item.find("values");
            const auto* at = item.find("step");
            if (!values || values->type() != core::json::Type::Object || !at || at->type() != core::json::Type::Int ||
                at->as_uint() < m.first_step || at->as_uint() > m.last_step || m.settings.contains(at->as_uint())) return false;
            auto& target = m.settings[at->as_uint()];
            for (const auto& [key, value] : values->as_object())
                if (value.type() != core::json::Type::String || !target.emplace(key, value.as_string()).second) return false;
        }
        error.clear();
    }
    if (std::int64_t at = 0; !parse_utc(epoch, at) || at != m.epoch_ns) { error = "run manifest: clock.epoch " + epoch + " is not clock.epoch_ns"; return false; }
    if (!r.integer(*run, "workers", m.workers, "recording") || !r.text(*run, "execution", m.execution, "recording") || !r.text(v, "host", m.host, "manifest")) return false;
    if (!m.host.empty() && !m.scenario.empty()) { error = "run manifest: a recording names a scenario or a host, not both"; return false; }
    if (!r.text(*log, "file", m.log_file, "log") || !r.integer(*log, "bytes", m.log_bytes, "log") || !r.hash(*log, "xxh64", m.log_xxh64, "log") ||
        !r.integer(*log, "hash_every", m.hash_every, "log") || !r.integer(*log, "input_steps", m.input_steps, "log"))
        return false;
    if (!safe_log_name(m.log_file)) { error = "run manifest: log.file " + m.log_file + " is not a plain file name of the recording"; return false; }
    if (m.hash_every == 0) { error = "run manifest: log.hash_every is 0"; return false; }
    if (!r.integer(*keyframes, "every", m.keyframe_every, "keyframes")) return false;
    const Value* list = r.member(*keyframes, "list", core::json::Type::Array, "keyframes");
    if (list == nullptr) return false;
    for (const Value& k : list->as_array()) {
        KeyframeRef ref;
        if (!r.integer(k, "step", ref.step, "keyframe") || !r.text(k, "file", ref.file, "keyframe") || !r.integer(k, "bytes", ref.bytes, "keyframe") ||
            !r.hash(k, "xxh64", ref.xxh64, "keyframe") || !r.hash(k, "world_hash", ref.world_hash, "keyframe"))
            return false;
        if (!keyframe_name_ok(ref.file, ref.step)) { error = "run manifest: keyframe file " + ref.file + " is not " + keyframe_file(ref.step); return false; }
        m.keyframes.push_back(std::move(ref));
    }
    if (!r.hash(*hashes, "start", m.start_hash, "world_hash") || !r.hash(*hashes, "final", m.final_hash, "world_hash")) return false;
    out = std::move(m);
    return true;
}


bool write_recording(std::string_view dir, const Recording& r, std::string& error) {
    JAGE_PROFILE_ZONE("run-write", "sim");
    const std::string d(dir);
    const std::string kf = platform::join(d, kKeyframeDir);
    if (!platform::create_directories(kf)) { error = "run: cannot create " + kf; return false; }
    if (r.keyframes.size() != r.manifest.keyframes.size()) { error = "run: the recording's keyframes differ from its manifest"; return false; }
    if (!safe_log_name(r.manifest.log_file)) { error = "run: the log file name " + r.manifest.log_file + " is not a plain file name"; return false; }
    const std::string log = platform::join(d, r.manifest.log_file);
    if (!platform::write_file(log, r.log)) { error = "run: cannot write " + log; return false; }
    for (std::size_t i = 0; i < r.keyframes.size(); ++i) {
        const std::string file = platform::join(d, r.manifest.keyframes[i].file);
        if (!r.keyframes[i]->write_file(file, error)) { error = "run: " + error; return false; }
    }
    // keyframes of an earlier recording in the directory that this one does not list
    std::vector<platform::FileInfo> entries;
    if (platform::list_directory(kf, entries))
        for (const platform::FileInfo& e : entries) {
            if (e.directory || platform::extension(e.name) != kKeyframeExt) continue;
            const std::string rel = std::string(kKeyframeDir) + "/" + e.name;
            const bool listed = std::any_of(r.manifest.keyframes.begin(), r.manifest.keyframes.end(), [&](const KeyframeRef& k) { return k.file == rel; });
            if (!listed) (void)platform::remove_file(platform::join(kf, e.name));
        }
    const std::string manifest = platform::join(d, kManifestFile);
    if (!platform::write_text(manifest, manifest_json(r.manifest))) { error = "run: cannot write " + manifest; return false; }
    return true;
}

bool read_recording(std::string_view dir, Recording& out, std::string& error) {
    JAGE_PROFILE_ZONE("run-read", "sim");
    const std::string d(dir);
    std::string text;
    const std::string manifest = platform::join(d, kManifestFile);
    if (!platform::read_text(manifest, text)) { error = "run: cannot read " + manifest; return false; }
    Recording r;
    if (!parse_manifest(text, r.manifest, error)) return false;
    const std::string log = platform::join(d, r.manifest.log_file);
    if (!platform::read_file(log, r.log)) { error = "run: cannot read " + log; return false; }
    for (const KeyframeRef& k : r.manifest.keyframes) {
        std::shared_ptr<const ecs::Snapshot> s = ecs::Snapshot::read_file(platform::join(d, k.file), error);
        if (s == nullptr) { error = "run: keyframe " + k.file + ": " + error; return false; }
        r.keyframes.push_back(std::move(s));
    }
    out = std::move(r);
    return true;
}


namespace {

// the clock of a keyframe with neutral control: what the next step computes, nothing of what drove the recording
TimeState neutral(const Simulation& sim) {
    TimeState t = sim.state();
    t.pace = Pace::Unbounded;
    t.paused = false;
    t.scale_num = 1;
    t.scale_den = 1;
    t.stop_at = 0;
    return t;
}

}  // namespace

std::vector<SystemRef> system_refs(const Simulation& sim) {
    std::vector<SystemRef> out;
    for (const SystemInfo& i : sim.systems())
        out.push_back(SystemRef{std::string(i.name), std::string(i.subsystem), std::string(group_name(i.group)), i.hz, i.phase, i.order, i.main});
    return out;
}

std::unique_ptr<Recorder> Recorder::start(Simulation& sim, const ScenarioData* scenario, const RecordOptions& o, std::string& error) {
    JAGE_PROFILE_ZONE("run-record-start", "sim");
    if (sim.observer() != nullptr) { error = "run: the simulation is observed already (a recorder or a replay is attached)"; return nullptr; }
    if (o.hash_every == 0) { error = "run: hash_every is at least 1"; return nullptr; }
    auto r = std::unique_ptr<Recorder>(new Recorder());
    r->scenario_ = scenario;
    r->options_ = o;
    RunManifest& m = r->manifest_;
    m.engine_version = std::string(core::version_string());
    m.engine_commit = std::string(core::build_commit());
    m.profile = std::string(core::profile_name());
    m.platform = std::string(core::build_platform());
    m.compiler = std::string(core::build_compiler());
    for (const core::ModuleIdentity& id : core::modules()) m.modules.push_back(ModuleRef{std::string(id.name), std::string(id.version), std::string(id.commit)});
    if (scenario != nullptr) {
        m.scenario = scenario->scenario;
        m.seed = scenario->seed;
        m.entities = scenario->entities;
        m.params = params_object(scenario->params);
        m.scenario_datasets = scenario->datasets;
    }
    if (settings_source.current) {
        const auto* values = settings_source.current();
        if (values && !values->empty()) m.settings.emplace(sim.step(), *values);
    }
    m.host_datasets = o.datasets;
    m.host = scenario != nullptr ? std::string() : o.host;
    m.systems = system_refs(sim);
    m.base_hz = sim.clock().base_hz;
    m.epoch_ns = sim.clock().epoch_ns;
    m.first_step = sim.step();
    m.workers = jobs::started() ? jobs::worker_count() : 0;
    m.execution = std::string(ecs::phase_execution_name(sim.world().phase_execution()));
    m.hash_every = o.hash_every;
    m.keyframe_every = o.keyframe_every;
    m.log_file = std::string(kLogFile);
    m.start_hash = ecs::world_hash(sim.world());
    r->sim_ = &sim;
    if (!r->keyframe(error)) return nullptr;
    m.scenario_hash = r->manifest_.keyframes.front().xxh64;
    r->last_input_step_ = m.first_step;
    sim.set_recording(true);
    sim.set_observer(r.get());
    return r;
}

Recorder::~Recorder() {
    if (sim_ != nullptr) {
        sim_->set_recording(false);
        if (sim_->observer() == this) sim_->set_observer(nullptr);
    }
}

bool Recorder::keyframe(std::string& error) {
    JAGE_PROFILE_ZONE("run-keyframe", "sim");
    std::vector<std::uint8_t> bytes;
    if (!capture(*sim_, scenario_, neutral(*sim_), bytes, error)) return false;
    KeyframeRef k;
    k.step = sim_->step();
    k.file = keyframe_file(k.step);
    k.bytes = bytes.size();
    k.xxh64 = core::xxh64(bytes.data(), bytes.size());
    k.world_hash = ecs::world_hash(sim_->world());
    std::shared_ptr<const ecs::Snapshot> s = ecs::Snapshot::open(std::move(bytes), error);
    if (s == nullptr) return false;
    stats_.keyframe_bytes += k.bytes;
    ++stats_.keyframes;
    manifest_.keyframes.push_back(std::move(k));
    keyframes_.push_back(std::move(s));
    return true;
}

void Recorder::before_step(Simulation& sim, std::uint64_t step) {
    JAGE_PROFILE_ZONE("run-record-inputs", "sim");
    if (settings_source.current && !manifest_.settings.empty() && sim.recording()) {
        const auto* values = settings_source.current();
        if (values && *values != manifest_.settings.rbegin()->second) manifest_.settings.emplace(step, *values);
    }
    if (!failed_.empty() || sim.world().pending_command_count() == 0) return;
    entry_.clear();
    std::string error;
    if (!writer_.append(sim.world(), entry_, error)) {
        failed_ = "step " + std::to_string(step) + ": " + error;
        core::emit(core::Severity::Error, "sim", "run record: " + failed_);
        return;
    }
    put_var(inputs_, step - last_input_step_);
    put_var(inputs_, entry_.size());
    inputs_.insert(inputs_.end(), entry_.begin(), entry_.end());
    last_input_step_ = step;
    ++stats_.input_steps;
    stats_.input_bytes += entry_.size();
}

void Recorder::after_step(Simulation& sim, std::uint64_t step) {
    JAGE_PROFILE_ZONE("run-record-step", "sim");
    ++stats_.steps;
    const std::uint64_t since = step - manifest_.first_step;
    if (since % manifest_.hash_every == 0) {
        hashes_.push_back(ecs::world_hash(sim.world()));
        ++stats_.hashes;
    }
    if (options_.keyframe_every != 0 && since % options_.keyframe_every == 0 && failed_.empty()) {
        std::string error;
        if (!keyframe(error)) {
            failed_ = "keyframe at step " + std::to_string(step) + ": " + error;
            core::emit(core::Severity::Error, "sim", "run record: " + failed_);
        }
    }
}

bool Recorder::finish(Recording& out, std::string& error) {
    JAGE_PROFILE_ZONE("run-record-finish", "sim");
    if (sim_ == nullptr) { error = "run: the recorder has finished already"; return false; }
    Simulation& sim = *sim_;
    sim.set_recording(false);
    if (sim.observer() == this) sim.set_observer(nullptr);
    const bool trailing = failed_.empty() && sim.world().pending_command_count() != 0;
    if (trailing) before_step(sim, sim.step() + 1);
    if (!failed_.empty()) { error = "run: " + failed_; sim_ = nullptr; return false; }
    if (trailing && manifest_.keyframes.size() > 1 && manifest_.keyframes.back().step == sim.step()) {
        stats_.keyframe_bytes -= manifest_.keyframes.back().bytes;
        --stats_.keyframes;
        manifest_.keyframes.pop_back();
        keyframes_.pop_back();
    }
    if (manifest_.keyframes.back().step != sim.step() && !keyframe(error)) { sim_ = nullptr; return false; }
    sim_ = nullptr;
    RunManifest& m = manifest_;
    m.last_step = sim.step();
    m.final_hash = ecs::world_hash(sim.world());
    m.input_steps = stats_.input_steps;
    std::vector<std::uint8_t> log;
    log.reserve(kRunLogHeaderBytes + hashes_.size() * 8 + inputs_.size() + 256);
    log.insert(log.end(), kLogMagic, kLogMagic + 8);
    put_u32(log, kRunLogFormat);
    put_u32(log, m.base_hz);
    put_u64(log, m.first_step);
    put_u64(log, m.last_step - m.first_step);
    put_u32(log, m.hash_every);
    put_u32(log, 0);
    put_u64(log, m.input_steps);
    put_u64(log, 0);  // total, patched below
    put_u64(log, 0);  // checksum, patched below
    std::vector<std::uint8_t> tables;
    writer_.write_tables(tables);
    put_u32(log, static_cast<std::uint32_t>(tables.size()));
    log.insert(log.end(), tables.begin(), tables.end());
    for (const std::uint64_t h : hashes_) put_u64(log, h);
    log.insert(log.end(), inputs_.begin(), inputs_.end());
    const std::uint64_t total = log.size();
    std::memcpy(log.data() + 48, &total, 8);
    const std::uint64_t checksum = log_checksum(log);
    std::memcpy(log.data() + 56, &checksum, 8);
    m.log_bytes = log.size();
    m.log_xxh64 = core::xxh64(log.data(), log.size());
    out.manifest = m;
    out.log = std::move(log);
    out.keyframes = keyframes_;
    return true;
}


std::vector<VersionDifference> compare_build(const RunManifest& m) {
    std::vector<VersionDifference> d;
    auto diff = [&](std::string what, const std::string& recorded, std::string_view current) {
        if (recorded != current) d.push_back(VersionDifference{std::move(what), recorded, std::string(current)});
    };
    diff("engine commit", m.engine_commit, core::build_commit());
    diff("profile", m.profile, core::profile_name());
    diff("platform", m.platform, core::build_platform());
    diff("compiler", m.compiler, core::build_compiler());
    const auto now = core::modules();
    for (const ModuleRef& r : m.modules) {
        const auto it = std::find_if(now.begin(), now.end(), [&](const core::ModuleIdentity& id) { return id.name == r.name; });
        if (it == now.end()) { d.push_back(VersionDifference{"module " + r.name, r.version + "+" + r.commit, "(not linked)"}); continue; }
        diff("module " + r.name, r.version + "+" + r.commit, std::string(it->version) + "+" + std::string(it->commit));
    }
    for (const core::ModuleIdentity& id : now) {
        const bool recorded = std::any_of(m.modules.begin(), m.modules.end(), [&](const ModuleRef& r) { return r.name == id.name; });
        if (!recorded) d.push_back(VersionDifference{"module " + std::string(id.name), "(not linked)", std::string(id.version) + "+" + std::string(id.commit)});
    }
    return d;
}

namespace {

std::string dataset_text(const DatasetRef& r) { return r.version + " (" + r.licence + ", " + r.hash + ")"; }

void compare_dataset_lists(std::string_view kind, const std::vector<DatasetRef>& recorded, const std::vector<DatasetRef>& current, std::vector<VersionDifference>& out) {
    for (const DatasetRef& r : recorded) {
        const auto it = std::find_if(current.begin(), current.end(), [&](const DatasetRef& c) { return c.id == r.id; });
        if (it == current.end()) out.push_back(VersionDifference{std::string(kind) + " dataset " + r.id, dataset_text(r), "(not read)"});
        else if (!(*it == r)) out.push_back(VersionDifference{std::string(kind) + " dataset " + r.id, dataset_text(r), dataset_text(*it)});
    }
    for (const DatasetRef& c : current)
        if (std::none_of(recorded.begin(), recorded.end(), [&](const DatasetRef& r) { return r.id == c.id; }))
            out.push_back(VersionDifference{std::string(kind) + " dataset " + c.id, "(not read)", dataset_text(c)});
}

}  // namespace

std::unique_ptr<Replay> Replay::open(Recording r, const ReplayOptions& o, std::string& error) {
    JAGE_PROFILE_ZONE("run-replay-open", "sim");
    const RunManifest& m = r.manifest;
    if (r.log.size() != m.log_bytes || core::xxh64(r.log.data(), r.log.size()) != m.log_xxh64) { error = "run: the log's size or XXH64 differs from the manifest's"; return nullptr; }
    std::unique_ptr<RunLog> log = RunLog::open(std::move(r.log), error);
    if (log == nullptr) return nullptr;
    if (log->base_hz() != m.base_hz || log->first_step() != m.first_step || log->last_step() != m.last_step || log->hash_every() != m.hash_every || log->input_steps() != m.input_steps) {
        error = "run: the log's clock, steps or counts differ from the manifest's";
        return nullptr;
    }
    if (m.keyframes.empty() || r.keyframes.size() != m.keyframes.size() || m.keyframes.front().step != m.first_step) { error = "run: the recording has no start keyframe"; return nullptr; }
    for (std::size_t i = 0; i < m.keyframes.size(); ++i) {
        const KeyframeRef& k = m.keyframes[i];
        const ecs::Snapshot* s = r.keyframes[i].get();
        if (s == nullptr) { error = "run: keyframe " + k.file + " is missing"; return nullptr; }
        if ((i != 0 && k.step <= m.keyframes[i - 1].step) || k.step > m.last_step) { error = "run: keyframe " + k.file + " is out of order or outside the run"; return nullptr; }
        if (s->bytes().size() != k.bytes || core::xxh64(s->bytes().data(), s->bytes().size()) != k.xxh64) { error = "run: keyframe " + k.file + " differs from the manifest (size or XXH64)"; return nullptr; }
        TimeState t;
        if (!snapshot_time(*s, t, error)) { error = "run: keyframe " + k.file + ": " + error; return nullptr; }
        if (t.step != k.step || t.base_hz != m.base_hz || t.epoch_ns != m.epoch_ns) { error = "run: keyframe " + k.file + " holds another clock than the manifest"; return nullptr; }
        SnapshotScenario sc;
        const bool named = s->has(kScenarioSection);
        if (named != !m.scenario.empty() ||
            (named && (!snapshot_scenario(*s, sc, error) || sc.name != m.scenario || sc.seed != m.seed || core::json::write(params_object(sc.params)) != core::json::write(m.params)))) {
            error = "run: keyframe " + k.file + " names another scenario than the manifest";
            return nullptr;
        }
    }
    if (m.keyframes.front().xxh64 != m.scenario_hash) { error = "run: the start keyframe's XXH64 is not the manifest's scenario hash"; return nullptr; }
    auto rp = std::unique_ptr<Replay>(new Replay());
    rp->options_ = o;
    rp->log_ = std::move(log);
    rp->rec_ = std::move(r);
    rp->rec_.log.clear();  // the log owns the bytes now
    rp->differences_ = compare_build(rp->rec_.manifest);
    if (o.host_datasets != nullptr) compare_dataset_lists("host", rp->rec_.manifest.host_datasets, *o.host_datasets, rp->differences_);
    // strict compares everything the recording names: host datasets it cannot compare (none named) are differences too
    else if (o.strict)
        for (const DatasetRef& d : rp->rec_.manifest.host_datasets)
            rp->differences_.push_back(VersionDifference{"host dataset " + d.id, dataset_text(d), "(not named for comparison)"});
    return rp;
}

Replay::~Replay() {
    if (settings_active_ && settings_source.restore) settings_source.restore(nullptr);
    if (sim_ != nullptr && sim_->observer() == this) sim_->set_observer(nullptr);
}

void Replay::compare_datasets() {
    static const std::vector<DatasetRef> none;
    compare_dataset_lists("scenario", rec_.manifest.scenario_datasets, scenario_ != nullptr ? scenario_->datasets : none, differences_);
}

bool Replay::start(std::string& error) {
    if (options_.strict && !differences_.empty()) {
        error = "run: the recording differs from this build (" + differences_.front().what + ": recorded " + differences_.front().recorded + ", now " +
                differences_.front().current + (differences_.size() > 1 ? ", and " + std::to_string(differences_.size() - 1) + " more" : std::string()) + ") and strict replay refuses it";
        return false;
    }
    sim_->set_pace(Pace::Unbounded);
    sim_->pause(false);
    sim_->stop_at(last_step());
    sim_->set_observer(this);
    return true;
}

namespace {
std::string systems_text(const std::vector<SystemRef>& v) {
    if (v.empty()) return "(none)";
    std::string t;
    for (const SystemRef& r : v) t += (t.empty() ? "" : ", ") + r.name + " " + r.group + " " + std::to_string(r.hz) + " Hz";
    return t;
}
}  // namespace

bool Replay::build(std::string& error) {
    JAGE_PROFILE_ZONE("run-replay-build", "sim");
    if (sim_ != nullptr) { error = "run: the replay is built or attached already"; return false; }
    const RunManifest& m = rec_.manifest;
    if (m.scenario.empty()) {
        const RunHost* host = m.host.empty() ? nullptr : find_run_host(m.host);
        if (!m.host.empty() && host == nullptr) { error = "run: the recording's host " + m.host + " is not linked into this program"; return false; }
        if (host == nullptr && !m.systems.empty()) { error = "run: the recording names no scenario and no host but systems (" + systems_text(m.systems) + "): attach it to a Simulation that has them"; return false; }
        own_world_ = std::make_unique<ecs::World>();
        own_sim_ = std::make_unique<Simulation>(*own_world_, m.base_hz, m.epoch_ns);
        if (host != nullptr) own_scenario_ = host->build(*own_sim_, *own_world_, error);
        if ((host == nullptr || own_scenario_ != nullptr) && attach(*own_sim_, nullptr, error)) return true;
        if (host != nullptr && own_scenario_ == nullptr) error = "run: host " + m.host + ": " + error;
        own_scenario_.reset();
        own_sim_.reset();
        own_world_.reset();
        return false;
    }
    auto w = std::make_unique<ecs::World>();
    auto s = std::make_unique<Simulation>(*w);
    std::unique_ptr<ScenarioData> d = restore_scenario(rec_.keyframes.front(), *s, *w, error);
    if (d == nullptr) return false;
    if (const std::vector<SystemRef> now = system_refs(*s); now != m.systems) differences_.push_back(VersionDifference{"systems", systems_text(m.systems), systems_text(now)});
    own_world_ = std::move(w);
    own_sim_ = std::move(s);
    own_scenario_ = std::move(d);
    sim_ = own_sim_.get();
    scenario_ = own_scenario_.get();
    mark_restored(m.first_step);
    compare_datasets();
    if (start(error)) return true;
    sim_ = nullptr;
    scenario_ = nullptr;
    own_scenario_.reset();
    own_sim_.reset();
    own_world_.reset();
    return false;
}

bool Replay::attach(Simulation& sim, ScenarioData* scenario, std::string& error) {
    JAGE_PROFILE_ZONE("run-replay-attach", "sim");
    if (sim_ != nullptr) { error = "run: the replay is built or attached already"; return false; }
    if (sim.observer() != nullptr) { error = "run: the simulation is observed already (a recorder or a replay is attached)"; return false; }
    if (const std::vector<SystemRef> now = system_refs(sim); now != rec_.manifest.systems) {
        error = "run: the Simulation's systems (" + systems_text(now) + ") are not the recorded ones (" + systems_text(rec_.manifest.systems) + ")";
        return false;
    }
    if (options_.strict) {
        std::vector<VersionDifference> all = differences_;
        static const std::vector<DatasetRef> none;
        compare_dataset_lists("scenario", rec_.manifest.scenario_datasets, scenario != nullptr ? scenario->datasets : none, all);
        if (!all.empty()) {
            error = "run: the recording differs from this build (" + all.front().what + ": recorded " + all.front().recorded + ", now " + all.front().current + ") and strict replay refuses it";
            return false;
        }
    }
    if (!restore(rec_.keyframes.front(), sim, rec_.manifest.scenario.empty() ? nullptr : scenario, error)) return false;
    sim_ = &sim;
    scenario_ = scenario;
    mark_restored(first_step());
    compare_datasets();
    if (start(error)) return true;
    sim_ = nullptr;
    scenario_ = nullptr;
    return false;
}

bool Replay::seek(std::uint64_t step, std::string& error) {
    JAGE_PROFILE_ZONE("run-seek", "sim");
    if (sim_ == nullptr) { error = "run: build or attach the replay first"; return false; }
    if (step < first_step() || step > last_step()) {
        error = "run: step " + std::to_string(step) + " is outside the recording (" + std::to_string(first_step()) + " to " + std::to_string(last_step()) + ")";
        return false;
    }
    const std::vector<KeyframeRef>& ks = rec_.manifest.keyframes;
    std::size_t k = 0;
    for (std::size_t i = 0; i < ks.size(); ++i) if (ks[i].step <= step) k = i;
    const std::uint64_t now = sim_->step();
    const bool paused_before = sim_->paused();
    if (now < ks[k].step || now > step || (diverged() && now >= divergence_.step)) {
        // the clock's control state is the viewer's, not the keyframe's
        const Pace pace = sim_->pace();
        const bool paused = sim_->paused();
        const std::uint32_t num = sim_->scale_num(), den = sim_->scale_den();
        if (!restore(rec_.keyframes[k], *sim_, rec_.manifest.scenario.empty() ? nullptr : scenario_, error)) return false;
        sim_->set_pace(pace);
        sim_->pause(paused);
        (void)sim_->set_scale(num, den);
        if (ecs::world_hash(sim_->world()) != ks[k].world_hash) {
            error = "run: keyframe " + ks[k].file + " restores to another world hash than it recorded";
            return false;
        }
        mark_restored(ks[k].step);
    }
    sim_->stop_at(0);
    (void)sim_->run_until(step);
    sim_->stop_at(last_step());
    sim_->pause(paused_before);  // a divergence stop pauses; the viewer's pause state stays
    if (sim_->step() != step) {
        error = "run: the seek to step " + std::to_string(step) + " stopped at step " + std::to_string(sim_->step()) +
                (diverged() ? " (the replay diverges from step " + std::to_string(divergence_.step) + "; stop_on_divergence)" : std::string());
        return false;
    }
    return true;
}

void Replay::apply_trailing(Simulation& sim) {
    const std::span<const std::uint8_t> trailing = log_->inputs_at(last_step() + 1);
    if (trailing.empty()) return;
    std::string error;
    if (!log_->apply(sim.world(), trailing, error)) {
        core::emit(core::Severity::Error, "sim", "run replay: after step " + std::to_string(last_step()) + ": " + error);
        return;
    }
    ++applied_;
    restored_pending_ = sim.world().pending_command_count();  // the recording's own, not a host's
}

void Replay::restore_settings(std::uint64_t step) {
    if (!settings_source.restore || rec_.manifest.settings.empty()) return;
    const auto& changes = rec_.manifest.settings;
    const auto after = changes.upper_bound(step);
    if (after != changes.begin()) {
        settings_source.restore(&std::prev(after)->second);
        settings_active_ = true;
    }
}

void Replay::mark_restored(std::uint64_t step) {
    restore_settings(step);
    restored_at_ = step;
    restored_pending_ = sim_->world().pending_command_count();
    if (step == last_step()) apply_trailing(*sim_);
}

std::uint64_t Replay::run_to_end() {
    if (sim_ == nullptr || sim_->step() >= last_step()) return 0;
    sim_->stop_at(0);
    const std::uint64_t n = sim_->run_until(last_step());
    sim_->stop_at(last_step());
    return n;
}

void Replay::before_step(Simulation& sim, std::uint64_t step) {
    JAGE_PROFILE_ZONE("run-replay-inputs", "sim");
    if (step <= first_step() || step > last_step()) return;
    if (rec_.manifest.settings.contains(step)) restore_settings(step);
    const std::span<const std::uint8_t> entry = log_->inputs_at(step);
    ecs::World& w = sim.world();
    const std::size_t pending = w.pending_command_count();
    const std::size_t own = step == restored_at_ + 1 ? std::min(pending, restored_pending_) : 0;
    restored_at_ = kNotRestored;
    restored_pending_ = 0;
    if (pending > own) {
        dropped_ += pending - own;
        core::emit(core::Severity::Warning, "sim", "run replay: step " + std::to_string(step) + ": " + std::to_string(pending - own) + " host records dropped (a replay applies the recorded inputs only)");
    }
    if (!entry.empty()) {
        std::string error;
        if (!log_->apply(w, entry, error)) core::emit(core::Severity::Error, "sim", "run replay: step " + std::to_string(step) + ": " + error);
        else ++applied_;
        return;
    }
    if (pending != 0) ecs::discard_commands(w);
}

void Replay::after_step(Simulation& sim, std::uint64_t step) {
    JAGE_PROFILE_ZONE("run-replay-check", "sim");
    std::uint64_t recorded = 0;
    const bool has_hash = log_->hash_at(step, recorded);
    std::uint64_t now = 0, expected = 0;
    bool same = true;
    if (has_hash) {
        now = ecs::world_hash(sim.world());
        if (now != recorded) { same = false; expected = recorded; }
    }
    if (step == last_step()) apply_trailing(sim);
    const std::vector<KeyframeRef>& ks = rec_.manifest.keyframes;
    const auto kf = std::lower_bound(ks.begin(), ks.end(), step, [](const KeyframeRef& k, std::uint64_t s) { return k.step < s; });
    const bool at_keyframe = kf != ks.end() && kf->step == step && step != first_step();
    if (!has_hash && !at_keyframe) return;
    if (same && at_keyframe) {
        const std::uint64_t held = ecs::world_hash(sim.world());
        if (held != kf->world_hash) { same = false; expected = kf->world_hash; now = held; }
    }
    if (same) { ++checked_; return; }
    if (divergence_.step == 0) {
        divergence_ = Divergence{step, expected, now};
        core::emit(core::Severity::Warning, "sim", "run replay: step " + std::to_string(step) + " diverges: recorded world hash " + ecs::hash_text(expected) + ", replayed " + ecs::hash_text(now));
    }
    if (options_.stop_on_divergence) sim.stop_at(step);
}


namespace {

bool entity_of(const Value* v, ecs::Entity& e, std::string& error) {
    if (v == nullptr) { error = "input: entity is missing"; return false; }
    std::uint64_t id = 0;
    if (v->type() == core::json::Type::Int && v->as_int() > 0) {
        id = static_cast<std::uint64_t>(v->as_int());
    } else if (v->type() == core::json::Type::String) {
        const std::string& t = v->as_string();
        const std::size_t colon = t.find(':');
        if (colon == std::string::npos) {
            if (!parse_u64_text(t, id)) { error = "input: entity " + t + " is not an id"; return false; }
        } else {
            std::uint64_t index = 0, generation = 0;
            if (!parse_u64_text(std::string_view(t).substr(0, colon), index) || !parse_u64_text(std::string_view(t).substr(colon + 1), generation) || index > 0xFFFFFFFFu ||
                generation == 0 || generation >= ecs::CommandBuffer::kPlaceholder) {
                error = "input: entity " + t + " is not index:generation";
                return false;
            }
            id = generation << 32 | index;
        }
    } else {
        error = "input: entity is an id (number or text) or index:generation";
        return false;
    }
    e = ecs::Entity::from_id(id);
    if (!e.valid() || (e.generation & ecs::CommandBuffer::kPlaceholder) != 0) { error = "input: entity " + std::to_string(id) + " is not an entity id"; return false; }
    return true;
}

const schema::Type* component_of(const Value& in, std::string& error) {
    const Value* c = in.find("component");
    if (c == nullptr || c->type() != core::json::Type::String) { error = "input: component (a component name) is missing"; return nullptr; }
    const schema::Type* t = schema::find_type(std::string_view(c->as_string()));
    if (t == nullptr || !t->is_component) { error = "input: " + c->as_string() + " is not a registered component"; return nullptr; }
    return t;
}

// a value of `t` read from its document JSON form, constructed in `storage`
class TypedValue {
public:
    explicit TypedValue(const schema::Type& t) : t_(t), bytes_(new std::uint8_t[t.size == 0 ? 1 : t.size]()) {
        if (!t_.trivial && t_.copy != nullptr) t_.copy(bytes_.get(), t_.defaults);
        else if (t_.size != 0 && t_.defaults != nullptr) std::memcpy(bytes_.get(), t_.defaults, t_.size);
    }
    ~TypedValue() { if (!t_.trivial && t_.destroy != nullptr) t_.destroy(bytes_.get()); }
    TypedValue(const TypedValue&) = delete;
    TypedValue& operator=(const TypedValue&) = delete;
    [[nodiscard]] bool read(const Value* json, std::string& error) {
        if (json == nullptr) return true;  // the defaults
        if (json->type() != core::json::Type::Object) { error = "input: the value of " + std::string(t_.name) + " is not an object"; return false; }
        std::vector<schema::Issue> issues;
        if (schema::from_json(t_, *json, bytes_.get(), issues)) return true;
        error = "input: " + std::string(t_.name);
        for (const schema::Issue& i : issues)
            if (i.error) { error += (i.field.empty() ? ": " : "." + i.field + ": ") + i.message; break; }
        return false;
    }
    [[nodiscard]] const void* data() const noexcept { return bytes_.get(); }
private:
    const schema::Type& t_;
    std::unique_ptr<std::uint8_t[]> bytes_;
};

}  // namespace

bool record_input(ecs::World& w, const Value& input, std::string& error) {
    if (input.type() != core::json::Type::Object) { error = "input: an object with op"; return false; }
    const Value* opv = input.find("op");
    if (opv == nullptr || opv->type() != core::json::Type::String) { error = "input: op is missing (set, create, destroy, enable, disable, add, remove)"; return false; }
    const std::string& op = opv->as_string();
    if (op != "create" && op != "destroy" && op != "enable" && op != "disable" && op != "add" && op != "remove" && op != "set") {
        error = "input: unknown op " + op + " (set, create, destroy, enable, disable, add, remove)";
        return false;
    }
    ecs::CommandBuffer& cb = w.commands();
    if (op == "create") {
        const Value* comps = input.find("components");
        if (comps != nullptr && comps->type() != core::json::Type::Object) { error = "input: components is an object of component names and values"; return false; }
        std::vector<const schema::Type*> types;
        std::vector<std::unique_ptr<TypedValue>> values;
        if (comps != nullptr)
            for (const auto& [name, value] : comps->as_object()) {
                const schema::Type* t = schema::find_type(std::string_view(name));
                if (t == nullptr || !t->is_component) { error = "input: " + name + " is not a registered component"; return false; }
                auto v = std::make_unique<TypedValue>(*t);
                if (!v->read(&value, error)) return false;
                types.push_back(t);
                values.push_back(std::move(v));
            }
        std::vector<ecs::TypeId> ids;
        std::size_t row_bytes = 0;
        for (const schema::Type* t : types) { ids.push_back(t->hash); row_bytes += t->size; }
        if (ecs::chunk_capacity(types.size(), row_bytes) == 0) {
            error = "input: a create of " + std::to_string(row_bytes) + " bytes per row does not fit one chunk (at most " + std::to_string(ecs::max_row_bytes(types.size())) + " bytes for " + std::to_string(types.size()) + " components)";
            return false;
        }
        const ecs::Entity e = cb.create(ids);
        for (std::size_t i = 0; i < types.size(); ++i) cb.set(e, types[i]->hash, values[i]->data(), types[i]->size);
        return true;
    }
    ecs::Entity e;
    if (!entity_of(input.find("entity"), e, error)) return false;
    if (op == "destroy") { cb.destroy(e); return true; }
    if (op == "enable" || op == "disable") { cb.set_enabled(e, op == "enable"); return true; }
    if (op == "add" || op == "remove" || op == "set") {
        const schema::Type* t = component_of(input, error);
        if (t == nullptr) return false;
        if (op != "remove" && w.alive(e) && !w.can_add(e, t->hash)) { error = "input: " + std::string(t->name) + " does not fit the entity's row in one chunk"; return false; }
        if (op == "add") { cb.add(e, t->hash); return true; }
        if (op == "remove") { cb.remove(e, t->hash); return true; }
        TypedValue v(*t);
        if (!v.read(input.find("value"), error)) return false;
        cb.set(e, t->hash, v.data(), t->size);
        return true;
    }
    error = "input: unknown op " + op + " (set, create, destroy, enable, disable, add, remove)";
    return false;
}

bool dataset_from_file(std::string_view id, std::string_view version, std::string_view licence, std::string_view file, DatasetRef& out, std::string& error) {
    if (id.empty() || version.empty() || licence.empty()) { error = "dataset: an id, a version and a licence"; return false; }
    platform::MappedFile mapped;
    if (!mapped.open(file)) {
        // an empty file maps to nothing on some platforms: read it instead
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(file, bytes)) { error = "dataset " + std::string(id) + ": cannot read " + std::string(file); return false; }
        out = DatasetRef{std::string(id), std::string(version), std::string(licence), "xxh64:" + hex(core::xxh64(bytes.data(), bytes.size()))};
        return true;
    }
    const std::span<const std::uint8_t> b = mapped.bytes();
    out = DatasetRef{std::string(id), std::string(version), std::string(licence), "xxh64:" + hex(core::xxh64(b.data(), b.size()))};
    return true;
}

namespace {
std::vector<RunHost>& host_registry() noexcept {
    static std::vector<RunHost> r;
    return r;
}
}  // namespace

RunHostRegistration::RunHostRegistration(const RunHost& h) noexcept {
    std::vector<RunHost>& r = host_registry();
    for (RunHost& e : r)
        if (e.name == h.name) { e = h; return; }
    r.push_back(h);
}

const RunHost* find_run_host(std::string_view name) noexcept {
    for (const RunHost& h : host_registry())
        if (h.name == name) return &h;
    return nullptr;
}

bool record_scenario(const ScenarioRecording& q, Recording& out, std::string& error) {
    JAGE_PROFILE_ZONE("run-record-scenario", "sim");
    std::vector<std::pair<std::uint64_t, const Value*>> inputs;
    for (const auto& [step, in] : q.inputs) {
        if (step < 1 || step > q.steps) { error = "run: an input applies at step " + std::to_string(step) + ", outside steps 1 to " + std::to_string(q.steps); return false; }
        inputs.emplace_back(step, &in);
    }
    std::stable_sort(inputs.begin(), inputs.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    ecs::World w;
    w.set_phase_execution(q.execution);
    Simulation sim(w, q.hz != 0 ? q.hz : scenario_base_hz(q.scenario), q.epoch_ns);
    const std::unique_ptr<ScenarioData> data = create_scenario(q.scenario, sim, w, q.seed, static_cast<std::size_t>(q.entities), error, q.params);
    if (data == nullptr) return false;
    sim.set_pace(Pace::Unbounded);
    std::unique_ptr<Recorder> rec = Recorder::start(sim, data.get(), q.options, error);
    if (rec == nullptr) return false;
    std::size_t next = 0;
    while (sim.step() < q.steps) {
        // the inputs of the next step are host records made now, between the steps
        for (; next < inputs.size() && inputs[next].first == sim.step() + 1; ++next)
            if (!record_input(w, *inputs[next].second, error)) { error = "run: the input for step " + std::to_string(inputs[next].first) + ": " + error; return false; }
        const std::uint64_t until = next < inputs.size() ? std::min(q.steps, inputs[next].first - 1) : q.steps;
        (void)sim.run_until(std::max(until, sim.step() + 1));
    }
    return rec->finish(out, error);
}

}  // namespace jage::sim
