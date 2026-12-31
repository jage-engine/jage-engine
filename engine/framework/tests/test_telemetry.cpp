// Category consent enforcement, scrubbing, session summary, notice warnings and async queue persistence (manual 51).
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "jage/framework/privacy.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/player/fatal.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"

namespace fw = jage::framework;
namespace s = jage::schema;
namespace p = jage::platform;
namespace j = jage::core::json;

enum class QuestOutcome : std::uint8_t { Started = 0, Completed = 1, Abandoned = 2 };
JAGE_ENUM(QuestOutcome, {"Started", 0}, {"Completed", 1}, {"Abandoned", 2});

struct FixedStringTelemetry64 {
    std::uint16_t length = 0;
    std::uint8_t bytes[62]{};
};
JAGE_STRUCT(FixedStringTelemetry64, 1) {
    b.internal();
    JAGE_FIELD(length);
    JAGE_FIELD(bytes);
}

struct QuestUsageEvent {
    std::int32_t quest_id = 1;
    QuestOutcome outcome = QuestOutcome::Started;
    s::StringId label;
    FixedStringTelemetry64 note{};
};
JAGE_TELEMETRY_EVENT(QuestUsageEvent, 2) {
    b.internal();
    b.category(s::TelemetryCategory::Usage);
    b.doc("Quest progression telemetry event");
    JAGE_FIELD(quest_id).range(1, 5000);
    JAGE_FIELD(outcome);
    JAGE_FIELD(label);
    JAGE_FIELD(note);
}

struct RecoveryCrashEvent {
    std::int32_t stage = 0;
    s::StringId note;
};
JAGE_TELEMETRY_EVENT(RecoveryCrashEvent, 1) {
    b.internal();
    b.category(s::TelemetryCategory::Crash);
    b.doc("Crash recovery checkpoint telemetry event");
    JAGE_FIELD(stage).range(0, 100);
    JAGE_FIELD(note);
}

namespace {

struct ScopedEnv {
    struct Saved { std::string key, old_val; bool had = false; };
    std::vector<Saved> saved;
    void set(const std::string& k, const std::string& v) {
        Saved entry{k, {}, false};
        entry.had = p::get_env(k, entry.old_val);
        JAGE_CHECK(p::set_env(k, v));
        saved.push_back(std::move(entry));
    }
    ~ScopedEnv() {
        for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
            if (it->had) (void)p::set_env(it->key, it->old_val);
            else (void)p::unset_env(it->key);
        }
    }
};

struct PrivacyGuard {
    bool active = true;
    explicit PrivacyGuard(std::string_view project) {
        JAGE_CHECK(jage::player::privacy_hooks().start != nullptr);
        jage::player::privacy_hooks().start(project);
    }
    void end() {
        if (!active) return;
        active = false;
        if (jage::player::privacy_hooks().finish != nullptr) jage::player::privacy_hooks().finish();
    }
    ~PrivacyGuard() { end(); }
};

void persist_now() {
    JAGE_CHECK(jage::player::privacy_hooks().pause != nullptr);
    jage::player::privacy_hooks().pause(true);
    jage::player::privacy_hooks().pause(false);
}

j::Value read_consent_state() {
    const std::string path = p::join(p::join(p::persistent_data_path(), "jage-privacy"), "consent.json");
    std::string text;
    if (!p::read_text(path, text)) return j::Value();
    j::Value v;
    j::ParseError err;
    JAGE_CHECK(j::parse(text, v, err));
    return v;
}

const j::Value* find_queued(const j::Value& state, std::string_view event_name) {
    const j::Value* items = state.type() == j::Type::Object ? state.find("items") : nullptr;
    if (items == nullptr || items->type() != j::Type::Array) return nullptr;
    for (const j::Value& it : items->as_array())
        if (const j::Value* nm = it.find("name"); nm != nullptr && nm->type() == j::Type::String && nm->as_string() == event_name) return &it;
    return nullptr;
}

std::size_t count_queued(const j::Value& state, std::string_view event_name) {
    const j::Value* items = state.type() == j::Type::Object ? state.find("items") : nullptr;
    if (items == nullptr || items->type() != j::Type::Array) return 0;
    std::size_t n = 0;
    for (const j::Value& it : items->as_array())
        if (const j::Value* nm = it.find("name"); nm != nullptr && nm->type() == j::Type::String && nm->as_string() == event_name) ++n;
    return n;
}

void setup_temp_env(const std::string& home, ScopedEnv& env) {
    env.set("HOME", home);
    env.set("USERPROFILE", home);
    env.set("XDG_DATA_HOME", p::join(home, "data"));
    env.set("XDG_CACHE_HOME", p::join(home, "cache"));
    env.set("APPDATA", p::join(home, "appdata"));
    env.set("LOCALAPPDATA", p::join(home, "localappdata"));
    env.set("JAGE_USER_CACHE_DIR", p::join(home, "cache"));
    env.set("JAGE_USER_DATA_DIR", p::join(home, "data"));
}

FixedStringTelemetry64 make_fixed(std::string_view text) {
    FixedStringTelemetry64 out{};
    out.length = static_cast<std::uint16_t>(text.size());
    std::memcpy(out.bytes, text.data(), text.size());
    return out;
}

struct DiagCapture {
    jage::core::DiagnosticSink prev_sink = nullptr;
    void* prev_user = nullptr;
    std::vector<std::string> report_warnings;
    static void on_diag(const jage::core::Diagnostic& d, void* user) noexcept {
        auto* self = static_cast<DiagCapture*>(user);
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "report")
            self->report_warnings.emplace_back(d.message);
        if (self->prev_sink != nullptr) self->prev_sink(d, self->prev_user);
    }
    DiagCapture() {
        prev_sink = jage::core::diagnostic_sink(&prev_user);
        jage::core::replace_diagnostic_sink(&on_diag, this);
    }
    ~DiagCapture() { jage::core::replace_diagnostic_sink(prev_sink, prev_user); }
};

}  // namespace

JAGE_TEST(telemetry, category_consent_validation_fixed_string_scrubbing_and_notice_warning) {
    (void)fw::consent();
    const jage::test::TempDir dir_tmp("fw-telemetry-consent", false);
    const std::string& dir = dir_tmp.path();
    const std::string home = p::join(dir, "home");
    const std::string project = p::join(dir, "project");
    JAGE_CHECK(p::create_directories(home) && p::create_directories(project));

    ScopedEnv env;
    setup_temp_env(home, env);

    // Deliberately omit eventsEn/eventsDe so the first custom typed event triggers the notice-coverage warning.
    JAGE_CHECK(p::write_text(p::join(project, "project.json"), R"({
        "format": "jage-project",
        "version": 1,
        "name": "TelemetryTest",
        "documents": [],
        "settings": {
            "framework": true,
            "telemetry": {
                "endpoint": "http://127.0.0.1:1/batch",
                "selfHostedEu": true,
                "apiKey": "public-ingest",
                "controller": "Example Games",
                "privacyContact": "privacy@example.invalid",
                "privacyVersion": 2,
                "flushIntervalSeconds": 3600
            }
        }
    })"));

    DiagCapture diags;
    PrivacyGuard guard(project);
    const fw::Consent initial = fw::consent();
    JAGE_CHECK(initial.configured && !initial.answered && !initial.crashes && !initial.usage);

    QuestUsageEvent usage_ev{42, QuestOutcome::Completed, s::intern("user=PrivateName"), make_fixed("contact alice@example.com")};
    RecoveryCrashEvent crash_ev{7, s::intern("stage_checkpoint")};
    std::vector<s::Issue> issues;

    // 1) Unanswered consent refuses both Usage and Crash categories.
    JAGE_CHECK(!fw::record_telemetry(usage_ev, &issues) && issues.empty());
    JAGE_CHECK(!fw::record_telemetry(crash_ev, &issues) && issues.empty());
    JAGE_CHECK(diags.report_warnings.empty());

    // 2) Usage-only consent queues Usage event without synchronous disk write on the caller thread, warns once on missing notice coverage, and scrubs FixedString PII.
    JAGE_CHECK(fw::set_consent(false, true));
    JAGE_CHECK(fw::record_telemetry(usage_ev, &issues) && issues.empty());
    JAGE_CHECK(!fw::record_telemetry(crash_ev, &issues) && issues.empty());
    JAGE_CHECK(diags.report_warnings.size() == 1 && diags.report_warnings[0].find("eventsEn") != std::string::npos);
    // Queue stays in memory until pause/periodic save/finish: no blocking save() on caller thread.
    JAGE_CHECK(count_queued(read_consent_state(), "QuestUsageEvent") == 0);

    persist_now();
    {
        const j::Value st = read_consent_state();
        JAGE_CHECK(count_queued(st, "QuestUsageEvent") == 1 && count_queued(st, "RecoveryCrashEvent") == 0);
        const j::Value* entry = find_queued(st, "QuestUsageEvent");
        JAGE_CHECK(entry != nullptr && entry->find("properties") == nullptr && entry->find("data") != nullptr);
        const j::Value* note = entry->find("data")->find("note");
        JAGE_CHECK(note != nullptr && note->type() == j::Type::String);
        JAGE_CHECK(note->as_string().find("alice@example.com") == std::string::npos);
        JAGE_CHECK(note->as_string().find("[redacted]") != std::string::npos);
        const std::string dumped = j::write(st);
        JAGE_CHECK(dumped.find("PrivateName") == std::string::npos && dumped.find("alice@example.com") == std::string::npos);
        JAGE_CHECK(dumped.find("\"version\":2") != std::string::npos || dumped.find("\"version\": 2") != std::string::npos);
    }

    // 3) Invalid field value and undeclared field JSON are rejected even when consent is granted.
    QuestUsageEvent invalid_ev{99999, QuestOutcome::Started, s::intern("ok"), make_fixed("ok")};
    issues.clear();
    JAGE_CHECK(!fw::record_telemetry(invalid_ev, &issues) && !issues.empty());
    issues.clear();
    JAGE_CHECK(!fw::record_telemetry_json("QuestUsageEvent", R"({"$v":2,"quest_id":5,"outcome":"Started","undeclared":1})", &issues));
    JAGE_CHECK(!issues.empty() && issues[0].field == "undeclared");
    persist_now();
    JAGE_CHECK(count_queued(read_consent_state(), "QuestUsageEvent") == 1);

    // 4) Switching to Crash-only consent purges queued Usage events, allows Crash event, refuses Usage event.
    JAGE_CHECK(fw::set_consent(true, false));
    JAGE_CHECK(count_queued(read_consent_state(), "QuestUsageEvent") == 0);
    issues.clear();
    JAGE_CHECK(!fw::record_telemetry(usage_ev, &issues));
    issues.clear();
    JAGE_CHECK(fw::record_telemetry(crash_ev, &issues) && issues.empty());
    persist_now();
    JAGE_CHECK(count_queued(read_consent_state(), "RecoveryCrashEvent") == 1);

    // 5) Withdrawing both categories purges everything and refuses both categories.
    JAGE_CHECK(fw::set_consent(false, false));
    JAGE_CHECK(count_queued(read_consent_state(), "RecoveryCrashEvent") == 0);
    JAGE_CHECK(!fw::record_telemetry(crash_ev, &issues));
    JAGE_CHECK(!fw::record_telemetry(usage_ev, &issues));
}

JAGE_TEST(telemetry, session_telemetry_recorded_on_clean_exit_with_usage_consent) {
    (void)fw::consent();
    const jage::test::TempDir dir_tmp("fw-telemetry-session", false);
    const std::string& dir = dir_tmp.path();
    const std::string home = p::join(dir, "home");
    const std::string project = p::join(dir, "project");
    JAGE_CHECK(p::create_directories(home) && p::create_directories(project));

    ScopedEnv env;
    setup_temp_env(home, env);

    JAGE_CHECK(p::write_text(p::join(project, "project.json"), R"({
        "format": "jage-project",
        "version": 1,
        "name": "SessionTelemetryTest",
        "documents": [],
        "settings": {
            "framework": true,
            "telemetry": {
                "endpoint": "http://127.0.0.1:1/batch",
                "selfHostedEu": true,
                "apiKey": "public-ingest",
                "controller": "Example Games",
                "privacyContact": "privacy@example.invalid",
                "privacyVersion": 2,
                "eventsEn": "Session summaries",
                "eventsDe": "Sitzungszusammenfassungen",
                "flushIntervalSeconds": 3600
            }
        }
    })"));

    // Usage consent enabled: finish() records SessionTelemetry without notice warning.
    {
        DiagCapture diags;
        PrivacyGuard guard(project);
        JAGE_CHECK(fw::set_consent(false, true));
        guard.end();
        JAGE_CHECK(diags.report_warnings.empty());
    }
    {
        const j::Value st = read_consent_state();
        const j::Value* entry = find_queued(st, "SessionTelemetry");
        JAGE_CHECK(entry != nullptr && entry->find("properties") == nullptr);
        JAGE_CHECK(entry->find("version") != nullptr && entry->find("version")->as_int() == 1);
        JAGE_CHECK(entry->find("category") != nullptr && entry->find("category")->as_string() == "usage");
        const j::Value* data = entry->find("data");
        JAGE_CHECK(data != nullptr && data->type() == j::Type::Object);
        JAGE_CHECK(data->find("$v") != nullptr && data->find("$v")->as_int() == 1);
        JAGE_CHECK(data->find("clean_exit") != nullptr && data->find("clean_exit")->as_bool());
        JAGE_CHECK(data->find("crash_count") != nullptr && data->find("crash_count")->as_int() == 0);
        JAGE_CHECK(data->find("duration_seconds") != nullptr && data->find("duration_seconds")->as_int() >= 0);
    }

    // Usage consent withdrawn (crash-only): finish() does not record SessionTelemetry.
    {
        PrivacyGuard guard(project);
        JAGE_CHECK(fw::set_consent(true, false));
        guard.end();
    }
    JAGE_CHECK(count_queued(read_consent_state(), "SessionTelemetry") == 0);
}

enum class LongTelemetryOutcome : std::uint8_t {
    Started = 0,
    CompletedWithMaximumBonusRank = 200,
};
JAGE_ENUM(LongTelemetryOutcome, {"Started", 0}, {"CompletedWithMaximumBonusRank", 200});

struct TelemetryTestAssetTag { static constexpr std::string_view name = "TelemetryTestAsset"; };

struct LiveIdsTelemetry {
    s::EntityRef actor{};
    s::AssetRef<TelemetryTestAssetTag> asset{};
    LongTelemetryOutcome outcome = LongTelemetryOutcome::Started;
    FixedStringTelemetry64 note{};
};
JAGE_SCHEMA_TRAITS_NAMED(LiveIdsTelemetry, "LiveIdsTelemetry");
JAGE_TELEMETRY_EVENT_IMPL(LiveIdsTelemetry, 1) {
    b.internal();
    b.category(s::TelemetryCategory::Usage);
    b.doc("Verifies live Entity, Asset and long Enum values survive scrubbing while text is scrubbed");
    JAGE_FIELD(actor);
    JAGE_FIELD(asset);
    JAGE_FIELD(outcome);
    JAGE_FIELD(note);
}

JAGE_TEST(telemetry, live_ids_unscrubbed_and_session_fault_isolation) {
    (void)fw::consent();
    const jage::test::TempDir dir_tmp("fw-telemetry-r3", false);
    const std::string& dir = dir_tmp.path();
    const std::string home = p::join(dir, "home");
    const std::string project = p::join(dir, "project");
    JAGE_CHECK(p::create_directories(home) && p::create_directories(project));

    ScopedEnv env;
    setup_temp_env(home, env);

    JAGE_CHECK(p::write_text(
        p::join(project, "project.json"),
        R"({"format":"jage-project","version":1,"name":"TelR3","documents":[],"settings":{"framework":true,"telemetry":{"selfHostedEu":true,"endpoint":"http://127.0.0.1:1/batch","apiKey":"test-key","privacyVersion":1,"captureErrors":true,"controller":"Example Games","privacyContact":"privacy@example.invalid","eventsEn":"Usage","eventsDe":"Nutzung","flushIntervalSeconds":3600}}})"));

    auto find_last_ev = [](const j::Value& st, std::string_view name) -> const j::Value* {
        const j::Value* items = st.type() == j::Type::Object ? st.find("items") : nullptr;
        if (items == nullptr || items->type() != j::Type::Array) return nullptr;
        const j::Value* last = nullptr;
        for (const j::Value& e : items->as_array()) {
            const j::Value* n = e.find("name");
            if (n != nullptr && n->type() == j::Type::String && n->as_string() == name) last = &e;
        }
        return last;
    };

    // Live 10-digit Entity id, large Asset id, and 29-char byte>=128 Enum name survive unscrubbed while text is scrubbed.
    // Usage-only consent still counts current-session faults in SessionTelemetry without queueing crash reports.
    {
        PrivacyGuard guard(project);
        JAGE_CHECK(fw::set_consent(false, true));
        LiveIdsTelemetry ev{};
        ev.actor = {(1ULL << 32) | 42ULL};
        ev.asset = {9876543210123ULL};
        ev.outcome = LongTelemetryOutcome::CompletedWithMaximumBonusRank;
        ev.note = make_fixed("email alice@example.com");
        JAGE_CHECK(fw::record_telemetry(ev));
        jage::player::privacy_hooks().record({jage::core::Severity::Error, "test", "simulated error", std::source_location::current()});
        guard.end();
    }
    {
        const j::Value st = read_consent_state();
        const j::Value* live = find_last_ev(st, "LiveIdsTelemetry");
        JAGE_CHECK(live != nullptr);
        if (live != nullptr && live->find("data") != nullptr) {
            const j::Value& d = *live->find("data");
            JAGE_CHECK(d.find("actor") != nullptr && d.find("actor")->as_string() == std::to_string((1ULL << 32) | 42ULL));
            JAGE_CHECK(d.find("asset") != nullptr && d.find("asset")->as_string() == "9876543210123");
            JAGE_CHECK(d.find("outcome") != nullptr && d.find("outcome")->as_string() == "CompletedWithMaximumBonusRank");
            JAGE_CHECK(d.find("note") != nullptr && d.find("note")->as_string().find("[redacted]") != std::string::npos);
        }
        const j::Value* sess = find_last_ev(st, "SessionTelemetry");
        JAGE_CHECK(sess != nullptr);
        if (sess != nullptr && sess->find("data") != nullptr) {
            const j::Value& d = *sess->find("data");
            JAGE_CHECK(d.find("clean_exit") != nullptr && !d.find("clean_exit")->as_bool());
            JAGE_CHECK(d.find("crash_count") != nullptr && d.find("crash_count")->as_int() == 1);
        }
    }

    // Prior-session unclean exit does NOT pollute this clean session's SessionTelemetry.
    {
        PrivacyGuard guard(project);
        JAGE_CHECK(fw::set_consent(true, true));
        guard.end();
        const std::string path = p::join(p::join(p::persistent_data_path(), "jage-privacy"), "consent.json");
        const j::Value st = read_consent_state();
        j::Object obj;
        bool has_running = false, has_items = false;
        if (st.type() == j::Type::Object) {
            for (const auto& [k, v] : st.as_object()) {
                if (k == "running") { obj.emplace_back(k, j::Value(true)); has_running = true; }
                else if (k == "items") { obj.emplace_back(k, j::Value(j::Array{})); has_items = true; }
                else obj.emplace_back(k, v);
            }
        }
        if (!has_running) obj.emplace_back("running", j::Value(true));
        if (!has_items) obj.emplace_back("items", j::Value(j::Array{}));
        JAGE_CHECK(p::write_text(path, j::write(j::Value(std::move(obj)))));

        PrivacyGuard guard2(project);
        guard2.end();
    }
    {
        const j::Value st = read_consent_state();
        const j::Value* items = st.type() == j::Type::Object ? st.find("items") : nullptr;
        bool saw_unclean = false;
        if (items != nullptr && items->type() == j::Type::Array) {
            for (const j::Value& e : items->as_array())
                if (const j::Value* k = e.find("kind"); k != nullptr && k->type() == j::Type::String && k->as_string() == "unclean-exit") saw_unclean = true;
        }
        JAGE_CHECK(saw_unclean);
        const j::Value* sess = find_last_ev(st, "SessionTelemetry");
        JAGE_CHECK(sess != nullptr);
        if (sess != nullptr && sess->find("data") != nullptr) {
            const j::Value& d = *sess->find("data");
            JAGE_CHECK(d.find("clean_exit") != nullptr && d.find("clean_exit")->as_bool());
            JAGE_CHECK(d.find("crash_count") != nullptr && d.find("crash_count")->as_int() == 0);
        }
    }
}

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
