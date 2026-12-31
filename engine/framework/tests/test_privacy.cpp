#include "privacy_internal.hpp"
#include "jage/core/json.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/log_file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/player.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace jage;
using namespace jage::framework;
namespace json = jage::core::json;

constexpr std::int64_t kSecond = 1000000000;
constexpr std::int64_t kDay = 86400 * kSecond;

std::string sample_config(int retention_days = 90, int flush_interval = 30) {
    return json::write_line(json::Object{
        {"endpoint", "https://reports.example.invalid/batch"},
        {"apiKey", "public-ingest"},
        {"selfHostedEu", true},
        {"privacyVersion", 1},
        {"retentionDays", retention_days},
        {"captureErrors", true},
        {"flushIntervalSeconds", flush_interval},
        {"controller", "Example Games"},
        {"privacyContact", "privacy@example.invalid"},
    });
}

std::string utc_of(std::int64_t wall_ns) {
    char buf[21]{};
    platform::format_utc(wall_ns, buf);
    return std::string(buf);
}

std::int64_t parse_time(std::string_view text) {
    std::int64_t ns = 0;
    JAGE_CHECK(sim::parse_utc(text, ns));
    return ns;
}

json::Value read_consent(const std::string& dir) {
    std::string text;
    JAGE_CHECK(platform::read_text(platform::join(dir, "consent.json"), text));
    json::Value doc;
    json::ParseError err;
    JAGE_CHECK(json::parse(text, doc, err) && doc.type() == json::Type::Object);
    return doc;
}

void write_consent(const std::string& dir, const json::Value& doc) {
    JAGE_CHECK(platform::write_text(platform::join(dir, "consent.json"), json::write_line(doc)));
}

json::Value make_usage_item(std::string_view id, std::string_view time_utc, std::string_view name) {
    return json::Object{
        {"id", id},
        {"sessionId", "0123456789abcdef0123456789abcdef"},
        {"time", time_utc},
        {"name", name},
        {"properties", json::Array{json::Object{{"key", "value"}, {"value", "v"}}}},
    };
}

json::Value make_crash_item(std::string_view id, std::string_view time_utc, std::string_view message) {
    return json::Object{
        {"id", id},
        {"sessionId", "0123456789abcdef0123456789abcdef"},
        {"time", time_utc},
        {"kind", "error"},
        {"type", "probe"},
        {"message", message},
        {"fingerprint", "0123456789abcdef"},
        {"count", 1},
        {"log", json::Array{}},
        {"stackTrace", ""},
        {"platform", "test"},
        {"operatingSystem", "test"},
        {"systemMemoryMB", 1024},
        {"gameVersion", "1.0"},
        {"frameworkVersion", "1.0"},
    };
}

std::vector<std::string> item_ids(const json::Value& arr) {
    std::vector<std::string> ids;
    if (arr.type() != json::Type::Array) return ids;
    for (const auto& entry : arr.as_array()) {
        if (const auto* f = entry.find("id"); f && f->type() == json::Type::String) ids.push_back(f->as_string());
    }
    return ids;
}

bool contains_id(const std::vector<std::string>& ids, std::string_view id) {
    return std::ranges::find(ids, id) != ids.end();
}

struct Posted {
    std::vector<std::string> event_ids;
    std::vector<std::string> crash_ids;
    std::vector<std::string> event_names;
    std::vector<std::string> crash_messages;
};

Posted decode_post(std::string_view body) {
    json::Value doc;
    json::ParseError err;
    JAGE_CHECK(json::parse(body, doc, err) && doc.type() == json::Type::Object);
    Posted p;
    if (const auto* ev = doc.find("events"); ev && ev->type() == json::Type::Array) {
        p.event_ids = item_ids(*ev);
        for (const auto& e : ev->as_array())
            if (const auto* n = e.find("name"); n && n->type() == json::Type::String) p.event_names.push_back(n->as_string());
    }
    if (const auto* cr = doc.find("crashes"); cr && cr->type() == json::Type::Array) {
        p.crash_ids = item_ids(*cr);
        for (const auto& c : cr->as_array())
            if (const auto* m = c.find("message"); m && m->type() == json::Type::String) p.crash_messages.push_back(m->as_string());
    }
    return p;
}

JAGE_TEST(privacy_queue, boundary_timestamps_and_retention_clamp) {
    test::TempDir dir("jage-privacy-boundary");
    const std::int64_t t0 = parse_time("2026-12-23T12:00:00Z");
    std::int64_t wall = t0;
    std::int64_t mono = 100 * kSecond;
    std::vector<Posted> sent;
    int status = 201;

    const auto make_opts = [&](int retention_days) {
        PrivacyStoreOptions o;
        o.root = dir.path();
        o.config_json = sample_config(retention_days);
        o.game_version = "1.0";
        o.wall_ns = [&] { return wall; };
        o.monotonic_ns = [&] { return mono; };
        o.post = [&](std::string_view, std::string_view, std::string_view body) {
            sent.push_back(decode_post(body));
            return status;
        };
        return o;
    };

    // Bootstrap consent.json with valid policy and crashes + usage enabled.
    {
        PrivacyStore store(make_opts(90));
        JAGE_CHECK(store.max_age_seconds() == kPrivacyQueueMaxAgeSeconds);
        store.restore();
        JAGE_CHECK(store.set_consent(true, true));
        store.stop();
    }

    const std::string id_exact_u = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const std::string id_exact_c = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    const std::string id_past_u  = "cccccccccccccccccccccccccccccccc";
    const std::string id_past_c  = "dddddddddddddddddddddddddddddddd";
    const std::string id_ahead   = "99999999999999999999999999999999";
    const std::string id_future  = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
    const std::string id_bad     = "ffffffffffffffffffffffffffffffff";
    const std::string id_missing = "11111111111111111111111111111111";

    json::Value state = read_consent(dir.path());
    json::Value no_time = make_usage_item(id_missing, utc_of(t0), "missing_time");
    no_time.set("time", 42);
    state.set("items", json::Array{
        make_usage_item(id_exact_u, utc_of(t0 - 7 * kDay), "exact_u"),
        make_crash_item(id_exact_c, utc_of(t0 - 7 * kDay), "exact_c"),
        make_usage_item(id_past_u, utc_of(t0 - 7 * kDay - kSecond), "past_u"),
        make_crash_item(id_past_c, utc_of(t0 - 7 * kDay - kSecond), "past_c"),
        make_usage_item(id_ahead, utc_of(t0 + 300 * kSecond), "ahead_u"),
        make_usage_item(id_future, utc_of(t0 + 301 * kSecond), "future_u"),
        make_crash_item(id_bad, "2026-02-29T00:00:00Z", "bad_c"),
        std::move(no_time),
    });
    write_consent(dir.path(), state);

    // At exact T0, items from T0 - 7d to T0 + 300s survive restore and delivery; 1s outside and malformed drop.
    {
        PrivacyStore store(make_opts(90));
        store.restore();
        const json::Value saved = read_consent(dir.path());
        const auto saved_ids = item_ids(*saved.find("items"));
        JAGE_CHECK(contains_id(saved_ids, id_exact_u) && contains_id(saved_ids, id_exact_c) && contains_id(saved_ids, id_ahead));
        JAGE_CHECK(!contains_id(saved_ids, id_past_u) && !contains_id(saved_ids, id_past_c));
        JAGE_CHECK(!contains_id(saved_ids, id_future) && !contains_id(saved_ids, id_bad) && !contains_id(saved_ids, id_missing));
        JAGE_CHECK(store.deliver_once() && sent.size() == 1);
        JAGE_CHECK(contains_id(sent[0].event_ids, id_exact_u) && contains_id(sent[0].event_ids, id_ahead) && contains_id(sent[0].crash_ids, id_exact_c));
        JAGE_CHECK(!contains_id(sent[0].event_ids, id_past_u) && !contains_id(sent[0].crash_ids, id_past_c));
        JAGE_CHECK(!contains_id(sent[0].event_ids, id_future) && !contains_id(sent[0].crash_ids, id_bad));
        store.stop();
    }

    // 1 ns past the 7-day boundary expires the exact-boundary items before save and delivery.
    sent.clear();
    state = read_consent(dir.path());
    state.set("crashes", true);
    state.set("usage", false);
    state.set("items", json::Array{make_crash_item(id_exact_c, utc_of(t0 - 7 * kDay), "exact_c")});
    write_consent(dir.path(), state);
    wall = t0 + 1;
    {
        PrivacyStore store(make_opts(90));
        store.restore();
        JAGE_CHECK(store.queued_count() == 0);
        JAGE_CHECK(!store.deliver_once() && sent.empty());
        const json::Value saved = read_consent(dir.path());
        JAGE_CHECK(saved.find("items")->as_array().empty());
        store.stop();
    }

    // Shorter retentionDays tightens the queue age bound below 7 days.
    test::TempDir short_dir("jage-privacy-short");
    wall = t0;
    sent.clear();
    {
        PrivacyStoreOptions o;
        o.root = short_dir.path();
        o.config_json = sample_config(2);
        o.wall_ns = [&] { return wall; };
        o.monotonic_ns = [&] { return mono; };
        o.post = [&](std::string_view, std::string_view, std::string_view body) {
            sent.push_back(decode_post(body));
            return 201;
        };
        PrivacyStore store(o);
        JAGE_CHECK(store.max_age_seconds() == 2 * 86400);
        store.restore();
        JAGE_CHECK(store.set_consent(true, false));
        store.stop();
    }
    json::Value short_state = read_consent(short_dir.path());
    short_state.set("items", json::Array{
        make_crash_item(id_exact_c, utc_of(t0 - 2 * kDay), "at_2d"),
        make_crash_item(id_past_c, utc_of(t0 - 2 * kDay - kSecond), "past_2d"),
    });
    write_consent(short_dir.path(), short_state);
    {
        PrivacyStoreOptions o;
        o.root = short_dir.path();
        o.config_json = sample_config(2);
        o.wall_ns = [&] { return wall; };
        o.monotonic_ns = [&] { return mono; };
        o.post = [&](std::string_view, std::string_view, std::string_view body) {
            sent.push_back(decode_post(body));
            return 201;
        };
        PrivacyStore store(o);
        store.restore();
        JAGE_CHECK(store.queued_count() == 1);
        JAGE_CHECK(store.deliver_once() && sent.size() == 1);
        JAGE_CHECK(sent[0].crash_ids == std::vector<std::string>{id_exact_c});
        store.stop();
    }
}

JAGE_TEST(privacy_queue, stale_offline_batch_restored_on_restart_is_dropped) {
    test::TempDir dir("jage-privacy-restart");
    const std::int64_t t0 = parse_time("2026-12-10T08:00:00Z");
    std::int64_t wall = t0;
    std::int64_t mono = 100 * kSecond;
    std::vector<Posted> sent;
    int status = 503;

    const auto make_opts = [&] {
        PrivacyStoreOptions o;
        o.root = dir.path();
        o.config_json = sample_config();
        o.wall_ns = [&] { return wall; };
        o.monotonic_ns = [&] { return mono; };
        o.post = [&](std::string_view, std::string_view, std::string_view body) {
            sent.push_back(decode_post(body));
            return status;
        };
        return o;
    };

    // Session 1: crashes-only offline failure persists a crash report.
    {
        PrivacyStore store(make_opts());
        store.restore();
        JAGE_CHECK(store.set_consent(true, false));
        store.record_crash("error", "probe", "offline_crash");
        JAGE_CHECK(store.deliver_once() && sent.size() == 1);
        store.stop();
    }

    // Restart 8 days later: stale batch is pruned on restore and nothing is posted.
    sent.clear();
    status = 201;
    wall = t0 + 8 * kDay;
    mono += 60 * kSecond;
    {
        PrivacyStore store(make_opts());
        store.restore();
        JAGE_CHECK(store.queued_count() == 0);
        JAGE_CHECK(!store.deliver_once() && sent.empty());
        const json::Value saved = read_consent(dir.path());
        JAGE_CHECK(saved.find("items")->as_array().empty());
        store.stop();
    }

    // Mixed offline batch with both stale and valid newer usage and crash records.
    test::TempDir mixed_dir("jage-privacy-mixed");
    wall = t0 + 8 * kDay;
    sent.clear();
    {
        PrivacyStoreOptions o;
        o.root = mixed_dir.path();
        o.config_json = sample_config();
        o.wall_ns = [&] { return wall; };
        o.monotonic_ns = [&] { return mono; };
        o.post = [&](std::string_view, std::string_view, std::string_view body) {
            sent.push_back(decode_post(body));
            return 201;
        };
        PrivacyStore store(o);
        store.restore();
        JAGE_CHECK(store.set_consent(true, true));
        store.stop();
    }
    const std::string stale_u = "22222222222222222222222222222222";
    const std::string stale_c = "33333333333333333333333333333333";
    const std::string fresh_u = "44444444444444444444444444444444";
    const std::string fresh_c = "55555555555555555555555555555555";
    json::Value mixed = read_consent(mixed_dir.path());
    mixed.set("items", json::Array{
        make_usage_item(stale_u, utc_of(wall - 9 * kDay), "stale_usage"),
        make_crash_item(stale_c, utc_of(wall - 8 * kDay), "stale_crash"),
        make_usage_item(fresh_u, utc_of(wall - 2 * kDay), "fresh_usage"),
        make_crash_item(fresh_c, utc_of(wall - kDay), "fresh_crash"),
    });
    write_consent(mixed_dir.path(), mixed);
    {
        PrivacyStoreOptions o;
        o.root = mixed_dir.path();
        o.config_json = sample_config();
        o.wall_ns = [&] { return wall; };
        o.monotonic_ns = [&] { return mono; };
        o.post = [&](std::string_view, std::string_view, std::string_view body) {
            sent.push_back(decode_post(body));
            return 201;
        };
        PrivacyStore store(o);
        store.restore();
        const auto on_disk = item_ids(*read_consent(mixed_dir.path()).find("items"));
        JAGE_CHECK(!contains_id(on_disk, stale_u) && !contains_id(on_disk, stale_c));
        JAGE_CHECK(contains_id(on_disk, fresh_u) && contains_id(on_disk, fresh_c));
        JAGE_CHECK(store.deliver_once() && sent.size() == 1);
        JAGE_CHECK(contains_id(sent[0].event_ids, fresh_u) && contains_id(sent[0].crash_ids, fresh_c));
        JAGE_CHECK(!contains_id(sent[0].event_ids, stale_u) && !contains_id(sent[0].crash_ids, stale_c));
        store.stop();
    }
}

JAGE_TEST(privacy_queue, save_expires_aged_items_and_crash_dedupe_skips_expired) {
    test::TempDir dir("jage-privacy-save");
    const std::int64_t t0 = parse_time("2026-12-10T00:00:00Z");
    std::int64_t wall = t0;
    std::int64_t mono = 100 * kSecond;
    std::vector<Posted> sent;

    PrivacyStoreOptions o;
    o.root = dir.path();
    o.config_json = sample_config();
    o.wall_ns = [&] { return wall; };
    o.monotonic_ns = [&] { return mono; };
    o.post = [&](std::string_view, std::string_view, std::string_view body) {
        sent.push_back(decode_post(body));
        return 201;
    };

    PrivacyStore store(o);
    store.restore();
    JAGE_CHECK(store.set_consent(true, true));
    JAGE_CHECK(store.track("old_usage", "1"));
    store.record_crash("error", "probe", "old_crash");

    wall = t0 + 6 * kDay;
    mono += 6 * kDay;
    JAGE_CHECK(store.track("new_usage", "2"));
    store.record_crash("error", "probe", "new_crash");

    // Advance past 7 days since T0: old items expire on save, newer items stay.
    wall = t0 + 7 * kDay + kSecond;
    mono += kDay + kSecond;
    JAGE_CHECK(store.save());
    const json::Value saved = read_consent(dir.path());
    const auto& items = saved.find("items")->as_array();
    JAGE_CHECK(items.size() == 2);
    bool has_new_u = false, has_new_c = false;
    for (const auto& entry : items) {
        if (const auto* n = entry.find("name"); n && n->as_string() == "new_usage") has_new_u = true;
        if (const auto* m = entry.find("message"); m && m->as_string() == "new_crash") has_new_c = true;
    }
    JAGE_CHECK(has_new_u && has_new_c);

    // Recording the same crash after its old entry expired creates a fresh count=1 record.
    store.record_crash("error", "probe", "old_crash");
    JAGE_CHECK(store.deliver_once() && sent.size() == 1);
    JAGE_CHECK(std::ranges::find(sent[0].event_names, "old_usage") == sent[0].event_names.end());
    JAGE_CHECK(std::ranges::find(sent[0].event_names, "new_usage") != sent[0].event_names.end());
    JAGE_CHECK(std::ranges::find(sent[0].crash_messages, "old_crash") != sent[0].crash_messages.end());
    JAGE_CHECK(std::ranges::find(sent[0].crash_messages, "new_crash") != sent[0].crash_messages.end());
    store.stop();
}

JAGE_TEST(privacy_queue, expiry_during_retry_drops_stale_and_sends_only_valid_newer) {
    // Part A: all queued items expire while waiting for retry backoff; zero retry POSTs leave.
    {
        test::TempDir dir("jage-privacy-retry-all");
        const std::int64_t t0 = parse_time("2026-12-10T00:00:00Z");
        std::int64_t wall = t0;
        std::int64_t mono = 100 * kSecond;
        std::vector<Posted> sent;
        int status = 503;

        PrivacyStoreOptions o;
        o.root = dir.path();
        o.config_json = sample_config(90, 30);
        o.wall_ns = [&] { return wall; };
        o.monotonic_ns = [&] { return mono; };
        o.post = [&](std::string_view, std::string_view, std::string_view body) {
            sent.push_back(decode_post(body));
            return status;
        };

        PrivacyStore store(o);
        store.restore();
        JAGE_CHECK(store.set_consent(true, false));
        store.record_crash("error", "probe", "expires_in_backoff");

        wall = t0 + 7 * kDay - 10 * kSecond;
        mono += 10 * kSecond;
        JAGE_CHECK(store.deliver_once() && sent.size() == 1);
        JAGE_CHECK(store.queued_count() == 1);

        // Mid-backoff wake after item expires: pruned and saved, no POST.
        wall += 30 * kSecond;
        mono += 30 * kSecond;
        status = 201;
        JAGE_CHECK(!store.deliver_once() && sent.size() == 1);
        JAGE_CHECK(store.queued_count() == 0);
        JAGE_CHECK(read_consent(dir.path()).find("items")->as_array().empty());

        // Past the 60s retry deadline: still nothing posted.
        wall += 60 * kSecond;
        mono += 60 * kSecond;
        JAGE_CHECK(!store.deliver_once() && sent.size() == 1);
        store.stop();
    }

    // Part B: older items expire during retry while valid newer items arrive and are delivered.
    {
        test::TempDir dir("jage-privacy-retry-mixed");
        const std::int64_t t0 = parse_time("2026-12-10T00:00:00Z");
        std::int64_t wall = t0;
        std::int64_t mono = 100 * kSecond;
        std::vector<Posted> sent;
        int status = 429;

        PrivacyStoreOptions o;
        o.root = dir.path();
        o.config_json = sample_config(90, 30);
        o.wall_ns = [&] { return wall; };
        o.monotonic_ns = [&] { return mono; };
        o.post = [&](std::string_view, std::string_view, std::string_view body) {
            sent.push_back(decode_post(body));
            return status;
        };

        PrivacyStore store(o);
        store.restore();
        JAGE_CHECK(store.set_consent(true, true));
        JAGE_CHECK(store.track("stale_retry_usage", "old"));
        store.record_crash("error", "probe", "stale_retry_crash");

        // Record valid newer items a day later so both old and newer records enter attempt 1 together.
        wall = t0 + kDay;
        mono += kDay;
        JAGE_CHECK(store.track("fresh_retry_usage", "new"));
        store.record_crash("error", "probe", "fresh_retry_crash");

        wall = t0 + 7 * kDay - 20 * kSecond;
        mono += 10 * kSecond;
        JAGE_CHECK(store.deliver_once() && sent.size() == 1);
        JAGE_CHECK(std::ranges::find(sent[0].event_names, "stale_retry_usage") != sent[0].event_names.end());
        JAGE_CHECK(std::ranges::find(sent[0].crash_messages, "stale_retry_crash") != sent[0].crash_messages.end());
        JAGE_CHECK(std::ranges::find(sent[0].event_names, "fresh_retry_usage") != sent[0].event_names.end());
        JAGE_CHECK(std::ranges::find(sent[0].crash_messages, "fresh_retry_crash") != sent[0].crash_messages.end());

        // Advance past both the 60s retry backoff and the old batch's 7-day limit with no intermediate append.
        wall += 65 * kSecond;
        mono += 65 * kSecond;
        status = 201;
        JAGE_CHECK(store.deliver_once() && sent.size() == 2);
        JAGE_CHECK(sent[1].event_names == std::vector<std::string>{"fresh_retry_usage"});
        JAGE_CHECK(sent[1].crash_messages == std::vector<std::string>{"fresh_retry_crash"});
        JAGE_CHECK(store.queued_count() == 0);
        store.stop();
    }

    // Part C: item expires while an HTTP retryable request is in flight.
    {
        test::TempDir dir("jage-privacy-retry-inflight");
        const std::int64_t t0 = parse_time("2026-12-10T00:00:00Z");
        std::int64_t wall = t0;
        std::int64_t mono = 100 * kSecond;
        int posts = 0;

        PrivacyStoreOptions o;
        o.root = dir.path();
        o.config_json = sample_config(90, 30);
        o.wall_ns = [&] { return wall; };
        o.monotonic_ns = [&] { return mono; };
        o.post = [&](std::string_view, std::string_view, std::string_view) {
            ++posts;
            wall += 2 * kSecond;
            mono += 2 * kSecond;
            return 503;
        };

        PrivacyStore store(o);
        store.restore();
        JAGE_CHECK(store.set_consent(true, false));
        store.record_crash("error", "probe", "inflight_expire");
        wall = t0 + 7 * kDay - kSecond;
        JAGE_CHECK(store.deliver_once() && posts == 1);
        JAGE_CHECK(store.queued_count() == 0);
        JAGE_CHECK(read_consent(dir.path()).find("items")->as_array().empty());
        store.stop();
    }
}

JAGE_TEST(privacy_queue, append_prunes_expired_before_capacity_eviction) {
    test::TempDir dir("jage-privacy-capacity");
    const std::int64_t t0 = parse_time("2026-12-10T00:00:00Z");
    std::int64_t wall = t0;
    std::int64_t mono = 100 * kSecond;

    PrivacyStoreOptions o;
    o.root = dir.path();
    o.config_json = sample_config();
    o.wall_ns = [&] { return wall; };
    o.monotonic_ns = [&] { return mono; };
    o.post = [](std::string_view, std::string_view, std::string_view) { return 201; };

    PrivacyStore store(o);
    store.restore();
    JAGE_CHECK(store.set_consent(false, true));
    // set_consent added 1 session_start event; add 49 more at T0 (50 total).
    for (int i = 0; i < 49; ++i) JAGE_CHECK(store.track("old_ev", std::to_string(i)));
    JAGE_CHECK(store.queued_count() == 50);

    wall = t0 + 6 * kDay;
    for (int i = 0; i < 50; ++i) JAGE_CHECK(store.track("keep_ev", std::to_string(i)));
    JAGE_CHECK(store.queued_count() == 100);

    // Advance past expiry for the 50 old items: appending 1 new item prunes the 50 expired items without evicting any kept item.
    wall = t0 + 7 * kDay + kSecond;
    JAGE_CHECK(store.track("latest_ev", "51"));
    JAGE_CHECK(store.queued_count() == 51);
    store.stop();
}

JAGE_TEST(privacy_queue, withdrawal_clears_queue_and_survives_retry_and_restart) {
    test::TempDir dir("jage-privacy-withdraw");
    const std::int64_t t0 = parse_time("2026-12-23T00:00:00Z");
    std::int64_t wall = t0;
    std::int64_t mono = 100 * kSecond;
    std::vector<Posted> sent;
    int status = 503;

    const auto make_opts = [&] {
        PrivacyStoreOptions o;
        o.root = dir.path();
        o.config_json = sample_config(90, 30);
        o.wall_ns = [&] { return wall; };
        o.monotonic_ns = [&] { return mono; };
        o.post = [&](std::string_view, std::string_view, std::string_view body) {
            sent.push_back(decode_post(body));
            return status;
        };
        return o;
    };

    {
        PrivacyStore store(make_opts());
        store.restore();
        JAGE_CHECK(store.set_consent(true, true));
        JAGE_CHECK(store.track("u_one", "1"));
        store.record_crash("error", "probe", "c_one");
        JAGE_CHECK(store.deliver_once() && sent.size() == 1);

        // Withdraw crashes only during backoff: crash items vanish, valid usage still delivers on retry.
        JAGE_CHECK(store.set_consent(false, true));
        mono += 65 * kSecond;
        wall += 65 * kSecond;
        status = 201;
        JAGE_CHECK(store.deliver_once() && sent.size() == 2);
        JAGE_CHECK(sent[1].crash_ids.empty());
        JAGE_CHECK(std::ranges::find(sent[1].event_names, "u_one") != sent[1].event_names.end());

        // Queue both again, fail with 503, then withdraw both: nothing left and zero retry posts.
        status = 503;
        JAGE_CHECK(store.set_consent(true, true));
        JAGE_CHECK(store.track("u_two", "2"));
        store.record_crash("error", "probe", "c_two");
        JAGE_CHECK(store.deliver_once() && sent.size() == 3);
        JAGE_CHECK(store.set_consent(false, false));
        JAGE_CHECK(store.queued_count() == 0);
        JAGE_CHECK(read_consent(dir.path()).find("items")->as_array().empty());
        mono += 120 * kSecond;
        wall += 120 * kSecond;
        status = 201;
        JAGE_CHECK(!store.deliver_once() && sent.size() == 3);
        store.stop();
    }

    // Leftover items in a withdrawn consent.json are scrubbed on restore and never sent.
    sent.clear();
    json::Value withdrawn = read_consent(dir.path());
    JAGE_CHECK(!withdrawn.find("crashes")->as_bool() && !withdrawn.find("usage")->as_bool());
    withdrawn.set("items", json::Array{
        make_usage_item("66666666666666666666666666666666", utc_of(wall), "should_not_send"),
        make_crash_item("77777777777777777777777777777777", utc_of(wall), "should_not_send"),
    });
    write_consent(dir.path(), withdrawn);
    {
        PrivacyStore store(make_opts());
        store.restore();
        JAGE_CHECK(store.queued_count() == 0);
        JAGE_CHECK(read_consent(dir.path()).find("items")->as_array().empty());
        JAGE_CHECK(!store.deliver_once() && sent.empty());
        store.stop();
    }
}

// A log whose thread stands before its write until `go`, and what an emitted line does with it.
struct HeldLog {
    platform::LogFile file;
    std::atomic<bool> go{false}, inside{false};
    bool lose_marks = false;
    core::DiagnosticSink before = nullptr;
    void* before_user = nullptr;

    explicit HeldLog(const std::string& path) {
        platform::detail::set_append_pause(&hold, this);
        JAGE_CHECK(file.open(path));
        before = core::diagnostic_sink(&before_user);
        core::replace_diagnostic_sink(&line, this);
    }
    ~HeldLog() {
        core::replace_diagnostic_sink(before, before_user);
        go.store(true);
        file.close();
        platform::detail::set_append_pause(nullptr, nullptr);
    }
    HeldLog(const HeldLog&) = delete;
    HeldLog& operator=(const HeldLog&) = delete;
    static void hold(void* self, std::string_view) {
        auto& log = *static_cast<HeldLog*>(self);
        log.inside.store(true);
        for (int i = 0; i < 2000 && !log.go.load(); ++i) platform::sleep_ns(5'000'000);
    }
    static void line(const core::Diagnostic& d, void* self) {
        auto& log = *static_cast<HeldLog*>(self);
        if (log.lose_marks && d.subsystem == "report") return;
        log.file.add(std::string(d.subsystem) + ": " + std::string(d.message) + "\n");
    }
};

// The log lines in the report of a run that ended without its end; the player agreed while the line before still waited for its write.
std::string reported_log(bool lose_marks, bool older_state) {
    test::TempDir user("jage-privacy-log"), dir("jage-privacy-log-state");
    std::string saved;
    const bool had = platform::get_env("JAGE_USER_DATA_DIR", saved);
    JAGE_CHECK(platform::set_env("JAGE_USER_DATA_DIR", user.path()));
    const std::string path = player::log_path();
    JAGE_CHECK(platform::create_directories(platform::parent_path(path)));
    const auto options = [&] {
        PrivacyStoreOptions o;
        o.root = dir.path();
        o.config_json = sample_config();
        return o;
    };
    {
        HeldLog log(path);
        log.lose_marks = lose_marks;
        core::emit(core::Severity::Info, "probe", "before-choice");
        while (!log.inside.load()) platform::sleep_ns(1'000'000);
        PrivacyStore store(options());
        store.restore();
        JAGE_CHECK(store.set_consent(true, false));
        core::emit(core::Severity::Info, "probe", "after-choice");
    }
    JAGE_CHECK(platform::rename(path, player::previous_log_path()));
    if (older_state) {
        json::Value state = read_consent(dir.path());
        json::Object old;
        for (const auto& [key, value] : state.as_object())
            if (key != "logFrom" && key != "logMark") old.emplace_back(key, value);
        old.emplace_back("logStart", 0);
        write_consent(dir.path(), old);
    }
    PrivacyStore next(options());
    next.restore();
    JAGE_CHECK(next.queued_count() == 1);
    const json::Value state = read_consent(dir.path());
    std::string lines = json::write_line(*state.find("items")->as_array().at(0).find("log"));
    next.stop();
    JAGE_CHECK(had ? platform::set_env("JAGE_USER_DATA_DIR", saved) : platform::unset_env("JAGE_USER_DATA_DIR"));
    return lines;
}

JAGE_TEST(privacy_queue, a_report_holds_no_log_line_from_before_the_choice) {
    const std::string lines = reported_log(false, false);
    JAGE_CHECK(lines.find("after-choice") != lines.npos && lines.find("before-choice") == lines.npos);
}

JAGE_TEST(privacy_queue, a_report_has_no_log_where_nothing_marks_the_choice) {
    JAGE_CHECK(reported_log(true, false) == "[]\n");
    JAGE_CHECK(reported_log(false, true) == "[]\n");
}

}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
