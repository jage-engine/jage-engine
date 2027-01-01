#include <atomic>
#include <cstdio>
#include <string>
#include <utility>

#include "jage/framework/storage.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {
using namespace jage;
using namespace jage::framework;
using R = PlatformResult;
namespace p = jage::platform;

// The platform's own storage. Node has no page that keeps the files: the web's flush answers here.
struct Local : Storage {
    explicit Local(std::string root) : Storage(std::move(root)) { if (kind() == StorageKind::Web) persist_files = [] { return true; }; }
};

StorageBatch generation(std::uint8_t value) {
    StorageBatch batch;
    batch.changes["world"] = Bytes(6'000'000, value);
    batch.changes["player"] = Bytes{value};
    batch.metadata = StorageMetadata{{{"title", std::to_string(value)}}, {value}};
    return batch;
}

int frame_files(std::string_view zone) {
    const auto capture = core::capture();
    const core::Zone* submit = nullptr;
    for (const auto& z : capture.zones)
        if (z.name == zone && (!submit || z.end > submit->end)) submit = &z;
    if (!submit) return -1;
    int files = 0;
    for (const auto& z : capture.zones)
        if (z.thread == submit->thread && z.start >= submit->start && z.end <= submit->end &&
            (z.name.starts_with("file.") || z.name == "framework.storage.commit")) ++files;
    return files;
}

JAGE_TEST(storage, the_frame_submits_six_mb_and_another_save_while_the_drive_is_held) {
    const core::ProfilerConsumer recording;
    test::TempDir dir("jage-submit");
    Local files(dir.path());
    struct Hold {
        std::uint64_t frame = p::current_thread_id();
        std::atomic<int> here{0}, away{0}, synced{0};
        std::atomic<bool> release{false}, timeout{false};
    } hold;
    p::detail::set_write_below_pause([](void* context) {
        auto& gate = *static_cast<Hold*>(context);
        if (gate.frame == p::current_thread_id()) { ++gate.here; return; }
        ++gate.away;
        const test::HangDeadline limit;
        while (!gate.release && limit.open()) p::sleep_ns(1'000'000);
        if (!gate.release) gate.timeout = true;
    }, &hold);
    auto old = generation(1);
    {
        JAGE_PROFILE_ZONE("storage.blocking", "test");
        StorageTransaction tx;
        JAGE_CHECK(files.begin("local", "one", tx) == R::Ok);
        tx.changes = std::move(old.changes);
        JAGE_CHECK(tx.commit() == R::Ok);
    }
    const int before = frame_files("storage.blocking");
    JAGE_CHECK(hold.here == 1 && before > 0);
    hold.here = 0;
    p::detail::set_flush_pause([](void* context, std::string_view path) {
        auto& gate = *static_cast<Hold*>(context);
        if (gate.frame == p::current_thread_id()) ++gate.here;
        else if (p::file_name(path) == "local") ++gate.synced;
    }, &hold);
    auto changes = generation(2);
    const auto start = p::monotonic_ns();
    const auto first = files.commit_async("local", "one", std::move(changes));
    const auto elapsed = p::monotonic_ns() - start;
    const int after = frame_files("framework.storage.submit");
    const test::HangDeadline limit;
    while (!hold.away && !first.result() && limit.open()) p::sleep_ns(1'000'000);
    JAGE_CHECK(hold.away == 1 && !first.result() && files.pending() && files.writes() == 1 && !files.dirty());
    auto other = files;
    auto next = generation(3);
    const auto second = other.commit_async("local", "one", next);
    next.changes.at("world")->front() = 0;
    next.metadata->icon.clear();
    JAGE_CHECK(!first.result() && !second.result() && !hold.timeout);
    Bytes data;
    JAGE_CHECK(Local(dir.path()).read("local", "one", "player", data) == R::Ok && data == Bytes{1});
    hold.release = true;
    JAGE_CHECK(files.read("local", "one", "world", data) == R::Ok && data == Bytes(6'000'000, 3));
    files.drain();
    p::detail::set_write_below_pause(nullptr, nullptr);
    p::detail::set_flush_pause(nullptr, nullptr);
    JAGE_CHECK(first.result() == R::Ok && second.result() == R::Ok && !other.pending());
    JAGE_CHECK(!hold.timeout && hold.here == 0 && hold.away == 2 && after == 0);
#if defined(__APPLE__) || (defined(__linux__) && !defined(__EMSCRIPTEN__))
    JAGE_CHECK(hold.synced == 2);
#endif
    std::printf("    autosave 6000000 bytes: frame file and commit zones blocking=%d async=%d, writes frame=%d worker=%d, directory syncs=%d, submit without bytes=%.3f ms\n",
                before, after, hold.here.load(), hold.away.load(), hold.synced.load(), static_cast<double>(elapsed) / 1e6);
    StorageInfo info;
    JAGE_CHECK(files.info("local", "one", info) == R::Ok && info.metadata.icon == Bytes{3});
    JAGE_CHECK(files.read("local", "one", "world", data, Version::Backup) == R::Ok && data == Bytes(6'000'000, 2));
    JAGE_CHECK(files.read("local", "one", "player", data, Version::Backup) == R::Ok && data == Bytes{2});
}

JAGE_TEST(storage, a_failed_save_reports_the_same_result_and_keeps_the_container) {
    test::TempDir dir("jage-refused");
    p::WriteBudget budget;
    budget.max_writes_per_minute = 4;
    budget.automatic_share = 0.25f;
    Storage files(dir.path(), StorageKind::Desktop, {}, budget);
    JAGE_CHECK(files.write("local", "one", "player", {1}) == R::Ok);
    StorageBatch batch;
    batch.changes["player"] = Bytes{2};
    const auto refused = files.commit_async("local", "one", batch, true, false, true);
    const auto blocking = files.write("local", "one", "player", {2}, true);
    JAGE_CHECK(refused.result() == blocking && blocking == R::Busy);
    JAGE_CHECK(files.commit_async("local", "absent", batch, false).wait() == R::NotFound);
    Bytes data;
    JAGE_CHECK(files.read("local", "one", "player", data) == R::Ok && data == Bytes{1} && files.writes() == 1);
    StorageTransaction held;
    JAGE_CHECK(files.begin("local", "one", held) == R::Ok);
    JAGE_CHECK(files.commit_async("local", "one", batch).result() == R::Busy);
    held.cancel();
    const auto saved = files.commit_async("local", "one", batch);
    JAGE_CHECK(files.write("local", "one", "player", {3}) == R::Ok && saved.result() == R::Ok);
    JAGE_CHECK(files.read("local", "one", "player", data, Version::Backup) == R::Ok && data == Bytes{2});
}

#if !defined(__EMSCRIPTEN__)
JAGE_TEST(storage_child, write) {
    if (p::process_arguments().size() != 2) return;
    Local files(p::current_directory());
    if (!p::exists("local/one.jage")) return;
    p::detail::set_write_below_pause([](void*) { std::puts("publishing archive"); }, nullptr);
    for (std::uint8_t i = 2; i <= 3; ++i) {
        if (files.commit_async("local", "one", generation(i)).wait() != R::Ok) return;
        std::puts("archive committed");
    }
    char end[1];
    (void)p::read_standard_input(end);
}

JAGE_TEST(storage, a_process_killed_during_publication_leaves_a_whole_generation) {
    test::TempDir dir("jage-interrupted");
    {
        Local files(dir.path());
        (void)files.commit_async("local", "one", generation(1));
    }
    const std::string_view args[] = {"storage_child"};
    p::Process child;
    const bool started = child.start(p::ProgramClass::Engine, p::executable_path(), args, dir.path());
    JAGE_CHECK(started);
    if (!started) return;
    std::string output;
    JAGE_CHECK(child.read_until(output, "archive committed", 60000));
    const auto done = output.find("archive committed");
    if (done != std::string::npos) output.erase(0, done);
    JAGE_CHECK(child.read_until(output, "publishing archive", 60000));
    JAGE_CHECK(child.running());
    child.kill();
    (void)child.wait();
    Local reopened(dir.path());
    Bytes data;
    JAGE_CHECK(reopened.read("local", "one", "player", data) == R::Ok && (data == Bytes{2} || data == Bytes{3}));
    if (data.size() != 1) return;
    const auto saved = data.front();
    JAGE_CHECK(reopened.read("local", "one", "world", data) == R::Ok && data == Bytes(6'000'000, saved));
    StorageInfo info;
    JAGE_CHECK(reopened.info("local", "one", info) == R::Ok && info.metadata.icon == Bytes{saved});
    JAGE_CHECK(reopened.read("local", "one", "player", data, Version::Backup) == R::Ok && data.size() == 1 && data.front() + 1 == saved);
    std::printf("    interrupted save: acknowledged=2 reopened=%u, matching world, player, metadata and backup\n", static_cast<unsigned>(saved));
}
#endif

JAGE_TEST(storage, saves_below_a_folder_that_is_reached_through_a_link) {
    test::TempDir dir("jage-storage-link");
    JAGE_CHECK(jage::platform::create_directories(dir.child("moved")) && jage::platform::create_directory_link(dir.child("moved"), dir.child("profile")));
    const auto root = dir.child("profile/game");
    Local files(root);
    JAGE_CHECK(files.write("local", "slot", "data", {1}) == R::Ok && files.write("local", "slot", "data", {2}) == R::Ok);
    Bytes data;
    JAGE_CHECK(Local(root).read("local", "slot", "data", data) == R::Ok && data == Bytes{2});
    JAGE_CHECK(jage::platform::exists(dir.child("moved/game/local/slot.jage")));
}

JAGE_TEST(storage, desktop_atomic_changes_backups_integrity_and_names) {
    test::TempDir dir("jage-storage");
    Local files(dir.path());
    for (auto bad : {"", ".a", "CON", "com3.txt", "../data", "bad.", "a/b", "a\\b", "aux"})
        JAGE_CHECK(files.write("local", bad, "data", {1}) == R::InvalidName);
    JAGE_CHECK(files.write("other", "slot", "data", {}) == R::SignedOut);
    JAGE_CHECK(files.write("local", "slot", "data", {1, 2}) == R::Ok);
    StorageTransaction tx, another;
    JAGE_CHECK(files.begin("local", "slot", tx) == R::Ok && files.begin("local", "slot", another) == R::Busy);
    tx.changes = {{"data", Bytes{3}}, {"empty", Bytes{}}};
    tx.metadata = StorageMetadata{{{"title", "Lake"}}, {1, 2}};
    Bytes data;
    JAGE_CHECK(files.read("local", "slot", "data", data) == R::Ok && data == Bytes({1, 2}));
    JAGE_CHECK(tx.commit() == R::Ok && tx.commit() == R::Closed);
    Local reopened(dir.path());
    JAGE_CHECK(reopened.read("local", "slot", "data", data, Version::Backup) == R::Ok && data == Bytes({1, 2}));
    JAGE_CHECK(reopened.read("local", "slot", "empty", data) == R::Ok && data.empty());
    StorageInfo info;
    JAGE_CHECK(reopened.info("local", "slot", info) == R::Ok && info.metadata.values.at("title") == "Lake" && info.size == 1);
    JAGE_CHECK(reopened.write("local", "slot", "data", {9}) == R::Ok);
    JAGE_CHECK(reopened.erase("local", "slot", "data") == R::Ok && reopened.read("local", "slot", "data", data, Version::Backup) == R::NotFound);
    JAGE_CHECK(jage::platform::write_text(dir.child("local/slot.jage"), "broken"));
    JAGE_CHECK(files.read("local", "slot", "empty", data) == R::Corrupt && files.write("local", "slot", "empty", {}) == R::Corrupt);
}

JAGE_TEST(storage, web_persist_failure_does_not_undo_commit) {
    test::TempDir dir("jage-web");
    bool online = false;
    Storage web(dir.path(), StorageKind::Web);
    web.persist_files = [&] { return online; };
    JAGE_CHECK(web.write("local", "save", "one", {7}) == R::NotPersisted && web.dirty());
    Bytes data;
    JAGE_CHECK(web.read("local", "save", "one", data) == R::Ok && data == Bytes{7});
    StorageBatch changes;
    changes.changes["one"] = Bytes{8};
    JAGE_CHECK(web.commit_async("local", "save", std::move(changes)).wait() == R::NotPersisted && web.dirty());
    JAGE_CHECK(web.read("local", "save", "one", data) == R::Ok && data == Bytes{8});
    online = true;
    JAGE_CHECK(web.persist() == R::Ok && !web.dirty());
}

JAGE_TEST(storage, cloud_account_isolation_quota_conflicts_and_resolution) {
    for (auto kind : {StorageKind::Steam, StorageKind::ICloud, StorageKind::PlayGames}) {
        test::TempDir dir("jage-cloud");
        std::string user = "42", key;
        bool conflict = false, fail = false;
        Bytes local, remote, data;
        CloudGateway cloud;
        cloud.account = [&] { return user; };
        cloud.read = [&](auto name, bool other, Bytes& out) {
            key = name;
            out = other ? remote : local;
            return out.empty() ? R::NotFound : R::Ok;
        };
        cloud.list = [&](auto& names) { names = {"foreign/save", key}; return R::Ok; };
        cloud.replace = [&](auto, const Bytes& archive, const StorageMetadata&, bool resolve) {
            if (fail) return R::IoFailure;
            if (conflict && !resolve) return R::Conflict;
            local = archive;
            conflict = false;
            return R::Ok;
        };
        cloud.state = [&](auto) { return conflict ? SyncState::Conflict : SyncState::Synced; };
        Storage saves(dir.path(), kind, cloud);
        const auto id = saves.primary();
        JAGE_CHECK(id == "p-3432" && saves.write(id, "slot", "a", {1}) == R::Ok);
        JAGE_CHECK(!saves.supports_background_commits(id) && saves.commit_async(id, "slot", {}).result() == R::NotSupported);
        JAGE_CHECK(key == (kind == StorageKind::Steam ? "jage/slot.jage" : kind == StorageKind::ICloud ? "slot.jage" : "jage_slot"));
        std::vector<std::string> names;
        JAGE_CHECK(saves.list(id, names) == R::Ok && names == std::vector<std::string>{"slot"});
        remote = local;
        JAGE_CHECK(saves.write(id, "slot", "a", {2}) == R::Ok);
        if (kind == StorageKind::PlayGames) JAGE_CHECK(saves.write(id, "slot", "a", Bytes(3000001)) == R::NotEnoughSpace);
        conflict = true;
        JAGE_CHECK(saves.write(id, "slot", "a", {3}) == R::Conflict);
        JAGE_CHECK(saves.read(id, "slot", "a", data, Version::Remote) == R::Ok && data == Bytes{1});
        fail = true;
        JAGE_CHECK(saves.resolve(id, "slot", Version::Remote) == R::IoFailure && conflict);
        fail = false;
        JAGE_CHECK(saves.resolve(id, "slot", Version::Remote) == R::Ok && !conflict);
        JAGE_CHECK(saves.read(id, "slot", "a", data) == R::Ok && data == Bytes{1});
        JAGE_CHECK(saves.capabilities(id).remote_read);
        StorageTransaction tx;
        JAGE_CHECK(saves.begin(id, "slot", tx) == R::Ok);
        tx.changes["a"] = Bytes{4};
        user = "43";
        JAGE_CHECK(tx.commit() == R::SignedOut && saves.read(id, "slot", "a", data) == R::SignedOut);
    }
    JAGE_CHECK(storage_user(std::string(80, 'a')).starts_with("h-"));
}

JAGE_TEST(storage, write_meter_and_typed_values_survive_restart) {
    test::TempDir dir("jage-budget");
    jage::platform::WriteBudget budget;
    budget.max_writes_per_minute = 4;
    budget.automatic_share = 0.25f;
    Storage files(dir.path(), StorageKind::Android, {}, budget);
    KeyValueStore values(files);
    JAGE_CHECK(values.save() == R::Closed && values.load() == R::Ok);
    JAGE_CHECK(values.set("score", 7) && values.set("sound", true) && values.set("ratio", 0.25) && values.set("name", "Ada"));
    JAGE_CHECK(values.save(true) == R::Ok && values.set("score", 8));
    JAGE_CHECK(values.save(true) == R::Busy && values.dirty() && values.save() == R::Ok);
    KeyValueStore copy(files);
    JAGE_CHECK(copy.load() == R::Ok && copy.get("score")->as_int() == 8 && copy.get("sound")->as_bool() && copy.get("ratio")->as_double() == 0.25);
    JAGE_CHECK(copy.get("name")->as_string() == "Ada" && !copy.get("absent"));
    JAGE_CHECK(copy.erase() == R::Ok && files.writes() == 3 && files.bytes_written() > 0);
}

JAGE_TEST(storage, transaction_discard_size_validation_and_sorted_listing) {
    test::TempDir dir("jage-transaction");
    Local files(dir.path());
    JAGE_CHECK(files.write("local", "two", "b", {2}) == R::Ok);
    StorageTransaction tx;
    JAGE_CHECK(files.begin("local", "one", tx, false) == R::NotFound);
    JAGE_CHECK(files.begin("local", "two", tx) == R::Ok);
    tx.changes["b"] = Bytes{3};
    tx.cancel();
    JAGE_CHECK(files.begin("local", "two", tx) == R::Ok);
    tx.expected_bytes = 1;
    tx.changes["a"] = Bytes{1};
    JAGE_CHECK(tx.commit() == R::NotEnoughSpace && tx.closed());
    Bytes data;
    JAGE_CHECK(files.read("local", "two", "b", data) == R::Ok && data == Bytes{2});
    JAGE_CHECK(files.read("local", "two", "a", data) == R::NotFound && files.writes() == 1);
    JAGE_CHECK(files.write("local", "one", "a", {}) == R::Ok);
    std::vector<std::string> names;
    JAGE_CHECK(files.list("local", names) == R::Ok && names == std::vector<std::string>({"one", "two"}));
    JAGE_CHECK(files.erase("local", "one") == R::Ok && files.erase("local", "one") == R::Ok && files.writes() == 3);
    JAGE_CHECK(decode_storage_user(storage_user("Ålex/2")) == "Ålex/2" && decode_storage_user("p-zz").empty());
}

JAGE_TEST(storage, key_values_fall_back_to_backup_and_protect_newer_data) {
    test::TempDir dir("jage-keys");
    Local files(dir.path());
    KeyValueStore kv(files);
    JAGE_CHECK(kv.load() == R::Ok && kv.set("level", 4) && kv.save() == R::Ok);
    JAGE_CHECK(files.write("local", "keyvalue", "keyvalue.json", {0}) == R::Ok);
    JAGE_CHECK(kv.load() == R::Ok && kv.get("level") && kv.get("level")->as_int() == 4);
    JAGE_CHECK(kv.set("level", 5) && kv.save() == R::Ok);
    Bytes backup;
    JAGE_CHECK(files.read("local", "keyvalue", "keyvalue.json", backup, Version::Backup) == R::Ok);
    JAGE_CHECK(std::string(backup.begin(), backup.end()).find("level") != std::string::npos);
    const std::string newer = R"({"version":3,"values":{"x":2}})";
    JAGE_CHECK(files.write("local", "keyvalue", "keyvalue.json", Bytes(newer.begin(), newer.end())) == R::Ok);
    JAGE_CHECK(kv.load() == R::Ok && kv.read_only() && !kv.set("x", 1) && kv.save() == R::NotSupported);
}

JAGE_TEST(storage, damaged_current_blob_does_not_destroy_last_good_backup) {
    test::TempDir dir("jage-recover");
    Local files(dir.path());
    KeyValueStore values(files);
    JAGE_CHECK(values.load() == R::Ok && values.set("name", "Lena") && values.save() == R::Ok);
    JAGE_CHECK(values.set("name", "Rosa") && values.save() == R::Ok);
    const auto path = dir.child("local/keyvalue.jage");
    std::string bytes;
    JAGE_CHECK(jage::platform::read_text(path, bytes));
    const auto position = bytes.find("Rosa");
    JAGE_CHECK(position != std::string::npos);
    if (position == std::string::npos) return;
    bytes[position] = 'X';
    JAGE_CHECK(jage::platform::write_text(path, bytes));
    Bytes data;
    JAGE_CHECK(files.read("local", "keyvalue", "keyvalue.json", data) == R::Corrupt);
    JAGE_CHECK(values.load() == R::Ok && values.get("name") && values.get("name")->as_string() == "Lena");
    JAGE_CHECK(values.set("name", "Kai") && values.save() == R::Ok);
    JAGE_CHECK(files.read("local", "keyvalue", "keyvalue.json", data, Version::Backup) == R::Ok &&
               std::string(data.begin(), data.end()).find("Lena") != std::string::npos);
}

JAGE_TEST(storage, account_list_limits_sync_and_external_changes) {
    test::TempDir dir("jage-sync");
    Local files(dir.path()), peer(dir.path());
    std::vector<std::string> events;
    files.external_change = [&](auto, auto name) { events.emplace_back(name); };
    SyncState state{};
    JAGE_CHECK(files.write("local", "lake", "a", {1}) == R::Ok);
    JAGE_CHECK(files.sync("local", state) == R::Ok && state == SyncState::LocalOnly && events.empty());
    JAGE_CHECK(peer.write("local", "lake", "a", {2}) == R::Ok);
    JAGE_CHECK(files.sync("local", state) == R::Ok && events.size() == 1 && events.front() == "lake");
    JAGE_CHECK(files.sync("local", state) == R::Ok && events.size() == 1);
    JAGE_CHECK(peer.erase("local", "lake") == R::Ok && files.sync("local", state) == R::Ok && events.size() == 2);
    CloudGateway cloud;
    std::string account = "42";
    cloud.account = [&] { return account; };
    cloud.list = [](auto& names) { names = {"jage_save"}; return R::Ok; };
    cloud.state = [](auto key) { return key.empty() ? SyncState::Synced : SyncState::Conflict; };
    Storage play(dir.path(), StorageKind::PlayGames, cloud);
    JAGE_CHECK(play.users() == std::vector<std::string>({"p-3432", "local"}));
    const auto limits = play.capabilities(play.primary());
    JAGE_CHECK(limits.cloud && limits.remote_read && limits.max_container_bytes == 3000000 - 8192);
    JAGE_CHECK(!play.capabilities("local").cloud);
    play.conflict_detected = [&](auto, auto name) { events.emplace_back(name); };
    JAGE_CHECK(play.sync(play.primary(), state) == R::Ok && state == SyncState::Conflict);
    JAGE_CHECK(play.sync(play.primary(), state) == R::Ok && events.size() == 3 && events.back() == "save");
    account = "0";
    JAGE_CHECK(play.users() == std::vector<std::string>{"local"} && play.sync("p-3432", state) == R::SignedOut);
}
}
