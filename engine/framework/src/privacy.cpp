#include "jage/framework/privacy.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "privacy_internal.hpp"
#include "jage/assets/http.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/version.hpp"
#include "jage/net/crypto.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/fatal.hpp"
#include "jage/player/player.hpp"
#include "jage/player/reports.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"

namespace jage::framework {
using namespace jage;
namespace json = core::json;
namespace {

constexpr std::string_view keys[] = {"endpoint", "apiKey", "selfHostedEu", "controller", "privacyContact",
    "privacyVersion", "retentionDays", "captureErrors", "flushIntervalSeconds", "eventsEn", "eventsDe"};
JAGE_SETTINGS_SECTION("telemetry", keys);

constexpr std::int64_t second = 1000000000;
constexpr std::int64_t max_forward_skew_ns = 300 * second;

std::string id() {
    std::array<std::uint8_t, 16> bytes{};
    net::random_bytes(bytes);
    return core::sha256(bytes).hex().substr(0, 32);
}

std::string format_wall_utc(std::int64_t wall) {
    char text[21]{};
    platform::format_utc(wall, text);
    return std::string(text);
}

std::string field(const json::Value& v, std::string_view key) {
    const auto* f = v.find(key);
    return f && f->type() == json::Type::String ? f->as_string() : std::string{};
}

bool notice_field(const json::Value& config, std::string_view key) {
    const auto value = field(config, key);
    return value.size() <= 8192 && value.find_first_not_of(" \t\n\r\f\v") != value.npos;
}

bool flag(const json::Value& v, std::string_view key) {
    const auto* f = v.find(key);
    return f && f->type() == json::Type::Bool && f->as_bool();
}

int number(const json::Value& v, std::string_view key, int fallback, int limit) {
    const auto* f = v.find(key);
    return f && f->type() == json::Type::Int && f->as_int() > 0 && f->as_int() <= limit ? static_cast<int>(f->as_int()) : fallback;
}

std::string clean(std::string_view text, std::size_t limit) {
    auto line = telemetry::scrub(text);
    line.resize(core::utf8_prefix(line, limit));
    return line;
}

bool is_crash_category(const json::Value& entry) {
    return entry.find("kind") != nullptr || field(entry, "category") == "crash";
}

json::Value scrub_json(const json::Value& v) {
    switch (v.type()) {
        case json::Type::String: return json::Value(clean(v.as_string(), 512));
        case json::Type::Array: {
            json::Array arr;
            arr.reserve(v.as_array().size());
            for (const json::Value& el : v.as_array()) arr.push_back(scrub_json(el));
            return json::Value(std::move(arr));
        }
        case json::Type::Object: {
            json::Object obj;
            obj.reserve(v.as_object().size());
            for (const auto& [k, val] : v.as_object()) obj.emplace_back(k, scrub_json(val));
            return json::Value(std::move(obj));
        }
        default: return v;
    }
}

json::Value scrub_typed_json(const schema::Type& type, const json::Value& v);

json::Value scrub_field_value(const schema::Field& f, const json::Value& v) {
    if (f.kind == schema::Kind::EntityRef || f.kind == schema::Kind::AssetRef || f.kind == schema::Kind::Enum) return v;
    if (f.kind == schema::Kind::Struct) {
        const schema::Type* sub = schema::find_type(f.type);
        if (sub == nullptr) return scrub_json(v);
        if (schema::fixed_text(*sub)) return scrub_json(v);
        if (f.count > 1 && v.type() == json::Type::Array) {
            json::Array arr;
            arr.reserve(v.as_array().size());
            for (const json::Value& el : v.as_array()) arr.push_back(scrub_typed_json(*sub, el));
            return json::Value(std::move(arr));
        }
        return scrub_typed_json(*sub, v);
    }
    if (f.kind == schema::Kind::Buffer && v.type() == json::Type::Array) {
        if (f.element == schema::Kind::EntityRef || f.element == schema::Kind::AssetRef || f.element == schema::Kind::Enum) return v;
        if (f.element == schema::Kind::Struct) {
            const schema::Type* sub = schema::find_type(f.type);
            if (sub != nullptr && !schema::fixed_text(*sub)) {
                json::Array arr;
                arr.reserve(v.as_array().size());
                for (const json::Value& el : v.as_array()) arr.push_back(scrub_typed_json(*sub, el));
                return json::Value(std::move(arr));
            }
        }
    }
    return scrub_json(v);
}

json::Value scrub_typed_json(const schema::Type& type, const json::Value& v) {
    if (v.type() != json::Type::Object) return scrub_json(v);
    json::Object obj;
    obj.reserve(v.as_object().size());
    for (const auto& [k, val] : v.as_object()) {
        if (k == "$v") {
            obj.emplace_back(k, val);
            continue;
        }
        const schema::Field* field_def = nullptr;
        for (const schema::Field& f : type.fields) {
            if (f.name == k) { field_def = &f; break; }
        }
        if (field_def != nullptr) obj.emplace_back(k, scrub_field_value(*field_def, val));
        else obj.emplace_back(k, scrub_json(val));
    }
    return json::Value(std::move(obj));
}

std::string fingerprint(std::string_view kind, std::string_view text) {
    std::string key(kind);
    for (char c : text) if (c < '0' || c > '9') key += c;
    return core::sha256(key).hex().substr(0, 16);
}

constexpr std::int64_t kFlushRetrySeconds = 5;  // between a lost request and the next one a flush asks for

struct DeliveryState {
    int interval = 30;
    int delay = 30;
    std::int64_t retry = 0;
    std::int64_t flush_retry = 0;
    bool refused = false;
};

struct PreparedBatch {
    std::string body;
    std::vector<std::string> ids;
};

struct Service {
    Consent choice;
    json::Value config;
    std::string url, policy, session, at, root, game_version, log_identity, log_mark;
    std::uint64_t log_from = 0;  // the mark's line is behind it
    bool warned = false;
    platform::FileLock owner;
    std::deque<std::string> tail;
    std::deque<std::int64_t> recent;
    std::map<std::string, unsigned> repeats, counters;
    std::map<std::string, std::string> settings;
    bool accessibility_sent = false;
    unsigned reports = 0;
    std::uint32_t session_faults = 0;
    json::Array items;
    std::int64_t started = 0, last_write = 0, turn = 0, max_age_ns = kPrivacyQueueMaxAgeSeconds * second;  // turn: the worker's next one of its own
    DeliveryState delivery;
    std::function<std::int64_t()> wall_clock;
    std::function<std::int64_t()> mono_clock;
    std::function<int(std::string_view, std::string_view, std::string_view)> post_fn;
    bool enabled = false, paused = false, stopping = false, leaving = false, requested = false, sending = false, had_fatal = false;
    platform::ThreadHandle worker;
    std::condition_variable_any wake;

    std::int64_t now_wall() const { return wall_clock ? wall_clock() : platform::wall_ns(); }
    std::int64_t now_monotonic() const { return mono_clock ? mono_clock() : platform::monotonic_ns(); }
    std::string now_utc() const { return format_wall_utc(now_wall()); }

    void configure(const json::Value& telemetry, std::string_view version);
    std::size_t prune(std::int64_t now_ns);
    void mark_log();
    void previous_tail(const json::Value& state);
    void restore();
    bool save();
    bool apply_consent(bool crashes, bool usage);
    void append_at(json::Value item, std::int64_t now_ns);
    void event(std::string_view name, std::string_view key, std::string_view value);
    bool typed_event(const schema::Type& type, const json::Value& payload);
    bool count(std::string_view key);
    bool settings_saved(std::string_view data);
    void flush_counts();
    void end_session();
    void crash(std::string_view kind, std::string_view type, std::string_view message);
    std::int64_t take_turn(bool& asked);
    bool prepare_batch(PreparedBatch& batch, bool asked);
    void complete_batch(const std::vector<std::string>& ids, int status, std::string& warning);
    void send();
};

// File operations under the gate can emit a diagnostic on the calling thread.
struct PrivacyGate {
    std::mutex mutex;
    static inline thread_local bool held_here = false;
    void lock() { mutex.lock(); held_here = true; }
    void unlock() { held_here = false; mutex.unlock(); }
};

// never destroyed: a thread of the .NET runtime may emit a diagnostic while the process ends
PrivacyGate& gate = *new PrivacyGate;
std::unique_ptr<Service>& active = *new std::unique_ptr<Service>;

void Service::configure(const json::Value& telemetry, std::string_view version) {
    enabled = true;
    // the project's own value, never a player's text: written as it is
    game_version = core::valid_utf8(version) ? version.substr(0, core::utf8_prefix(version, 64)) : std::string_view();
    if (telemetry.type() == json::Type::Object && flag(telemetry, "selfHostedEu")) {
        config = telemetry;
        url = field(telemetry, "endpoint");
        const auto token = field(telemetry, "apiKey");
        choice.configured = telemetry::valid_endpoint(url) && token.size() <= 1024 &&
            notice_field(telemetry, "controller") && notice_field(telemetry, "privacyContact") &&
            std::all_of(token.begin(), token.end(), [](unsigned char c) { return c > 32 && c < 127; }) &&
            (!telemetry.find("privacyVersion") || number(telemetry, "privacyVersion", 0, 1000000) != 0);
    }
    if (choice.configured) {
        policy = core::sha256(json::write_line(config)).hex();
        max_age_ns = queue_max_age_seconds(number(config, "retentionDays", 90, 3650)) * second;
        delivery.interval = number(config, "flushIntervalSeconds", 30, 3600);
        delivery.delay = delivery.interval;
        delivery.retry = delivery.flush_retry = 0;
    }
}

std::size_t Service::prune(std::int64_t now_ns) {
    return std::erase_if(items, [&](const auto& entry) { return queue_item_expired(field(entry, "time"), now_ns, max_age_ns); });
}

void Service::append_at(json::Value item, std::int64_t now_ns) {
    (void)prune(now_ns);
    if (queue_item_expired(field(item, "time"), now_ns, max_age_ns)) return;
    items.push_back(std::move(item));
    while (items.size() > kPrivacyQueueMaxItems || json::write_line(items).size() > kPrivacyQueueMaxBytes) {
        const auto first = std::find_if(items.begin(), items.end(), [](const auto& entry) { return !is_crash_category(entry); });
        items.erase(first == items.end() ? items.begin() : first);
    }
}

void Service::event(std::string_view name, std::string_view key, std::string_view value) {
    if (!choice.usage) return;
    const std::int64_t now = now_wall();
    append_at(json::Object{{"id", id()}, {"sessionId", session}, {"time", format_wall_utc(now)}, {"name", name},
                           {"properties", json::Array{json::Object{{"key", key}, {"value", clean(value, 512)}}}}}, now);
}

bool Service::typed_event(const schema::Type& type, const json::Value& payload) {
    const bool crash_cat = type.telemetry_category == schema::TelemetryCategory::Crash;
    if (crash_cat ? !choice.crashes : !choice.usage) return false;
    json::Value scrubbed = scrub_typed_json(type, payload);
    const std::int64_t now = now_wall();
    append_at(json::Object{{"id", id()}, {"sessionId", session}, {"time", format_wall_utc(now)}, {"name", std::string(type.name)},
                           {"version", static_cast<std::int64_t>(type.version)},
                           {"category", std::string(schema::telemetry_category_name(type.telemetry_category))},
                           {"data", std::move(scrubbed)}}, now);
    return true;
}

bool Service::count(std::string_view key) {
    if (!choice.usage || key.empty() || key.size() > 64 ||
        key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_.-") != key.npos) return false;
    const std::string name(key);
    if (counters.size() >= 64 && !counters.contains(name)) return false;
    auto& value = counters[name];
    if (value < 1000000) ++value;
    return true;
}

bool Service::settings_saved(std::string_view data) {
    if (!choice.usage || data.size() > 32768) return false;
    json::Value values;
    json::ParseError error;
    if (!json::parse(data, values, error) || values.type() != json::Type::Object) return false;
    constexpr std::string_view accessibility[] = {
        "reduceMotion", "textSize", "contrastLevel", "focusMarker", "subtitles", "subtitleSize", "subtitleBackground",
        "subtitleColor", "subtitleSpeakerNames", "soundCaptions", "monoAudio", "holdInsteadOfMash", "toggleInsteadOfHold",
        "bindingListenSeconds", "haptics", "reduceHaptics", "screenShake", "cameraBob", "motionBlur", "cameraSpeed",
        "autoCamera", "screenReader"};
    json::Array properties;
    std::map<std::string, std::string> snapshot;
    for (const auto& [key, value] : values.as_object()) {
        if (key == "crashReports" || key == "usageData" || key == "shownBootSteps" || key.size() > 55 ||
            (!value.is_number() && value.type() != json::Type::Bool)) continue;
        auto text = json::write_line(value);
        if (text.ends_with('\n')) text.pop_back();
        if (auto old = settings.find(key); old != settings.end() && old->second != text) (void)count("settings." + key);
        snapshot[key] = text;
        if (!accessibility_sent && std::ranges::find(accessibility, key) != std::end(accessibility))
            properties.emplace_back(json::Object{{"key", key}, {"value", text}});
    }
    settings = std::move(snapshot);
    if (!properties.empty()) {
        accessibility_sent = true;
        const std::int64_t now = now_wall();
        append_at(json::Object{{"id", id()}, {"sessionId", session}, {"time", format_wall_utc(now)}, {"name", "accessibility"}, {"properties", std::move(properties)}}, now);
    }
    return true;
}

void Service::flush_counts() {
    if (!choice.usage || counters.empty()) return;
    json::Array properties;
    for (const auto& [key, value] : counters) properties.emplace_back(json::Object{{"key", key}, {"value", std::to_string(value)}});
    counters.clear();
    const std::int64_t now = now_wall();
    append_at(json::Object{{"id", id()}, {"sessionId", session}, {"time", format_wall_utc(now)}, {"name", "usage"}, {"properties", std::move(properties)}}, now);
}

void Service::end_session() {
    stopping = true;
    flush_counts();
    if (!choice.usage) return;
    const std::int64_t elapsed_ns = std::max<std::int64_t>(0, now_monotonic() - started);
    const std::uint64_t secs = static_cast<std::uint64_t>(elapsed_ns / second);
    event("session_end", "seconds", std::to_string(secs));
    const schema::Type* type = schema::find_type("SessionTelemetry");
    if (type == nullptr || !type->is_telemetry) return;
    SessionTelemetry summary{};
    summary.duration_seconds = static_cast<std::uint32_t>(std::min<std::uint64_t>(secs, std::numeric_limits<std::uint32_t>::max()));
    summary.clean_exit = !had_fatal && session_faults == 0;
    summary.crash_count = session_faults;
    json::Value payload;
    std::vector<schema::Issue> issues;
    if (schema::telemetry_to_json(*type, &summary, payload, issues)) (void)typed_event(*type, payload);
}

void Service::crash(std::string_view kind, std::string_view type, std::string_view message) {
    if (!choice.crashes) return;
    const std::int64_t wall = now_wall();
    (void)prune(wall);
    const auto first = message.find('\n');
    const auto line = clean(message.substr(0, first), 512);
    const auto hash = fingerprint(type, line);
    for (auto& item : items) {
        if (field(item, "fingerprint") != hash || field(item, "sessionId") != session) continue;
        item.set("count", std::min(number(item, "count", 1, 1000000) + 1, 1000000));
        return;
    }
    const auto now = now_monotonic();
    while (!recent.empty() && recent.front() <= now - 60 * second) recent.pop_front();
    if (reports >= 30 || recent.size() >= 5 || repeats[hash] >= 3) return;
    ++repeats[hash];
    ++reports;
    recent.push_back(now);
    json::Array log;
    for (const auto& entry : tail) log.emplace_back(entry);
    append_at(json::Object{{"id", id()}, {"sessionId", session}, {"time", format_wall_utc(wall)}, {"kind", kind},
        {"type", clean(type, 80)}, {"message", line}, {"fingerprint", hash}, {"count", 1}, {"log", std::move(log)},
        {"stackTrace", first == message.npos || kind == "fatal-exit" ? "" : clean(message.substr(first + 1), 2048)},
        {"platform", core::build_platform()}, {"operatingSystem", clean(platform::os_version(), 160)},
        {"systemMemoryMB", platform::physical_memory_bytes() >> 20}, {"gameVersion", game_version}, {"frameworkVersion", core::version_string()}}, wall);
}

std::string log_key(const platform::FileIdentity& info) {
    return core::sha256(std::to_string(info.volume) + "/" + std::to_string(info.file)).hex();
}

void Service::mark_log() {
    platform::FileIdentity info;
    log_identity.clear();
    log_from = 0;
    log_mark.clear();
    if (!platform::file_identity(player::log_path(), info)) return;
    log_identity = log_key(info);
    log_from = info.size;
    log_mark = id();
    // a line from before the choice may still wait for its write; the log keeps the order, so this one stands behind it
    core::emit(core::Severity::Info, "report", "crash reports take the log's lines behind this one, mark " + log_mark);
}

void Service::previous_tail(const json::Value& state) {
    const auto path = player::previous_log_path();
    const auto* offset = state.find("logFrom");
    const auto mark = field(state, "logMark");
    platform::FileIdentity info;
    platform::MappedFile file;
    if (mark.size() != 32 || !offset || offset->type() != json::Type::Int || offset->as_int() < 0 ||
        !platform::file_identity(path, info) || field(state, "logKey") != log_key(info) ||
        !file.open(path) || file.bytes().size() <= static_cast<std::uint64_t>(offset->as_int())) return;
    auto bytes = file.bytes().subspan(static_cast<std::size_t>(offset->as_int()));
    std::string_view lines(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    const auto marked = lines.find(mark);
    const auto behind = marked == lines.npos ? marked : lines.find('\n', marked);
    if (behind == lines.npos) return;  // the mark was lost: nothing tells what is from before the choice
    lines.remove_prefix(behind + 1);
    if (lines.size() > 16384) {
        const auto start = lines.find('\n', lines.size() - 16384);
        if (start == lines.npos) return;
        lines.remove_prefix(start + 1);
    }
    while (!lines.empty()) {
        const auto end = lines.find('\n');
        if (end != 0) {
            if (tail.size() == 30) tail.pop_front();
            tail.push_back(clean(lines.substr(0, end), 300));
        }
        if (end == lines.npos) break;
        lines.remove_prefix(end + 1);
    }
}

bool Service::save() {
    (void)prune(now_wall());
    if (!choice.answered || !owner.held()) return false;
    last_write = now_monotonic();
    auto path = platform::join(root, "consent.json");
    const auto data = json::write_line(json::Object{{"policy", policy}, {"date", at}, {"crashes", choice.crashes},
        {"usage", choice.usage}, {"logKey", log_identity}, {"logFrom", log_from}, {"logMark", log_mark}, {"running", choice.crashes && !paused && !stopping}, {"items", items}});
    if (platform::write_text(path, data)) return true;
    (void)platform::remove_file(path);
    return false;
}

bool Service::apply_consent(bool crashes, bool usage) {
    if (!choice.configured) return false;
    const bool begin = usage && !choice.usage;
    if (!usage) {
        settings.clear();
        counters.clear();
        accessibility_sent = false;
    }
    if (crashes && !choice.crashes) mark_log();
    if (!crashes) {
        log_identity.clear();
        log_mark.clear();
        log_from = 0;
        tail.clear();
        recent.clear();
        repeats.clear();
        reports = 0;
        if (!usage) {
            session_faults = 0;
            had_fatal = false;
        }
    }
    std::erase_if(items, [&](const auto& entry) { return is_crash_category(entry) ? !crashes : !usage; });
    at = now_utc();
    choice = {true, true, crashes, usage};
    if (!crashes && !usage) session.clear();
    else if (session.empty()) session = id();
    if (begin) {
        started = now_monotonic();
        event("session_start", "startedAt", at);
    }
    (void)save();
    return true;
}

void Service::restore() {
    if (root.empty() || !platform::create_directories(root) || platform::is_link(root) ||
        !platform::set_file_mode(root, 0700) || !owner.acquire(platform::join(root, "lock"))) return;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file_below(root, "consent.json", kPrivacyQueueMaxBytes + 2048, bytes) || bytes.empty()) return;
    json::Value state;
    json::ParseError error;
    if (!json::parse({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, state, error) ||
        field(state, "policy") != policy || field(state, "date").size() != 20 ||
        !state.find("crashes") || state.find("crashes")->type() != json::Type::Bool ||
        !state.find("usage") || state.find("usage")->type() != json::Type::Bool) {
        (void)platform::remove_file(platform::join(root, "consent.json"));
        return;
    }
    choice = {true, true, flag(state, "crashes"), flag(state, "usage")};
    at = field(state, "date");
    const std::int64_t now = now_wall();
    bool dropped = false;
    if (const auto* stored = state.find("items"); stored && stored->type() == json::Type::Array) {
        if (stored->as_array().size() <= kPrivacyQueueMaxItems) {
            for (const auto& entry : stored->as_array()) {
                const bool crash_item = is_crash_category(entry);
                if (field(entry, "id").size() != 32 || !(crash_item ? choice.crashes : choice.usage) ||
                    queue_item_expired(field(entry, "time"), now, max_age_ns)) {
                    dropped = true;
                    continue;
                }
                append_at(entry, now);
            }
        } else {
            dropped = true;
        }
    }
    if (!choice.crashes && !choice.usage) {
        if (dropped) (void)save();
        return;
    }
    session = id();
    started = now_monotonic();
    if (choice.crashes) {
        if (flag(state, "running")) {
            previous_tail(state);
            crash("unclean-exit", "Previous session", "The last session did not shut down cleanly");
            tail.clear();
        }
        mark_log();
    }
    event("session_start", "startedAt", now_utc());
    (void)save();
}

// What is left until the worker's next turn, or 0 for a turn taken, with `asked` when a flush asked for it; a flush stays asked for until its turn.
std::int64_t Service::take_turn(bool& asked) {
    const std::int64_t now = now_monotonic();
    const std::int64_t due = !requested ? turn : delivery.refused ? 0 : delivery.flush_retry;
    if (due > now) return due - now;
    turn = now + delivery.interval * second;
    asked = std::exchange(requested, false);
    return 0;
}

bool Service::prepare_batch(PreparedBatch& batch, bool asked) {
    if (paused) return false;
    flush_counts();
    const std::int64_t wall = now_wall();
    const bool expired = prune(wall) > 0;
    const std::int64_t mono = now_monotonic();
    if (expired || (!items.empty() && mono - last_write >= 60 * second)) (void)save();
    // a flush repeats a lost request after a short wait and keeps the wait a server asked for
    if (mono < (asked && !delivery.refused ? delivery.flush_retry : delivery.retry)) return false;
    if (items.empty()) return false;
    json::Array crashes, events;
    batch.ids.clear();
    for (const auto& entry : items) {
        if (batch.ids.size() >= 20) break;
        if (is_crash_category(entry) ? !choice.crashes : !choice.usage) continue;
        (entry.find("kind") ? crashes : events).push_back(entry);
        batch.ids.push_back(field(entry, "id"));
    }
    if (batch.ids.empty()) return false;
    const auto categories = choice.crashes ? (choice.usage ? "crashReports,usageData" : "crashReports") : "usageData";
    batch.body = json::write_line(json::Object{{"schema", 1}, {"sentAt", format_wall_utc(wall)}, {"game", clean(platform::application_name(), 120)},
        {"gameVersion", game_version}, {"frameworkVersion", core::version_string()}, {"platform", core::build_platform()},
        {"consentVersion", number(config, "privacyVersion", 1, 1000000)}, {"consentedAt", at}, {"consent", categories},
        {"crashes", std::move(crashes)}, {"events", std::move(events)}});
    return true;
}

void Service::complete_batch(const std::vector<std::string>& ids, int status, std::string& warning) {
    if (status == 0 || status == 408 || status == 429 || status >= 500) {
        if (prune(now_wall()) > 0) (void)save();
        delivery.refused = status == 429 || status >= 500;
        delivery.delay = std::min(3600, delivery.delay * 2);
        const std::int64_t mono = now_monotonic();
        delivery.retry = mono + delivery.delay * second;
        delivery.flush_retry = std::min(delivery.retry, mono + kFlushRetrySeconds * second);
        return;
    }
    delivery.delay = delivery.interval;
    delivery.retry = delivery.flush_retry = 0;
    delivery.refused = false;
    std::erase_if(items, [&](const auto& entry) { return std::find(ids.begin(), ids.end(), field(entry, "id")) != ids.end(); });
    (void)save();
    if (status < 200 || status >= 300) warning = "telemetry refused with HTTP " + std::to_string(status);
    else if (!items.empty()) requested = true;
}

void Service::send() {
    platform::set_current_thread_name("jage-telemetry");
    assets::http::Options options;
    options.bearer = field(config, "apiKey");
    options.headers = {{"Content-Type", "application/json"}, {"X-SF-Telemetry-Schema", "1"}};
    options.max_response_bytes = 4096;
    options.timeout_ms = 2500;
    std::unique_lock lock(gate);
    turn = now_monotonic() + delivery.interval * second;
    while (!leaving) {
        bool asked = false;
        if (const std::int64_t left = take_turn(asked); left > 0) {
            wake.wait_for(lock, std::chrono::nanoseconds(left));
            continue;
        }
        PreparedBatch batch;
        if (!prepare_batch(batch, asked)) continue;
        sending = true;
        lock.unlock();
        int status = 0;
        {
            JAGE_PROFILE_ZONE("framework.privacy.send", "framework");
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(batch.body.data());
            assets::http::Response response;
            options.deadline_ns = platform::monotonic_ns() + 3 * second;
            if (assets::http::request("POST", url, {bytes, batch.body.size()}, response, options)) status = response.status;
        }
        lock.lock();
        sending = false;
        std::string warning;
        complete_batch(batch.ids, status, warning);
        if (!warning.empty()) {
            lock.unlock();
            core::emit(core::Severity::Warning, "report", warning);
            lock.lock();
        }
    }
}

// Ends the thread when game code ends the process itself; the stored state keeps "running", so the next start reports it.
void stop_at_exit() noexcept {
    platform::ThreadHandle worker;
    {
        const std::lock_guard lock(gate);
        if (!active) return;
        active->leaving = true;
        active->wake.notify_one();
        std::swap(worker, active->worker);
    }
    if (worker.joinable) platform::join_thread(worker);
}

void start(std::string_view project) {
    json::Value definition;
    json::ParseError error;
    std::string text;
    if (!platform::read_text(platform::join(project, "project.json"), text) || !json::parse(text, definition, error)) return;
    const auto* settings = definition.find("settings");
    if (!settings || !flag(*settings, "framework")) return;
    auto s = std::make_unique<Service>();
    std::string version;
    if (const auto* game = settings->find("player")) version = field(*game, "version");
    const auto* telemetry = settings->find("telemetry");
    s->configure(telemetry ? *telemetry : json::Value{}, version);
    const std::lock_guard lock(gate);
    active = std::move(s);
    if (!active->choice.configured) return;
    const auto data = platform::persistent_data_path();
    if (!data.empty()) active->root = platform::join(data, "jage-privacy");
    active->restore();
    static const bool registered = std::atexit(&stop_at_exit) == 0;
    (void)registered;
    if (!platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, [](void* data_ptr) {
        static_cast<Service*>(data_ptr)->send();
    }, active.get(), active->worker)) active->choice = {};
}

void finish() {
    std::unique_lock lock(gate);
    if (!active) return;
    auto s = std::move(active);
    s->leaving = true;
    s->end_session();
    s->wake.notify_one();
    lock.unlock();
    if (s->worker.joinable) platform::join_thread(s->worker);
    (void)s->save();
}

void record(const core::Diagnostic& diagnostic) {
    if (PrivacyGate::held_here || diagnostic.subsystem == "report" || diagnostic.subsystem == "previous") return;
    const std::lock_guard lock(gate);
    if (!active || (!active->choice.crashes && !active->choice.usage)) return;
    auto& s = *active;
    const auto message = diagnostic.message;
    if (diagnostic.subsystem == "FatalExit" || diagnostic.severity == core::Severity::Fatal) {
        s.had_fatal = true;
        ++s.session_faults;
        if (s.choice.crashes) {
            s.crash("fatal-exit", diagnostic.subsystem, message);
            s.paused = true;
            (void)s.save();
        }
    } else if (scripting::emitting_fault()) {
        ++s.session_faults;
        if (s.choice.crashes) {
            const auto kind = message.starts_with("a game task threw") ? "unobserved-task" :
                message.starts_with("unhandled game exception") ? "unhandled" : "exception";
            s.crash(kind, diagnostic.subsystem, message);
            if (message.starts_with("unhandled game exception")) (void)s.save();
        }
    } else if (diagnostic.severity == core::Severity::Error && flag(s.config, "captureErrors")) {
        ++s.session_faults;
        if (s.choice.crashes) s.crash("error", diagnostic.subsystem, message);
    }
    if (!s.choice.crashes) return;
    if (s.tail.size() == 30) s.tail.pop_front();
    s.tail.push_back(clean(message.substr(0, message.find('\n')), 300));
}

void pause(bool paused) {
    const std::lock_guard lock(gate);
    if (!active) return;
    active->paused = paused;
    (void)active->save();
}

std::string command(std::string_view op, std::string_view data) {
    if (op == "answer") return data.size() == 2 && data.find_first_not_of("01") == data.npos && set_consent(data[0] == '1', data[1] == '1') ? "ok" : "";
    if (op == "track") {
        const auto split = data.find('\n');
        return split != data.npos && track(data.substr(0, split), data.substr(split + 1)) ? "ok" : "";
    }
    if (op == "telemetry") {
        const auto split = data.find('\n');
        return split != data.npos && record_telemetry_json(data.substr(0, split), data.substr(split + 1)) ? "ok" : "";
    }
    if (op == "flush") { flush(); return {}; }
    {
        const std::lock_guard lock(gate);
        if (!active || !active->enabled) return {};
        if (op == "sending") return active->requested || active->sending ? "yes" : "";
        if (op == "count") return active->count(data) ? "ok" : "";
        if (op == "settings") return active->settings_saved(data) ? "ok" : "";
        const auto& c = active->choice;
        if (op == "state") return c.configured ? std::string(c.answered ? "1" : "0") + (c.crashes ? "1" : "0") + (c.usage ? "1" : "0") : "";
        if (op == "eventsEn" || op == "eventsDe" || op == "controller") return field(active->config, op);
        if (op == "contact") return field(active->config, "privacyContact");
        if (op == "gameVersion") return active->game_version;
        if (op == "days") return std::to_string(number(active->config, "retentionDays", 90, 3650));
        if (op == "queueAgeSeconds") return c.configured ? std::to_string(active->max_age_ns / second) : "";
    }
    return support_action(op, data);
}

bool probe() {
    const std::lock_guard lock(gate);
    record({core::Severity::Warning, "platform", "file replacement fallback", std::source_location::current()});
    std::int64_t now = 0;
    if (!sim::parse_utc("2026-12-23T12:00:00Z", now)) return false;
    const std::int64_t limit = kPrivacyQueueMaxAgeSeconds * second;
    return fingerprint("error", "failure 1") == fingerprint("error", "failure 2") &&
        !telemetry::valid_endpoint("http://example.invalid/batch") && clean("user=PrivateName", 300) == "[redacted]" &&
        !queue_item_expired("2026-12-16T12:00:00Z", now, limit) && queue_item_expired("2026-12-16T12:00:00Z", now + 1, limit) &&
        queue_item_expired("2026-12-16T11:59:59Z", now, limit) && !queue_item_expired("2026-12-23T12:05:00Z", now, limit) &&
        queue_item_expired("2026-12-23T12:05:01Z", now, limit) && queue_item_expired("invalid", now, limit);
}

[[maybe_unused]] const bool installed = [] {
    player::privacy_hooks() = {&start, &finish, &record, &pause, &command};
    return true;
}();

}  // namespace

std::int64_t queue_max_age_seconds(int retention_days) {
    return std::min(kPrivacyQueueMaxAgeSeconds, static_cast<std::int64_t>(retention_days) * 86400);
}

bool queue_item_expired(std::string_view time_utc, std::int64_t now_ns, std::int64_t max_age_ns) {
    std::int64_t at_ns = 0;
    if (max_age_ns <= 0 || time_utc.size() != 20 || time_utc[10] != 'T' || !sim::parse_utc(time_utc, at_ns)) return true;
    const auto distance = [](std::int64_t later, std::int64_t earlier) { return static_cast<std::uint64_t>(later) - static_cast<std::uint64_t>(earlier); };
    if (at_ns > now_ns) return distance(at_ns, now_ns) > static_cast<std::uint64_t>(max_forward_skew_ns);
    return distance(now_ns, at_ns) > static_cast<std::uint64_t>(max_age_ns);
}

struct PrivacyStore::Impl {
    Service service;
};

PrivacyStore::PrivacyStore(PrivacyStoreOptions options) : impl_(std::make_unique<Impl>()) {
    auto& s = impl_->service;
    s.root = std::move(options.root);
    s.wall_clock = std::move(options.wall_ns);
    s.mono_clock = std::move(options.monotonic_ns);
    s.post_fn = std::move(options.post);
    json::Value parsed;
    json::ParseError error;
    if (!options.config_json.empty() && json::parse(options.config_json, parsed, error))
        s.configure(parsed, options.game_version);
    else
        s.configure(json::Value{}, options.game_version);
}

PrivacyStore::~PrivacyStore() = default;

Consent PrivacyStore::consent() const { return impl_->service.choice; }
std::int64_t PrivacyStore::max_age_seconds() const { return impl_->service.max_age_ns / second; }
std::size_t PrivacyStore::queued_count() const { return impl_->service.items.size(); }

void PrivacyStore::restore() {
    if (impl_->service.choice.configured) impl_->service.restore();
}

bool PrivacyStore::save() { return impl_->service.save(); }
bool PrivacyStore::set_consent(bool crashes, bool usage) { return impl_->service.apply_consent(crashes, usage); }

bool PrivacyStore::track(std::string_view name, std::string_view value) {
    auto& s = impl_->service;
    if (!s.choice.usage || name.empty() || name.size() > 64 ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_.-") != name.npos) return false;
    s.event(name, "value", value);
    return true;
}

void PrivacyStore::record_crash(std::string_view kind, std::string_view type, std::string_view message) {
    impl_->service.crash(kind, type, message);
}

void PrivacyStore::flush() { impl_->service.requested = true; }

bool PrivacyStore::work() {
    bool asked = false;
    return impl_->service.take_turn(asked) == 0 && deliver_once(asked);
}

bool PrivacyStore::deliver_once(bool asked) {
    auto& s = impl_->service;
    PreparedBatch batch;
    if (!s.prepare_batch(batch, asked)) return false;
    int status = 0;
    if (s.post_fn) status = s.post_fn(s.url, field(s.config, "apiKey"), batch.body);
    std::string warning;
    s.complete_batch(batch.ids, status, warning);
    if (!warning.empty()) core::emit(core::Severity::Warning, "report", warning);
    return true;
}

void PrivacyStore::stop() {
    auto& s = impl_->service;
    s.end_session();
    (void)s.save();
}

Consent consent() {
    const std::lock_guard lock(gate);
    return active ? active->choice : Consent{};
}

bool set_consent(bool crashes, bool usage) {
    const std::lock_guard lock(gate);
    return active ? active->apply_consent(crashes, usage) : false;
}

namespace {

void maybe_warn_notice(std::unique_lock<PrivacyGate>& lock) {
    if (!active || active->warned) return;
    if (number(active->config, "privacyVersion", 1, 1000000) == 1 ||
        field(active->config, "eventsEn").empty() || field(active->config, "eventsDe").empty()) {
        active->warned = true;
        lock.unlock();
        core::emit(core::Severity::Warning, "report", "describe custom events in eventsEn and eventsDe and increase privacyVersion");
    }
}

}  // namespace

bool track(std::string_view name, std::string_view value) {
    std::unique_lock lock(gate);
    if (!active || !active->choice.usage || name.empty() || name.size() > 64 ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_.-") != name.npos) return false;
    active->event(name, "value", value);
    maybe_warn_notice(lock);
    return true;
}

bool record_telemetry(const schema::Type& type, const void* data, std::vector<schema::Issue>* issues) {
    if (!type.is_telemetry) {
        if (issues != nullptr) issues->push_back(schema::Issue{std::string(type.name), {}, "type is not a declared telemetry event", true});
        return false;
    }
    std::vector<schema::Issue> local;
    std::vector<schema::Issue>& out_issues = issues != nullptr ? *issues : local;
    json::Value payload;
    if (!schema::telemetry_to_json(type, data, payload, out_issues)) return false;
    std::unique_lock lock(gate);
    if (!active || !active->choice.configured) return false;
    const bool recorded = active->typed_event(type, payload);
    if (recorded && type.name != "SessionTelemetry") maybe_warn_notice(lock);
    return recorded;
}

bool record_telemetry_json(std::string_view event_name, std::string_view payload_json, std::vector<schema::Issue>* issues) {
    std::vector<schema::Issue> local;
    std::vector<schema::Issue>& out_issues = issues != nullptr ? *issues : local;
    if (event_name.empty() || payload_json.empty() || payload_json.size() > 32768) {
        out_issues.push_back(schema::Issue{std::string(event_name), {}, "empty or oversized telemetry payload", true});
        return false;
    }
    const schema::Type* type = schema::find_type(event_name);
    if (type == nullptr || !type->is_telemetry) {
        out_issues.push_back(schema::Issue{std::string(event_name), {}, "undeclared telemetry event", true});
        return false;
    }
    json::Value parsed;
    json::ParseError perr;
    if (!json::parse(payload_json, parsed, perr)) {
        out_issues.push_back(schema::Issue{std::string(event_name), {}, "invalid telemetry JSON: " + perr.message, true});
        return false;
    }
    std::vector<char> scratch(type->size);
    if (type->trivial || type->copy == nullptr) std::memcpy(scratch.data(), type->defaults, type->size);
    else type->copy(scratch.data(), type->defaults);
    const bool valid = schema::telemetry_from_json(*type, parsed, scratch.data(), out_issues);
    json::Value canonical;
    const bool encoded = valid && schema::telemetry_to_json(*type, scratch.data(), canonical, out_issues);
    if (!type->trivial && type->destroy != nullptr) type->destroy(scratch.data());
    if (!encoded) return false;
    std::unique_lock lock(gate);
    if (!active || !active->choice.configured) return false;
    const bool recorded = active->typed_event(*type, canonical);
    if (recorded && type->name != "SessionTelemetry") maybe_warn_notice(lock);
    return recorded;
}

void flush() {
    const std::lock_guard lock(gate);
    if (!active || !active->choice.configured) return;
    active->requested = true;
    active->wake.notify_one();
}

JAGE_TEST_SCENE_PROBE("privacy", "framework", &probe);

}  // namespace jage::framework

namespace {
using SessionTelemetry = jage::framework::SessionTelemetry;
}  // namespace

JAGE_TELEMETRY_EVENT_IMPL(SessionTelemetry, 1) {
    b.category(jage::schema::TelemetryCategory::Usage);
    b.doc("Completed game session duration and exit summary");
    b.inspector("window=Session Telemetry");
    JAGE_FIELD(duration_seconds).min(0).inspector("group=Session").doc("Elapsed session length in whole seconds");
    JAGE_FIELD(clean_exit).doc("True when the session ended without a fatal exit or crash");
    JAGE_FIELD(crash_count).min(0).doc("Crash reports recorded during the session");
}
