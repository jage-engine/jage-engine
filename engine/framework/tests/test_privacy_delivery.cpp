#include "privacy_internal.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace jage;
using namespace jage::framework;
namespace json = jage::core::json;

constexpr std::int64_t kSecond = 1000000000;

std::int64_t at(std::string_view text) {
    std::int64_t ns = 0;
    JAGE_CHECK(sim::parse_utc(text, ns));
    return ns;
}

std::vector<std::string> ids_of(const json::Value& holder, std::string_view key) {
    std::vector<std::string> ids;
    if (const auto* list = holder.find(key); list && list->type() == json::Type::Array)
        for (const auto& entry : list->as_array()) ids.push_back(entry.find("id")->as_string());
    return ids;
}

JAGE_TEST(privacy_delivery, utc_parsing_and_retention_expiry_boundaries) {
    const std::int64_t week = queue_max_age_seconds(7) * kSecond;
    JAGE_CHECK(!queue_item_expired("1970-01-01T00:00:00Z", 0, week));

    // Seven days from the leap day end on 7 March, to the nanosecond.
    JAGE_CHECK(!queue_item_expired("2024-02-29T23:59:59Z", at("2024-03-07T23:59:59Z"), week));
    JAGE_CHECK(queue_item_expired("2024-02-29T23:59:59Z", at("2024-03-07T23:59:59Z") + 1, week));

    // Round trip against platform::format_utc.
    const std::int64_t now = at("2026-12-24T12:00:00Z");
    char text[21]{};
    platform::format_utc(now, text);
    JAGE_CHECK(!queue_item_expired(text, now + kSecond, kSecond));
    JAGE_CHECK(queue_item_expired(text, now + kSecond + 1, kSecond));

    // Malformed times and dates that no calendar has are expired whatever the bound.
    for (const std::string_view bad : {"2026-02-29T00:00:00Z", "2026-13-01T00:00:00Z", "2026-11-31T00:00:00Z", "2026-12-24T24:00:00Z",
                                       "2026-12-24 12:00:00Z", "2026-12-24T12:00:00.5Z", "2026-12-24T12:00:00", "not-a-timestamp", ""})
        JAGE_CHECK(queue_item_expired(bad, now, week));

    // Seven days inclusive stay, one second more is over; a longer retentionDays does not lengthen the bound.
    JAGE_CHECK(!queue_item_expired("2026-12-24T12:00:00Z", now, week));
    JAGE_CHECK(!queue_item_expired("2026-12-17T12:00:00Z", now, week));
    JAGE_CHECK(queue_item_expired("2026-12-17T11:59:59Z", now, week));
    JAGE_CHECK(queue_max_age_seconds(90) == kPrivacyQueueMaxAgeSeconds && queue_max_age_seconds(2) == 2 * 86400);
    JAGE_CHECK(queue_item_expired("2026-12-24T12:00:00Z", now, queue_max_age_seconds(0)));
}

JAGE_TEST(privacy_delivery, a_flush_repeats_a_lost_batch_and_waits_after_a_refusal) {
    test::TempDir dir("jage-privacy-delivery");
    const std::int64_t wall = at("2026-12-24T12:00:00Z");
    std::int64_t mono = 100 * kSecond;
    int status = 0;
    std::vector<std::vector<std::string>> sent;

    PrivacyStoreOptions o;
    o.root = dir.path();
    o.config_json = R"({"endpoint":"https://reports.example.invalid/batch","apiKey":"public-ingest","selfHostedEu":true,)"
                    R"("controller":"Example Games","privacyContact":"privacy@example.invalid","flushIntervalSeconds":30})";
    o.wall_ns = [&] { return wall; };
    o.monotonic_ns = [&] { return mono; };
    o.post = [&](std::string_view, std::string_view, std::string_view body) {
        json::Value doc;
        json::ParseError error;
        JAGE_CHECK(json::parse(body, doc, error));
        sent.push_back(ids_of(doc, "events"));
        return status;
    };
    const auto stored = [&] {
        std::string text;
        json::Value doc;
        json::ParseError error;
        JAGE_CHECK(platform::read_text(platform::join(dir.path(), "consent.json"), text) && json::parse(text, doc, error));
        return ids_of(doc, "items");
    };

    PrivacyStore store(o);
    store.restore();
    JAGE_CHECK(store.set_consent(false, true));
    for (int i = 0; i < 25; ++i) JAGE_CHECK(store.track("batch.item", std::to_string(i)));
    JAGE_CHECK(store.save() && stored().size() == 26);

    // A lost acknowledgement: the worker's own turn waits, a flush sends the same items again, one in every frame only after five seconds.
    JAGE_CHECK(store.deliver_once() && sent.size() == 1 && sent[0].size() == 20);
    for (std::size_t lost = 1; lost <= 3; ++lost) {
        for (int frame = 0; frame < 50; ++frame, mono += kSecond / 10) JAGE_CHECK(!store.deliver_once(true) && sent.size() == lost);
        JAGE_CHECK(!store.deliver_once() && sent.size() == lost);
        JAGE_CHECK(store.deliver_once(true) && sent.size() == lost + 1 && sent[lost] == sent[0]);
    }

    // A server that refuses is left alone until the wait is over, flush or not.
    for (const int refusal : {429, 503}) {
        status = refusal;
        mono += 3600 * kSecond;
        const std::size_t before = sent.size();
        JAGE_CHECK(store.deliver_once(true) && sent.size() == before + 1);
        for (int frame = 0; frame < 5; ++frame) JAGE_CHECK(!store.deliver_once(true) && sent.size() == before + 1);
    }

    // Each accepted batch leaves the file before the next one is sent.
    status = 201;
    mono += 3600 * kSecond;
    JAGE_CHECK(store.deliver_once() && sent.back() == sent[0]);
    const auto rest = stored();
    JAGE_CHECK(rest.size() == 6 && std::ranges::none_of(rest, [&](const auto& id) { return std::ranges::find(sent[0], id) != sent[0].end(); }));
    JAGE_CHECK(store.deliver_once() && sent.back() == rest && stored().empty());
    JAGE_CHECK(!store.deliver_once(true));
}

// Bug: with a short flushIntervalSeconds the worker's own turn took the flush inside its five seconds, so it was refused and forgotten.
JAGE_TEST(privacy_delivery, a_flush_is_kept_until_it_can_be_sent) {
    test::TempDir dir("jage-privacy-flush-kept");
    std::int64_t mono = 100 * kSecond;
    int posts = 0;
    PrivacyStoreOptions o;
    o.root = dir.path();
    o.config_json = R"({"endpoint":"https://reports.example.invalid/batch","apiKey":"public-ingest","selfHostedEu":true,)"
                    R"("controller":"Example Games","privacyContact":"privacy@example.invalid","flushIntervalSeconds":3})";
    o.wall_ns = [] { return at("2026-12-24T12:00:00Z"); };
    o.monotonic_ns = [&] { return mono; };
    o.post = [&](std::string_view, std::string_view, std::string_view) { ++posts; return 0; };
    PrivacyStore store(o);
    store.restore();
    JAGE_CHECK(store.set_consent(false, true));
    // the second loss puts the worker's own next request twelve seconds away
    JAGE_CHECK(store.work() && posts == 1);
    mono += 6 * kSecond;
    JAGE_CHECK(store.work() && posts == 2);
    store.flush();
    for (int step = 0; step < 50; ++step, mono += kSecond / 10) JAGE_CHECK(!store.work() && posts == 2);
    JAGE_CHECK(store.work() && posts == 3);
    JAGE_CHECK(!store.work() && posts == 3);
}

}  // namespace
