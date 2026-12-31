#include "jage/framework/achievements.hpp"
#include "jage/persist/kv.hpp"
#include "jage/test/test.hpp"

#include <algorithm>
#include <limits>

namespace {
using namespace jage::framework;
using namespace jage;
using enum RequestKind;
using enum Outcome;

constexpr auto data = R"({"stats":[
    {"id":"fish","type":"int","min":0,"max":20,"incrementOnly":true,"maxChange":4,"steam":"FISH"},
    {"id":"speed","type":"float","min":-2,"max":2}],
    "achievements":[{"id":"cast","hidden":true,"steam":"CAST"},
    {"id":"catch","target":10,"stat":"fish","notifySteps":5},
    {"id":"ports","target":3,"googlePlay":"gp","gameCenter":"gc","notifySteps":3}]})";

Catalog catalog() {
    Catalog c;
    std::string error;
    JAGE_CHECK(read_catalog(data, c, error));
    return c;
}

JAGE_TEST(achievements, catalog_rejects_bad_rules_and_ambiguous_platform_names) {
    auto c = catalog();
    for (auto bad : {R"({"stats":[{"id":"x","type":"int","max":2147483648}]})",
                     R"({"stats":[{"id":"x","type":"int","maxChange":-1}]})",
                     R"({"stats":[{"id":"x","type":"int","min":1}]})",
                     R"({"achievements":[{"id":"x","stat":"bad","target":1}]})",
                     R"({"stats":[{"id":"f","type":"float"}],"achievements":[{"id":"x","target":3,"stat":"f"}]})",
                     R"({"achievements":[{"id":"x","steam":"y"},{"id":"y"}]})",
                     R"({"achievements":[{"id":"x"},{"id":"x"}]})",
                     R"({"achievements":[{"id":"x","target":-1}]})"}) {
        std::string error;
        JAGE_CHECK(!read_catalog(bad, c, error) && !error.empty() && c.size() == 5);
    }
}

JAGE_TEST(achievements, local_rules_events_toast_and_overlay) {
    Achievements a(catalog(), Backend::Local);
    JAGE_CHECK(a.bind("alice"));
    int unlocked = 0, progress = 0, stats = 0;
    a.listen = [&](Event event, const std::string&) {
        unlocked += event == Event::Unlocked;
        progress += event == Event::ProgressChanged;
        stats += event == Event::StatChanged;
    };
    JAGE_CHECK(!a.unlock("missing") && !a.add("fish", -1) && !a.add("fish", 5));
    JAGE_CHECK(!a.set("fish", 1.0f) && !a.set("speed", 1) && !a.set("speed", std::numeric_limits<float>::infinity()));
    JAGE_CHECK(a.set("speed", 3.5f) && a.get("speed").value == 2);
    JAGE_CHECK(a.add("fish", 4) && !a.set("fish", 3) && a.get("catch").value == 4);
    JAGE_CHECK(!a.report("catch", 9) && !a.report("cast", 1) && !a.advance("ports", -1));
    JAGE_CHECK(a.add("fish", 4) && a.add("fish", 2) && a.get("catch").unlocked > 0);
    JAGE_CHECK(a.report("ports", 1) && !a.report("ports", 0) && a.advance("ports", 99));
    JAGE_CHECK(!a.unlock("ports") && a.get("ports").value == 3 && a.pending() == 0);
    JAGE_CHECK(unlocked == 2 && progress == 5 && stats == 4);
    const auto report = a.debug();
    for (auto text : {"local", "alice", "Synced", "[x] catch", "10/10", "fish", "hidden", "speed"})
        JAGE_CHECK(report.find(text) != report.npos);
    JAGE_CHECK(a.toast() == "catch");
    a.update(3.1);
    JAGE_CHECK(a.toast() == "ports");
    a.update(3.1);
    JAGE_CHECK(a.toast().empty());
}

JAGE_TEST(achievements, a_switched_off_box_queues_nothing_and_shows_only_later_unlocks) {
    Achievements a(catalog(), Backend::Local);
    JAGE_CHECK(a.bind("alice") && a.shows_unlocked());
    int unlocked = 0;
    a.listen = [&](Event event, const std::string&) { unlocked += event == Event::Unlocked; };
    JAGE_CHECK(a.unlock("cast") && a.toast() == "cast");
    a.show_unlocked(false);
    JAGE_CHECK(a.toast().empty() && a.unlock("catch") && a.toast().empty() && unlocked == 2);
    a.show_unlocked(true);
    JAGE_CHECK(a.toast().empty() && a.unlock("ports") && a.toast() == "ports");
}

JAGE_TEST(achievements, durable_unbound_changes_atomic_handoff_and_sign_out) {
    test::TempDir dir("jage-achievements");
    std::string error;
    std::int64_t first = 0;
    {
        persist::KvStore store;
        JAGE_CHECK(store.open(dir.path(), error));
        Achievements a(catalog(), Backend::Local, &store);
        for (int i = 0; i < 300; ++i) {
            JAGE_CHECK(a.set("speed", i % 2 ? 1.0f : -1.0f));
            a.update(0.1);
        }
        JAGE_CHECK(store.stats().commits <= 1 && a.pending() == 1);
        JAGE_CHECK(a.unlock("cast"));
        first = a.get("cast").unlocked;
        a.update(0);
        JAGE_CHECK(store.contains("unbound"));
    }
    persist::KvStore store;
    JAGE_CHECK(store.open(dir.path(), error));
    Achievements b(catalog(), Backend::Local, &store);
    JAGE_CHECK(b.bind("alice") && b.get("cast").unlocked == first && first > 0);
    JAGE_CHECK(!store.contains("unbound") && store.contains("user.alice"));
    JAGE_CHECK(b.bind("") && b.get("cast").unlocked == 0 && b.sync_state() == SyncState::NoUser);
    JAGE_CHECK(b.add("fish", 2) && b.bind("bob") && b.get("fish").value == 2 && b.get("speed").value == 0);
    JAGE_CHECK(b.bind("alice") && b.get("fish").value == 0 && b.get("speed").value == 1);
}

Snapshot steam(double fish = 0) {
    return {{"FISH", {fish}}, {"speed", {}}, {"ports", {}}, {"CAST", {}}, {"catch", {}}};
}

JAGE_TEST(achievement_sync, steam_absolute_steps_urgency_and_correction) {
    Achievements a(catalog(), Backend::Steam);
    JAGE_CHECK(a.bind("765"));
    auto q = a.next();
    JAGE_CHECK(q.kind == Load && a.finish(q.token, Accepted, steam(1)));
    JAGE_CHECK(a.add("fish", 4) && a.add("fish", 4));
    q = a.next();
    JAGE_CHECK(q.kind == SetInt && q.id == "FISH" && q.value == 5 && a.finish(q.token, Accepted));
    JAGE_CHECK(a.next().kind == None);
    a.update(60);
    q = a.next();
    JAGE_CHECK(q.kind == Store && a.finish(q.token, Accepted));
    q = a.next();
    JAGE_CHECK(q.kind == SetInt && q.value == 9 && a.finish(q.token, Accepted));
    q = a.next();
    JAGE_CHECK(q.kind == Indicate && q.value == 9 && q.target == 10 && a.finish(q.token, Accepted));
    JAGE_CHECK(a.next().kind == None && a.unlock("cast"));
    q = a.next();
    JAGE_CHECK(q.kind == Unlock && q.id == "CAST" && a.finish(q.token, Accepted));
    q = a.next();
    JAGE_CHECK(q.kind == Store && a.finish(q.token, Corrected));
    q = a.next();
    JAGE_CHECK(q.kind == Load && a.finish(q.token, Accepted, steam(6)));
    q = a.next();
    JAGE_CHECK(q.kind == SetInt && q.value == 9 && a.finish(q.token, Accepted));
    a.store();
    q = a.next();
    JAGE_CHECK(q.kind == Store && a.finish(q.token, Corrected));
    q = a.next();
    JAGE_CHECK(q.kind == Load && a.finish(q.token, Accepted, steam(7)));
    JAGE_CHECK(a.get("fish").value == 7 && a.next().kind == None);
}

JAGE_TEST(achievement_sync, steam_timeout_retry_and_remote_merge) {
    Achievements a(catalog(), Backend::Steam);
    JAGE_CHECK(a.add("fish", 2) && a.bind("123"));
    auto q = a.next();
    JAGE_CHECK(q.kind == Load && a.finish(q.token, Retry));
    a.update(4);
    JAGE_CHECK(a.sync_state() == SyncState::Offline && a.next().kind == None);
    a.update(1);
    q = a.next();
    JAGE_CHECK(q.kind == Load && a.finish(q.token, Accepted, steam(2)) && a.get("fish").value == 4);
    q = a.next();
    JAGE_CHECK(q.kind == SetInt && q.value == 4 && a.finish(q.token, Accepted));
    q = a.next();
    JAGE_CHECK(q.kind == Indicate && a.finish(q.token, Accepted));
    a.store();
    q = a.next();
    JAGE_CHECK(q.kind == Store);
    a.update(30);
    JAGE_CHECK(!a.finish(q.token, Accepted) && a.next().kind == None);
    a.update(5);
    q = a.next();
    JAGE_CHECK(q.kind == Store && a.finish(q.token, Accepted));
    JAGE_CHECK(a.sync_state() == SyncState::Synced);
}

JAGE_TEST(achievement_sync, play_games_offline_restart_inflight_and_unknown_ids) {
    test::TempDir dir("jage-play");
    std::string error;
    persist::KvStore store;
    JAGE_CHECK(store.open(dir.path(), error));
    Snapshot gp{{"gp", {}}, {"catch", {}}};
    {
        Achievements a(catalog(), Backend::GooglePlay, &store);
        JAGE_CHECK(a.bind("a") && a.finish(a.next().token, Accepted, gp));
        JAGE_CHECK(a.unlock("cast") && a.get("cast").local_only && a.pending() == 0);
        JAGE_CHECK(a.advance("ports", 1));
        auto q = a.next();
        JAGE_CHECK(q.kind == Steps && q.id == "gp" && q.value == 1);
        JAGE_CHECK(a.advance("ports", 1) && a.pending() == 2 && a.finish(q.token, Accepted));
        q = a.next();
        JAGE_CHECK(q.value == 2 && a.finish(q.token, Retry));
    }
    Achievements b(catalog(), Backend::GooglePlay, &store);
    gp["cast"] = {};
    JAGE_CHECK(b.bind("a") && b.finish(b.next().token, Accepted, gp));
    auto q = b.next();
    JAGE_CHECK(q.kind == Steps && q.value == 2 && b.finish(q.token, Accepted));
    q = b.next();
    JAGE_CHECK(q.kind == Unlock && q.id == "cast" && b.finish(q.token, Accepted));
    b.sync();
    JAGE_CHECK(b.finish(b.next().token, Accepted, gp));
    q = b.next();
    JAGE_CHECK(q.kind == Unlock && b.finish(q.token, Accepted));
    b.sync();
    JAGE_CHECK(b.finish(b.next().token, Accepted, gp) && b.next().kind == None);
    JAGE_CHECK(b.unlock("ports"));
    q = b.next();
    JAGE_CHECK(q.kind == Steps && q.value == 3 && b.bind("b") && !b.finish(q.token, Accepted));
    JAGE_CHECK(!b.get("ports").unlocked && b.toast().empty());
}

JAGE_TEST(achievement_sync, game_center_whole_percent_rejection_and_no_remote_toast) {
    Achievements a(catalog(), Backend::GameCenter);
    JAGE_CHECK(a.bind("apple"));
    Snapshot gc{{"gc", {33}}, {"cast", {100, 123}}, {"catch", {}}};
    JAGE_CHECK(a.finish(a.next().token, Accepted, gc));
    JAGE_CHECK(a.get("ports").value == 1 && a.get("cast").unlocked == 123 && a.toast().empty());
    JAGE_CHECK(!a.unlock("cast") && a.advance("ports", 1));
    auto q = a.next();
    JAGE_CHECK(q.kind == Percent && q.value == 66 && q.id == "gc" && a.finish(q.token, Accepted));
    JAGE_CHECK(a.unlock("ports"));
    q = a.next();
    JAGE_CHECK(q.kind == Percent && q.value == 100 && a.finish(q.token, Rejected));
    JAGE_CHECK(a.get("ports").local_only && a.pending() == 0);
    JAGE_CHECK(a.add("fish", 2) && a.get("catch").value == 2);
    q = a.next();
    JAGE_CHECK(q.kind == Percent && q.value == 20 && a.finish(q.token, Accepted));
}

JAGE_TEST(achievements, catalog_upgrade_and_unreadable_user_do_not_erase_progress) {
    test::TempDir dir("jage-upgrade");
    persist::KvStore store;
    std::string error;
    JAGE_CHECK(store.open(dir.path(), error));
    {
        Achievements a(catalog(), Backend::Local, &store);
        JAGE_CHECK(a.bind("one") && a.unlock("cast"));
    }
    {
        auto c = catalog();
        c.erase("cast");
        Achievements a(std::move(c), Backend::Local, &store);
        JAGE_CHECK(a.bind("one") && a.set("speed", 0.125f));
    }
    JAGE_CHECK(store.put("user.damaged", "{", error));
    Achievements a(catalog(), Backend::Local, &store);
    JAGE_CHECK(a.bind("one") && a.get("cast").unlocked && a.get("speed").value == 0.125);
    JAGE_CHECK(!a.bind("damaged") && a.user() == "one" && a.get("cast").unlocked);
    JAGE_CHECK(store.matches("user.damaged", [](std::string_view text) { return text == "{"; }));
}

JAGE_TEST(achievement_sync, steam_notifications_seeded_and_rejected_stat_restored) {
    test::TempDir dir("jage-steam");
    persist::KvStore store;
    std::string error;
    JAGE_CHECK(store.open(dir.path(), error));
    {
        Achievements a(catalog(), Backend::Steam, &store);
        JAGE_CHECK(a.bind("42") && a.finish(a.next().token, Accepted, steam()));
        JAGE_CHECK(a.advance("ports", 1));
        auto q = a.next();
        JAGE_CHECK(q.kind == Indicate && a.finish(q.token, Accepted));
        JAGE_CHECK(a.set("speed", 1.25f));
        q = a.next();
        JAGE_CHECK(q.kind == SetFloat && a.finish(q.token, Rejected));
        JAGE_CHECK(a.get("speed").local_only && a.pending() == 0);
    }
    Achievements a(catalog(), Backend::Steam, &store);
    JAGE_CHECK(a.bind("42") && a.get("speed").local_only && a.finish(a.next().token, Accepted, steam()));
    JAGE_CHECK(!a.report("ports", 1) && a.get("ports").value == 1);
    auto q = a.next();
    JAGE_CHECK(q.kind == SetFloat && q.value == 1.25 && a.finish(q.token, Accepted));
    JAGE_CHECK(a.next().kind == None && a.advance("ports", 1));
    q = a.next();
    JAGE_CHECK(q.kind == Indicate && q.value == 2 && a.finish(q.token, Accepted));
}

JAGE_TEST(achievement_sync, account_change_during_load_and_bounded_offline_operations) {
    Achievements a(catalog(), Backend::GooglePlay);
    JAGE_CHECK(a.bind("first"));
    const auto stale = a.next();
    JAGE_CHECK(a.bind("second") && !a.finish(stale.token, Accepted, {{"cast", {0, 123}}}));
    for (int i = 0; i < 10; ++i) {
        auto q = a.next();
        JAGE_CHECK(q.kind == Load && a.finish(q.token, Retry));
        const int seconds = std::min(5 << i, 120);
        a.update(seconds - 1);
        JAGE_CHECK(a.next().kind == None);
        a.update(1);
    }
    JAGE_CHECK(a.advance("ports", 1) && a.advance("ports", 1) && a.pending() == 1);
    JAGE_CHECK(a.unlock("ports") && a.pending() == 1);
    JAGE_CHECK(a.finish(a.next().token, Accepted, {{"gp", {}}, {"cast", {}}, {"catch", {}}}));
    auto q = a.next();
    JAGE_CHECK(q.kind == Steps && q.value == 3 && a.finish(q.token, Accepted) && !a.get("cast").unlocked);
}
JAGE_TEST(achievement_sync, a_signed_out_increment_unlocks_against_the_returning_users_stat) {
    test::TempDir dir("jage-signed-out");
    persist::KvStore store;
    std::string error;
    JAGE_CHECK(store.open(dir.path(), error));
    Achievements a(catalog(), Backend::GooglePlay, &store);
    Snapshot gp{{"cast", {}}, {"gp", {}}, {"catch", {}}};
    JAGE_CHECK(a.bind("player") && a.finish(a.next().token, Accepted, gp));
    JAGE_CHECK(a.add("fish", 4) && a.add("fish", 3));
    auto q = a.next();
    JAGE_CHECK(q.kind == Steps && q.value == 7 && a.finish(q.token, Accepted));
    JAGE_CHECK(a.bind("") && a.add("fish", 3) && a.bind("player"));
    gp["catch"].value = 7;
    JAGE_CHECK(a.finish(a.next().token, Accepted, gp));
    q = a.next();
    JAGE_CHECK(a.get("catch").unlocked && q.kind == Steps && q.value == 10);
}

JAGE_TEST(achievement_sync, steam_changes_during_a_partial_step_do_not_count_twice) {
    auto c = catalog();
    c.erase("catch");
    Achievements a(std::move(c), Backend::Steam);
    JAGE_CHECK(a.bind("765") && a.finish(a.next().token, Accepted, steam()));
    JAGE_CHECK(a.add("fish", 4) && a.add("fish", 4));
    auto q = a.next();
    JAGE_CHECK(q.kind == SetInt && q.value == 4 && a.add("fish", 1) && a.finish(q.token, Accepted));
    JAGE_CHECK(a.add("fish", 1));
    for (double expected : {8.0, 10.0}) {
        a.store();
        q = a.next();
        JAGE_CHECK(q.kind == Store && a.finish(q.token, Accepted));
        q = a.next();
        JAGE_CHECK(q.kind == SetInt && q.value == expected && a.finish(q.token, Accepted));
    }
    JAGE_CHECK(a.next().kind == None && !a.pending());
}
}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
