#include <algorithm>
#include <array>
#include <charconv>
#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <cstdio>
#include <atomic>
#include <cmath>
#include <functional>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>

#include "exporting_pe.hpp"
#include "listed_build.hpp"
#include "jage/assets/http.hpp"
#include "jage/assets/image.hpp"
#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/pack.hpp"
#include "jage/build/patch.hpp"
#include "jage/build/player_key.hpp"
#include "jage/build/publish.hpp"
#include "jage/core/base64.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/net/crypto.hpp"
#include "jage/net/token.hpp"
#include "jage/persist/harbour.hpp"
#include "jage/persist/journal.hpp"
#include "jage/persist/kv.hpp"
#include "jage/persist/records.hpp"
#include "jage/persist/saves.hpp"
#include "jage/persist/updater.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/platform_data.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/replication/session.hpp"
#include "jage/sim/sim.hpp"
#include "jage/schema/schema.hpp"
#include "jage/geo/geo.hpp"
#include "jage/physics/joints.hpp"
#include "jage/tween/components.hpp"
#include "jage/tween/tween.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/test/network.hpp"
#include "jage/test/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

using namespace jage::persist;
namespace ecs = jage::ecs;
namespace net = jage::net;
namespace platform = jage::platform;
namespace replication = jage::replication;
using jage::core::json::Array;
using jage::core::json::Object;
using jage::core::json::Value;
using jage::test::check;

namespace jage::persist::test_detail {
void clear_temp_dirs();
}  // namespace jage::persist::test_detail

namespace {

std::mutex& fresh_dir_mutex() {
    static std::mutex m;
    return m;
}

std::vector<jage::test::TempDir>& fresh_dirs() {
    static std::vector<jage::test::TempDir> dirs;
    return dirs;
}

std::string fresh_dir(std::string_view tag) {
    std::lock_guard<std::mutex> lock(fresh_dir_mutex());
    fresh_dirs().emplace_back(tag);
    return fresh_dirs().back().path();
}

bool same_place(const jage::schema::Vec3d& a, const jage::schema::Vec3d& b) { return a.x == b.x && a.y == b.y && a.z == b.z; }
// Whether a body stands at `at` in both its components, the doubles bit for bit.
bool stands_at(const ecs::World& w, ecs::Entity body, const jage::schema::Vec3d& at) {
    const auto* wp = w.alive(body) ? w.get_read<jage::scene::WorldPosition>(body) : nullptr;
    const auto* t = w.alive(body) ? w.get_read<jage::scene::Transform>(body) : nullptr;
    return wp != nullptr && t != nullptr && same_place(wp->ecef, at) && t->position.x == static_cast<float>(at.x) && t->position.y == static_cast<float>(at.y) && t->position.z == static_cast<float>(at.z);
}

}  // namespace

// A commit is durable whole or not at all: a log cut anywhere inside the last commit opens with the commits before it.
JAGE_TEST(kv, a_torn_commit_is_dropped_and_the_store_stays_consistent) {
    const std::string dir = fresh_dir("kv");
    std::string error;
    std::uint64_t before = 0;
    {
        KvStore s;
        check(s.open(dir, error), "the store opens in an empty folder");
        KvBatch b;
        b.put("ship/1", "cargo 4");
        b.put("ship/2", "cargo 9");
        check(s.commit(b, error), "a batch commits");
        before = s.stats().log_bytes;
        KvBatch c;
        c.put("ship/1", "cargo 40");
        c.erase("ship/2");
        c.put("ship/3", std::string(300, 'x'));
        check(s.commit(c, error), "a second batch commits");
    }
    std::vector<std::uint8_t> log;
    check(platform::read_file(platform::join(dir, "log.kv"), log), "the log is on disk");
    bool all = true;
    for (std::size_t cut = static_cast<std::size_t>(before) + 1; cut < log.size(); ++cut) {
        std::vector<std::uint8_t> torn(log.begin(), log.begin() + static_cast<std::ptrdiff_t>(cut));
        (void)platform::write_file(platform::join(dir, "log.kv"), torn);
        KvStore s;
        std::string v1, v2;
        const bool ok = s.open(dir, error) && s.get("ship/1", v1) && v1 == "cargo 4" && s.get("ship/2", v2) && v2 == "cargo 9" && !s.contains("ship/3") && s.stats().recovered_tail_bytes == cut - before;
        if (!ok) all = false;
    }
    check(all, "every cut inside the second commit opens with exactly the first");
    {
        KvStore held, second;
        check(held.open(dir, error) && !second.open(dir, error) && error.find("another process") != std::string::npos, "a store is open in one place at a time");
    }
    (void)platform::write_file(platform::join(dir, "log.kv"), log);
    {
        KvStore s;
        KvOptions o;
        o.compact_log_bytes = 64;
        std::string v;
        check(s.open(dir, error, o) && s.get("ship/1", v) && v == "cargo 40" && !s.contains("ship/2"), "the whole log replays both commits");
        check(s.put("ship/4", "cargo 1", error) && s.stats().compactions == 1 && s.stats().log_bytes == 0, "past the threshold the log folds into the snapshot");
    }
    KvStore s;
    std::string v;
    check(s.open(dir, error) && s.get("ship/4", v) && v == "cargo 1" && s.stats().keys == 3, "the snapshot opens with every key");
}

// A compaction that fails after a durable commit (the store's folder refuses new files): the commit counts, later commits go on.
JAGE_TEST(kv, a_failed_compaction_keeps_the_commit_and_every_later_one) {
#if defined(_WIN32)
    std::printf("  a read-only folder still takes new files on Windows: the fault is posix-only\n");
#else
    for (const bool background : {true, false}) {
        std::string error;
        const std::string dir = fresh_dir(background ? "kv-rotate-fail" : "kv-snapshot-fail");
        {
            KvStore s;
            KvOptions o;
            o.compact_log_bytes = 512;
            o.background_compaction = background;
            check(s.open(dir, error, o) && s.put("a", "1", error), "a store and a commit");
            check(::chmod(dir.c_str(), 0555) == 0, "the store's folder refuses new files");
            // a superuser writes into a read-only folder: there the fault cannot be made
            const std::string probe = platform::join(dir, "probe");
            if (platform::write_text(probe, "x")) {
                (void)::chmod(dir.c_str(), 0755);
                (void)platform::remove_file(probe);
                std::printf("  the read-only folder takes files for this user (a superuser): the fault is skipped\n");
                return;
            }
            const bool crossed = s.put("b", std::string(1024, 'b'), error);
            check(::chmod(dir.c_str(), 0755) == 0, "the folder takes files again");
            check(crossed && s.stats().failed_compactions == 1, std::string(background ? "fold" : "snapshot") + ": the commit past the threshold is durable although its compaction failed: " + error);
            error.clear();
            check(s.put("c", "3", error), std::string(background ? "fold" : "snapshot") + ": the next commit is taken: " + error);
        }
        KvStore t;
        std::string v, w;
        check(t.open(dir, error) && t.get("b", v) && v.size() == 1024 && t.get("c", w) && w == "3", std::string(background ? "fold" : "snapshot") + ": a reopen has both commits: " + error);
    }
#endif
}

// A commit held between its write and its sync (a slow disk) does not hold reads: a server's writer never stalls the main loop.
JAGE_TEST(kv, a_read_goes_on_while_a_commit_waits_for_the_disk) {
    struct Shared {
        KvStore store;
        std::atomic<bool> armed{false}, in_write{false}, read_done{false}, read_in_time{false};
        bool committed = false;
    } sh;
    std::string error;
    KvOptions o;
    o.after_write = [&sh] {
        if (!sh.armed.load() || sh.in_write.exchange(true)) return true;
        for (int i = 0; i < 500 && !sh.read_done.load(); ++i) platform::sleep_ns(10'000'000);
        sh.read_in_time.store(sh.read_done.load());
        return true;
    };
    check(sh.store.open(fresh_dir("kv-read-beside"), error, o) && sh.store.put("door", "open", error), "a store with a door");
    sh.armed.store(true);
    platform::ThreadHandle writer{};
    auto run = [](void* p) {
        auto& x = *static_cast<Shared*>(p);
        std::string e;
        x.committed = x.store.put("chest", "full", e);
    };
    check(platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, run, &sh, writer), "a writer thread");
    for (int i = 0; i < 500 && !sh.in_write.load(); ++i) platform::sleep_ns(1'000'000);
    std::string v;
    const bool read = sh.store.get("door", v) && !sh.store.contains("chest") && sh.store.stats().keys == 1;
    sh.read_done.store(true);
    platform::join_thread(writer);
    check(read && v == "open", "the read sees the store before the commit");
    check(sh.read_in_time.load(), "the read returned while the commit waited for its sync");
    check(sh.committed && sh.store.contains("chest"), "the commit is there after its sync");
}

namespace {
// a writer store whose sync the test holds: after_write waits while `hold` is set and fails once while `fail` is set
struct HeldStore {
    KvStore store;
    std::atomic<bool> hold{false}, fail{false}, in_write{false};
    std::atomic<int> writes{0};
    explicit HeldStore(std::string_view tag, std::uint64_t compact = std::uint64_t{4} << 20) {
        KvOptions o;
        o.writer = true;
        o.background_compaction = true;
        o.compact_log_bytes = compact;
        o.after_write = [this] {
            in_write.store(true);
            for (int i = 0; i < 3000 && hold.load(); ++i) platform::sleep_ns(1'000'000);
            in_write.store(false);
            writes.fetch_add(1);
            return !fail.exchange(false);
        };
        std::string error;
        check(store.open(fresh_dir(tag), error, o), "a writer store opens: " + error);
    }
    bool wait_durable(std::uint64_t n) {
        for (int i = 0; i < 3000 && store.stats().durable < n; ++i) platform::sleep_ns(1'000'000);
        return store.stats().durable >= n;
    }
};
}  // namespace

namespace {
// threads that submit at once behind a held sync; each slot keeps its submit number, the done calls append their slot
struct ContendedSubmits {
    static constexpr int kThreads = 4, kEach = 200, kSlots = kThreads * kEach + 1;
    HeldStore& h;
    std::mutex m;
    std::vector<int> order;
    std::vector<std::uint64_t> numbers = std::vector<std::uint64_t>(kSlots, 0);
    std::atomic<int> next_thread{0};
    std::atomic<std::int64_t> slowest_thread_ns{0};
    explicit ContendedSubmits(HeldStore& held) : h(held) {}
    void submit(int slot) {
        KvBatch b;
        b.put("character/" + std::to_string(slot), "v");
        b.put("shared", std::to_string(slot));
        numbers[static_cast<std::size_t>(slot)] = h.store.submit(b, [this, slot](bool ok, const std::string&) { std::lock_guard l(m); order.push_back(ok ? slot : -slot - 1); });
    }
    static void run(void* p) {
        auto& c = *static_cast<ContendedSubmits*>(p);
        const int t = c.next_thread.fetch_add(1);
        const std::int64_t t0 = platform::monotonic_ns();
        for (int j = 0; j < kEach; ++j) c.submit(1 + t * kEach + j);
        const std::int64_t took = platform::monotonic_ns() - t0;
        for (std::int64_t seen = c.slowest_thread_ns.load(); took > seen && !c.slowest_thread_ns.compare_exchange_weak(seen, took);) {}
    }
    std::size_t done_count() { std::lock_guard l(m); return order.size(); }
};
}  // namespace

// Submits return while the writer's sync is held, also from threads at once: the view has every batch, the done calls run after the sync in submit-number order.
JAGE_TEST(kv_writer, a_submit_returns_before_its_sync_and_its_done_runs_after_it_in_order) {
    HeldStore h("kvw-order");
    h.hold.store(true);
    ContendedSubmits c{h};
    c.submit(0);
    for (const jage::test::HangDeadline wait; !h.in_write.load() && wait.open();) platform::sleep_ns(1'000'000);
    check(h.in_write.load(), "the writer holds the first batch's sync");
    std::vector<platform::ThreadHandle> threads(ContendedSubmits::kThreads);
    for (platform::ThreadHandle& t : threads) check(platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &ContendedSubmits::run, &c, t), "a submitting thread");
    for (platform::ThreadHandle& t : threads) platform::join_thread(t);
    check(h.in_write.load() && h.writes.load() == 0, "the writer still holds the first sync after the submits behind it returned");
    const std::uint64_t total = ContendedSubmits::kSlots;
    std::size_t newest = 0;
    for (std::size_t i = 0; i < c.numbers.size(); ++i) if (c.numbers[i] > c.numbers[newest]) newest = i;
    std::string v;
    check(h.store.get("shared", v) && v == std::to_string(newest) && h.store.stats().durable == 0 && h.store.stats().submitted == total, "the view has every batch, the newest number last, none is durable");
    std::printf("    %llu submits from %d threads behind a held sync: the slowest thread's %d submits took %.3f ms\n", static_cast<unsigned long long>(total), ContendedSubmits::kThreads, ContendedSubmits::kEach, static_cast<double>(c.slowest_thread_ns.load()) / 1e6);
    check(c.done_count() == 0, "no done before the sync");
    h.hold.store(false);
    for (const jage::test::HangDeadline wait; c.done_count() < total && wait.open();) platform::sleep_ns(1'000'000);
    bool in_order = c.done_count() == total;
    {
        std::lock_guard l(c.m);
        for (std::size_t i = 0; in_order && i < c.order.size(); ++i)
            in_order = c.order[i] >= 0 && c.numbers[static_cast<std::size_t>(c.order[i])] == i + 1;
    }
    check(in_order, "every done ran once, true, in submit-number order");
    check(h.store.stats().durable == total, "all durable once their done calls ran");
    std::string error;
    h.store.close();
    KvStore again;
    check(again.open(h.store.directory(), error) && again.get("shared", v) && v == std::to_string(newest) && again.stats().keys == total + 1, "the disk after a reopen holds the newest number's value: " + error);
}

// A commit on the thread that submits fails and names submit; on another thread it waits for its submit.
JAGE_TEST(kv_writer, a_commit_on_the_submitting_thread_is_refused) {
    HeldStore h("kvw-guard");
    h.store.bind_submitter();
    KvBatch b;
    b.put("k", "v");
    std::string error;
    check(!h.store.commit(b, error) && error.find("use submit") != std::string::npos, "refused: " + error);
    struct Arg { KvStore* s; bool ok = false; } arg{&h.store};
    platform::ThreadHandle t{};
    check(platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, +[](void* p) {
        auto& a = *static_cast<Arg*>(p);
        std::string e;
        a.ok = a.s->put("other", "thread", e);
    }, &arg, t), "a thread");
    platform::join_thread(t);
    check(arg.ok && h.store.stats().durable == 1, "another thread's commit waited for its sync");
}

// Batches behind a held sync merge into one keyed frame: one copy per key, whatever the count; a submit costs its own batch.
JAGE_TEST(kv_writer, batches_behind_a_held_sync_keep_one_copy_per_key) {
    HeldStore h("kvw-merge");
    h.hold.store(true);
    KvBatch seed;
    seed.put("seed", "s");
    (void)h.store.submit(seed, {});
    for (int i = 0; i < 1000 && !h.in_write.load(); ++i) platform::sleep_ns(1'000'000);
    KvBatch big;
    for (int k = 0; k < 100000; ++k) big.put("chunkstate/w/" + std::to_string(k), std::string(16, 'x'));
    (void)h.store.submit(big, {});
    std::uint64_t submitted = 2;
    double slowest = 0;
    // the fastest of 1000 is the submit's own cost: a loaded host stretches some submits, a pass over what waits slows every one
    const auto fastest_submit = [&] {
        double fastest = 1e9;
        for (int round = 0; round < 1000; ++round) {
            KvBatch b;
            for (int k = 0; k < 100; ++k) b.put("character/" + std::to_string(k), std::string(64, static_cast<char>('a' + round % 26)));
            const std::int64_t t0 = platform::monotonic_ns();
            (void)h.store.submit(b, {});
            const double ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
            fastest = std::min(fastest, ms);
            slowest = std::max(slowest, ms);
            ++submitted;
        }
        return fastest;
    };
    jage::test::timing_bound("a submit of 100 keys beside 100000 pending keys, the fastest of 1000", jage::test::Bound::Below, 50, "ms", fastest_submit);
    const KvQueue q = h.store.queue();
    std::printf("    queue behind the held sync: %llu frames, %llu batches, %llu bytes; the slowest submit beside 100000 pending keys %.3f ms (printed, not asserted)\n",
                static_cast<unsigned long long>(q.frames), static_cast<unsigned long long>(q.batches), static_cast<unsigned long long>(q.bytes), slowest);
    const std::uint64_t one_copy = 100000ull * (13 + 6 + 16 + 9) + 100ull * (12 + 64 + 9);
    check(q.frames <= 2 && q.bytes <= one_copy + 1024, "one copy per key: " + std::to_string(q.bytes) + " bytes for at most " + std::to_string(one_copy));
    h.hold.store(false);
    check(h.wait_durable(submitted), "everything durable after the release");
}

// Folds queued while the writer holds its front frame grow the queue under its lock; the writer reads the queue only under it.
JAGE_TEST(kv_writer, the_queue_grows_while_the_writer_writes_its_front_frame) {
    std::atomic<int> folds{0};  // outlives the store, whose close answers the folds
    HeldStore h("kvw-grow");
    h.hold.store(true);
    KvBatch seed;
    seed.put("seed", "s");
    (void)h.store.submit(seed, {});
    // relaxed: the wait must not order the writer's reads before the growth, or a sanitizer could not see them meet
    for (const jage::test::HangDeadline wait; !h.in_write.load(std::memory_order_relaxed) && wait.open();) platform::sleep_ns(1'000'000);
    check(h.in_write.load(std::memory_order_relaxed), "the writer holds the seed frame");
    for (int i = 0; i < 128; ++i) h.store.submit_fold([&](FoldState, const std::string&) { folds.fetch_add(1); });
    check(h.in_write.load(std::memory_order_relaxed) && h.writes.load(std::memory_order_relaxed) == 0, "the writer still holds the seed frame after the 128 folds");
    h.hold.store(false);
    for (const jage::test::HangDeadline wait; folds.load() < 128 && wait.open();) platform::sleep_ns(1'000'000);
    check(h.wait_durable(1) && folds.load() == 128, "the seed is durable and every fold answered");
}

// A frame whose write fails stays in front and is written again; its done runs once, true; failed_frames counts the attempt.
JAGE_TEST(kv_writer, a_failed_frame_is_written_again_and_its_done_runs_once) {
    HeldStore h("kvw-retry");
    h.fail.store(true);
    std::atomic<int> calls{0}, oks{0};
    KvBatch b;
    b.put("character/7", "seven");
    (void)h.store.submit(b, [&](bool ok, const std::string&) { calls.fetch_add(1); if (ok) oks.fetch_add(1); });
    check(h.wait_durable(1), "durable after the retry");
    platform::sleep_ns(50'000'000);
    check(calls.load() == 1 && oks.load() == 1 && h.store.queue().failed_frames == 1, "one done, true, after one failed attempt");
    std::string error;
    h.store.close();
    KvStore again;
    std::string v;
    check(again.open(h.store.directory(), error) && again.get("character/7", v) && v == "seven", "the frame stands after a reopen");
}

// A copy of the folder while the writer is held on an earlier frame is the image a kill leaves after a submit: no byte of the queued batch.
JAGE_TEST(kv_writer, the_folder_after_a_submit_before_its_write_lacks_the_batch) {
    HeldStore h("kvw-copy");
    std::string error;
    KvBatch a;
    a.put("character/1", "before");
    (void)h.store.submit(a, {});
    check(h.wait_durable(1), "the first batch durable");
    h.hold.store(true);
    KvBatch x;
    x.put("other", "x");
    (void)h.store.submit(x, {});
    for (int i = 0; i < 1000 && !h.in_write.load(); ++i) platform::sleep_ns(1'000'000);
    KvBatch b;
    b.put("character/1", "after");
    b.put("world/market", "after");
    (void)h.store.submit(b, {});
    const std::string copy = fresh_dir("kvw-copy-image");
    std::vector<platform::FileInfo> files;
    check(platform::list_directory(h.store.directory(), files), "the folder lists");
    for (const platform::FileInfo& f : files) {
        if (f.directory || f.name == "lock") continue;
        std::vector<std::uint8_t> bytes;
        if (platform::read_file(platform::join(h.store.directory(), f.name), bytes)) (void)platform::write_file(platform::join(copy, f.name), bytes);
    }
    h.hold.store(false);
    KvStore image;
    std::string v;
    check(image.open(copy, error) && image.get("character/1", v) && v == "before" && !image.contains("world/market"), "the copy has the commit before the held frame only");
    check(h.wait_durable(3), "the queued batch durable after the release");
}

// The store closes with a held sync: the close writes everything queued and runs every done.
JAGE_TEST(kv_writer, a_close_writes_the_queue_and_runs_every_done) {
    std::string dir;
    std::atomic<int> oks{0};
    {
        HeldStore h("kvw-close");
        dir = h.store.directory();
        h.hold.store(true);
        for (int i = 0; i < 5; ++i) {
            KvBatch b;
            b.put("character/" + std::to_string(i), "v");
            (void)h.store.submit(b, [&](bool ok, const std::string&) { if (ok) oks.fetch_add(1); });
        }
        platform::ThreadHandle t{};
        check(platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, +[](void* p) { platform::sleep_ns(100'000'000); static_cast<HeldStore*>(p)->hold.store(false); }, &h, t), "a release thread");
        h.store.close();
        platform::join_thread(t);
    }
    KvStore again;
    std::string error;
    check(oks.load() == 5 && again.open(dir, error) && again.stats().keys == 5, "five done calls, five keys after a reopen");
}

// The fold runs on the writer: a commit past compact_log_bytes rotates there, and a fold asked through submit_fold answers in its place.
JAGE_TEST(kv_writer, folds_run_on_the_writer_and_a_quiet_store_collects_them) {
    HeldStore h("kvw-fold", 256);
    for (int i = 0; i < 20; ++i) {
        KvBatch b;
        b.put("character/" + std::to_string(i), std::string(100, 'f'));
        (void)h.store.submit(b, {});
    }
    check(h.wait_durable(20), "twenty durable");
    std::atomic<int> state{-1};
    h.store.submit_fold([&](FoldState s, const std::string&) { state.store(static_cast<int>(s)); });
    for (const jage::test::HangDeadline wait; state.load() < 0 && wait.open();) platform::sleep_ns(1'000'000);
    for (const jage::test::HangDeadline wait; h.store.fold_waiting() && wait.open();) platform::sleep_ns(1'000'000);
    check(state.load() >= 0 && !h.store.fold_waiting() && h.store.stats().compactions >= 1, "the fold answered and a quiet store collected it");
    std::string error;
    h.store.close();
    KvStore again;
    check(again.open(h.store.directory(), error) && again.stats().keys == 20, "every key after a reopen");
}

// A commit whose sync fails is not in the store, and the commit after it keeps its own sequence and survives a reopen.
JAGE_TEST(kv, a_commit_that_fails_its_sync_leaves_no_frame_behind) {
    std::string error;
    const std::string dir = fresh_dir("kv-torn");
    bool fail = false;
    {
        KvStore s;
        KvOptions o;
        o.after_write = [&fail] { return !std::exchange(fail, false); };
        check(s.open(dir, error, o) && s.put("a", "1", error), "a store and a commit");
        fail = true;
        check(!s.put("b", "2", error) && !s.contains("b"), "the commit whose sync fails is refused");
        check(s.put("c", "3", error), "the next commit is taken: " + error);
    }
    KvStore t;
    std::string v;
    check(t.open(dir, error) && !t.contains("b") && t.get("c", v) && v == "3" && t.stats().sequence == 2, "a reopen has the commits before and after the failed one, and not that one: " + error);
    t.close();
    // the store closes right after the failed commit: a reopen never applies it
    const std::string other = fresh_dir("kv-torn-close");
    {
        KvStore u;
        KvOptions o;
        o.after_write = [&fail] { return !std::exchange(fail, false); };
        check(u.open(other, error, o) && u.put("a", "1", error), "a second store and a commit");
        fail = true;
        check(!u.put("b", "2", error), "its next commit's sync fails");
    }
    KvStore w;
    check(w.open(other, error) && w.contains("a") && !w.contains("b") && w.stats().sequence == 1, "a reopen right after the failed commit has the commit before and not that one: " + error);
}

// A fold on its own thread keeps every commit through a crash at each of its steps: log rotated, snapshot written, log.prev removed.
JAGE_TEST(kv, a_fold_off_the_lock_keeps_every_commit_at_each_crash_point) {
    std::string error;
    const std::string dir = fresh_dir("kv-fold");
    std::vector<std::uint8_t> log12, log123, snap2;
    {
        KvStore s;
        KvOptions o;
        o.compact_log_bytes = std::uint64_t{1} << 30;
        check(s.open(dir, error, o) && s.put("a", "1", error) && s.put("b", "2", error), "two commits");
        check(platform::read_file(platform::join(dir, "log.kv"), log12), "their log");
        check(s.put("c", "3", error) && platform::read_file(platform::join(dir, "log.kv"), log123), "a third commit");
        KvStore t;
        const std::string other = fresh_dir("kv-fold-snap");
        check(t.open(other, error, o) && t.put("a", "1", error) && t.put("b", "2", error) && t.compact(error) && platform::read_file(platform::join(other, "data.kv"), snap2), "a snapshot at the second commit");
    }
    const std::vector<std::uint8_t> frame3(log123.begin() + static_cast<std::ptrdiff_t>(log12.size()), log123.end());
    auto reopen = [&](bool with_snapshot, const char* what) {
        const std::string d = fresh_dir("kv-fold-crash");
        if (with_snapshot) (void)platform::write_file(platform::join(d, "data.kv"), snap2);
        (void)platform::write_file(platform::join(d, "log.prev"), log12);
        (void)platform::write_file(platform::join(d, "log.kv"), frame3);
        KvStore s;
        std::string a, b, c;
        check(s.open(d, error) && s.get("a", a) && s.get("b", b) && s.get("c", c) && a == "1" && b == "2" && c == "3" && s.stats().sequence == 3, std::string(what) + ": every commit is there: " + error);
        check(!platform::exists(platform::join(d, "log.prev")), std::string(what) + ": the open folds the rotated log away");
    };
    reopen(false, "rotated, no snapshot yet");
    reopen(true, "snapshot written, log.prev not yet removed");
    KvStore s;
    KvOptions o;
    o.compact_log_bytes = 256;
    o.background_compaction = true;
    check(s.open(dir, error, o), "the store opens with folds in the background");
    for (int i = 0; i < 200; ++i) check(s.put("k" + std::to_string(i % 20), std::string(64, static_cast<char>('a' + i % 26)), error), "a commit beside a fold");
    s.close();
    KvStore again;
    std::string v;
    check(again.open(dir, error) && again.get("k19", v) && v == std::string(64, static_cast<char>('a' + 199 % 26)) && again.get("c", v) && v == "3", "every commit is there after the folds");
}

// A damaged frame in the middle of a 100-commit log refuses to open, names the offset and later commits, never truncates log.kv, and `jage kv check` reports the same finding without changing files.
JAGE_TEST(kv, middle_frame_damage_in_a_hundred_commit_log_refuses_open_and_keeps_the_log_intact) {
    const std::string dir = fresh_dir("kv-middle-100");
    std::string error;
    std::vector<std::uint64_t> offsets;
    {
        KvStore s;
        KvOptions o;
        o.compact_log_bytes = std::uint64_t{16} << 20;
        o.sync = false;
        check(s.open(dir, error, o), "the store opens");
        for (int i = 0; i < 100; ++i) {
            offsets.push_back(s.stats().log_bytes);
            check(s.put("character/" + std::to_string(i), "save-" + std::to_string(i), error), "commit " + std::to_string(i));
        }
    }
    const std::string log_path = platform::join(dir, "log.kv");
    std::vector<std::uint8_t> log;
    check(platform::read_file(log_path, log), "read log.kv");
    const std::uint64_t off40 = offsets[40];
    log[static_cast<std::size_t>(off40 + 18)] ^= 0xFF;  // corrupt payload byte of frame 40 (sequence 41)
    check(platform::write_file(log_path, log), "write damaged log.kv");
    const std::vector<std::uint8_t> damaged_copy = log;

    KvStats vst;
    std::vector<std::string> findings;
    std::string verror;
    const bool vok = verify_store(dir, vst, findings, verror);
    std::printf("    verify_store ok=%d err='%s' findings=%zu\n", vok ? 1 : 0, verror.c_str(), findings.size());
    check(!vok && verror.find("log.kv") != std::string::npos && verror.find(std::to_string(off40)) != std::string::npos && verror.find("59") != std::string::npos,
          "verify_store reports middle damage at frame 40 offset with 59 valid commits after it");
    std::vector<std::uint8_t> after_verify;
    check(platform::read_file(log_path, after_verify) && after_verify == damaged_copy, "verify_store does not modify log.kv");

    const jage::core::Command* kv_cmd = jage::core::find_command("kv");
    check(kv_cmd != nullptr, "kv CLI command registered");
    if (kv_cmd != nullptr) {
        const std::string_view check_args[] = {"check", dir};
        const int rc = kv_cmd->fn(check_args);
        std::printf("    jage kv check rc=%d\n", rc);
        check(rc == 1, "jage kv check returns exit code 1 on middle damage");
        std::vector<std::uint8_t> after_cli;
        check(platform::read_file(log_path, after_cli) && after_cli == damaged_copy, "jage kv check does not modify log.kv");
    }

    KvStore s;
    const bool opened = s.open(dir, error);
    std::printf("    open ok=%d err='%s' keys=%llu\n", opened ? 1 : 0, error.c_str(), static_cast<unsigned long long>(opened ? s.stats().keys : 0));
    check(!opened && error.find("log.kv") != std::string::npos && error.find(std::to_string(off40)) != std::string::npos && error.find("59") != std::string::npos,
          "KvStore::open refuses middle-damaged log naming log.kv, byte offset and 59 later commits");
    std::vector<std::uint8_t> after_open;
    check(platform::read_file(log_path, after_open) && after_open == damaged_copy, "refused open leaves log.kv untouched on disk");
    (void)platform::remove_directory(dir);
}

// Tail damage (truncated or corrupted final commit with no valid commits after it) is reported by `jage kv check` without changing files and cut on open.
JAGE_TEST(kv, tail_damage_is_reported_by_check_without_modifying_files_and_cut_on_open) {
    const std::string dir = fresh_dir("kv-tail-check");
    std::string error;
    std::uint64_t off_last = 0;
    {
        KvStore s;
        KvOptions o;
        o.compact_log_bytes = std::uint64_t{16} << 20;
        o.sync = false;
        check(s.open(dir, error, o), "the store opens");
        for (int i = 0; i < 5; ++i) {
            off_last = s.stats().log_bytes;
            check(s.put("k/" + std::to_string(i), "v-" + std::to_string(i), error), "commit");
        }
    }
    const std::string log_path = platform::join(dir, "log.kv");
    std::vector<std::uint8_t> orig;
    check(platform::read_file(log_path, orig), "read log");
    // case 1: corrupted final frame (full length, bad checksum)
    std::vector<std::uint8_t> bad_tail = orig;
    bad_tail[static_cast<std::size_t>(off_last + 18)] ^= 0x55;
    check(platform::write_file(log_path, bad_tail), "write bad tail");
    KvStats vst;
    std::vector<std::string> findings;
    std::string verror;
    check(verify_store(dir, vst, findings, verror) && vst.recovered_tail_bytes == bad_tail.size() - off_last && !findings.empty() && findings[0].find(std::to_string(off_last)) != std::string::npos,
          "verify_store reports tail damage with offset");
    std::vector<std::uint8_t> after_verify;
    check(platform::read_file(log_path, after_verify) && after_verify == bad_tail, "verify_store leaves tail-damaged log untouched");
    const jage::core::Command* kv_cmd = jage::core::find_command("kv");
    if (kv_cmd != nullptr) {
        const std::string_view check_args[] = {"check", dir};
        check(kv_cmd->fn(check_args) == 0, "jage kv check reports tail damage and exits 0");
        std::vector<std::uint8_t> after_cli;
        check(platform::read_file(log_path, after_cli) && after_cli == bad_tail, "jage kv check leaves tail-damaged log untouched");
    }
    {
        KvStore s;
        std::string v;
        check(s.open(dir, error) && s.stats().keys == 4 && s.stats().recovered_tail_bytes == bad_tail.size() - off_last && s.get("k/3", v) && v == "v-3" && !s.contains("k/4"),
              "open cuts corrupted tail frame and keeps commits 0..3");
    }
    // case 2: truncated final frame
    std::vector<std::uint8_t> trunc(orig.begin(), orig.begin() + static_cast<std::ptrdiff_t>(off_last + 10));
    check(platform::write_file(log_path, trunc), "write truncated tail");
    {
        KvStore s;
        check(s.open(dir, error) && s.stats().keys == 4 && s.stats().recovered_tail_bytes == 10 && !s.contains("k/4"),
              "open cuts truncated tail frame and keeps commits 0..3");
    }
    (void)platform::remove_directory(dir);
}

// A damaged snapshot refuses to open and `jage kv check` reports the same finding without changing files.
JAGE_TEST(kv, damaged_snapshot_refuses_open_and_check_reports_it_without_modifying_files) {
    const std::string dir = fresh_dir("kv-bad-snap");
    std::string error;
    {
        KvStore s;
        check(s.open(dir, error) && s.put("hero", "ready", error) && s.compact(error), "compact creates data.kv");
    }
    const std::string snap_path = platform::join(dir, "data.kv");
    std::vector<std::uint8_t> snap;
    check(platform::read_file(snap_path, snap) && snap.size() > 32, "read data.kv");
    snap[snap.size() / 2] ^= 0xFF;
    check(platform::write_file(snap_path, snap), "write damaged data.kv");
    const std::vector<std::uint8_t> damaged_snap = snap;

    KvStats vst;
    std::vector<std::string> findings;
    std::string verror;
    check(!verify_store(dir, vst, findings, verror) && verror.find("data.kv") != std::string::npos && verror.find("checksum") != std::string::npos,
          "verify_store reports damaged snapshot");
    const jage::core::Command* kv_cmd = jage::core::find_command("kv");
    if (kv_cmd != nullptr) {
        const std::string_view check_args[] = {"check", dir};
        check(kv_cmd->fn(check_args) == 1, "jage kv check exits 1 on damaged snapshot");
    }
    KvStore s;
    check(!s.open(dir, error) && error.find("data.kv") != std::string::npos && error.find("checksum") != std::string::npos,
          "open refuses damaged snapshot naming data.kv and checksum");
    std::vector<std::uint8_t> after_all;
    check(platform::read_file(snap_path, after_all) && after_all == damaged_snap, "damaged data.kv stays untouched");
    (void)platform::remove_directory(dir);
}

// Fifteen chosen cases: damaging the first (0), middle (10) or last (19) frame across magic, length, sequence, payload and checksum never silently discards later commits.
JAGE_TEST(kv, damaging_first_middle_or_last_frame_across_all_five_modes_never_loses_later_commits_silently) {
    const std::string dir = fresh_dir("kv-damage-15");
    std::string error;
    std::vector<std::uint64_t> offsets;
    {
        KvStore s;
        KvOptions o;
        o.compact_log_bytes = std::uint64_t{16} << 20;
        o.sync = false;
        check(s.open(dir, error, o), "the store opens");
        for (int i = 0; i < 20; ++i) {
            offsets.push_back(s.stats().log_bytes);
            check(s.put("slot/" + std::to_string(i), "payload-" + std::to_string(i), error), "commit " + std::to_string(i));
        }
    }
    const std::string log_path = platform::join(dir, "log.kv");
    std::vector<std::uint8_t> orig;
    check(platform::read_file(log_path, orig), "read 20-frame log");
    offsets.push_back(orig.size());

    bool all_ok = true;
    for (const std::size_t idx : {std::size_t{0}, std::size_t{10}, std::size_t{19}}) {
        const std::uint64_t start = offsets[idx], end = offsets[idx + 1];
        // five damage modes: magic (0), length (4), sequence (8), payload (16), checksum (end-1)
        const std::uint64_t spots[5] = {start, start + 4, start + 8, start + 16, end - 1};
        for (int mode = 0; mode < 5; ++mode) {
            std::vector<std::uint8_t> mod = orig;
            mod[static_cast<std::size_t>(spots[mode])] ^= 0xA5;
            check(platform::write_file(log_path, mod), "write damaged frame");
            KvStats vst;
            std::vector<std::string> findings;
            std::string verror, oerror;
            const bool vok = verify_store(dir, vst, findings, verror);
            std::vector<std::uint8_t> after_v;
            (void)platform::read_file(log_path, after_v);
            KvStore s;
            const bool ook = s.open(dir, oerror);
            if (idx < 19) {
                std::vector<std::uint8_t> after_o;
                (void)platform::read_file(log_path, after_o);
                const std::string off_str = std::to_string(start);
                const bool ok = !vok && !ook && after_v == mod && after_o == mod &&
                                verror.find(off_str) != std::string::npos && oerror.find(off_str) != std::string::npos;
                if (!ok) {
                    std::printf("    FAIL frame %zu mode %d (off %llu): vok=%d ook=%d err='%s'\n",
                                idx, mode, static_cast<unsigned long long>(start), vok ? 1 : 0, ook ? 1 : 0, oerror.c_str());
                    all_ok = false;
                }
            } else {
                const bool ok = vok && after_v == mod && ook && s.stats().keys == 19 && s.stats().recovered_tail_bytes == end - start;
                if (!ok) {
                    std::printf("    FAIL tail frame 19 mode %d (off %llu): vok=%d ook=%d keys=%llu rec=%llu\n",
                                mode, static_cast<unsigned long long>(start), vok ? 1 : 0, ook ? 1 : 0,
                                static_cast<unsigned long long>(ook ? s.stats().keys : 0),
                                static_cast<unsigned long long>(ook ? s.stats().recovered_tail_bytes : 0));
                    all_ok = false;
                }
            }
        }
    }
    check(all_ok, "first, middle and last frame x 5 damage modes (15 cases) obey middle-refuse / tail-cut");
    (void)platform::remove_directory(dir);
}

// A record's stable id reads as the same u64 from its digits, from a number above INT64_MAX and from an older record's negative int64.
JAGE_TEST(save_migration, a_stable_id_above_int64_max_reads_in_every_written_form) {
    const auto stable = [](std::string_view value) {
        EntityRecord r;
        std::string error;
        const std::string text = std::string(R"({"format":"jage-save","version":1,"key":"k","prefab":"","stable":)") + std::string(value) + R"(,"saved":0,"build":"","components":[]})";
        return parse_record_text(text, r, error) ? r.stable : std::uint64_t{0};
    };
    const std::uint64_t as_string = stable(R"("18446744073709551615")"), as_digits = stable("18446744073709551615"), as_negative = stable("-1");
    const std::uint64_t above = stable("9223372036854775808"), above_old = stable("-9223372036854775808");
    std::printf("    stable UINT64_MAX: as a string %llu, as digits %llu, as the older negative form %llu; INT64_MAX + 1: %llu and %llu\n", static_cast<unsigned long long>(as_string),
                static_cast<unsigned long long>(as_digits), static_cast<unsigned long long>(as_negative), static_cast<unsigned long long>(above), static_cast<unsigned long long>(above_old));
    check(as_string == UINT64_MAX && as_digits == UINT64_MAX && as_negative == UINT64_MAX, "UINT64_MAX reads from its string, its digits and the older negative form");
    check(above == 9223372036854775808ull && above_old == 9223372036854775808ull, "INT64_MAX + 1 reads from its digits and the older negative form");
}

// Saves migrate forward and refuse what they cannot; the guard, a write budget, the backup and a second writer behave as the model says.
JAGE_TEST(save_migration, records_migrate_forward_and_the_save_model_holds) {
    EntityRecord r;
    std::string error;
    check(parse_record_text(R"({"format":"jage-save","version":1,"key":"character/9","prefab":"harbour.ship","stable":"0","saved":0,"build":"","components":[{"type":"HarbourCargo","v":1,"value":{"tons":7,"gold":40}},{"type":"Transform","v":1,"value":{"position":[1,2,3]}}]})", r, error), "a version 1 record parses");
    MigrationReport report;
    check(migrate_record(r, report) && report.migrated == 1, "its cargo migrates from version 1 to 2");
    check(r.components[0].version == 2 && r.components[0].value.find("goods")->as_array()[0].as_int() == 7 && r.components[0].value.find("gold")->as_int() == 40, "the tons are the first good, the gold stays");
    EntityRecord dropped;
    (void)parse_record_text(R"({"format":"jage-save","version":1,"key":"k","prefab":"","stable":"0","saved":0,"build":"","components":[{"type":"HarbourCargo","v":2,"value":{"goods":[1,0,0,0],"gold":3,"crew":12}}]})", dropped, error);
    MigrationReport rd;
    check(!migrate_record(dropped, rd) && !rd.issues.empty() && rd.issues[0].find("crew") != std::string::npos, "a field the schema lost without a migration refuses the record");
    EntityRecord newer;
    (void)parse_record_text(R"({"format":"jage-save","version":1,"key":"k","prefab":"","stable":"0","saved":0,"build":"","components":[{"type":"HarbourCargo","v":3,"value":{}}]})", newer, error);
    MigrationReport rn;
    check(!migrate_record(newer, rn), "a version newer than this build's is refused");
    EntityRecord gone;
    (void)parse_record_text(R"({"format":"jage-save","version":1,"key":"k","prefab":"","stable":"0","saved":0,"build":"","components":[{"type":"OldLantern","v":1,"value":{"lit":true}}]})", gone, error);
    MigrationReport rg;
    check(!migrate_record(gone, rg), "an unknown type refuses the record");
    retire_component("OldLantern");
    MigrationReport rr;
    check(migrate_record(gone, rr) && rr.retired == 1 && gone.components.empty(), "a retired type is dropped");
    // a type that is registered but is no component (an enum) is no component of a record: it has no size to copy defaults from
    EntityRecord stray;
    (void)parse_record_text(R"({"format":"jage-save","version":1,"key":"k","prefab":"","stable":"0","saved":0,"build":"","components":[{"type":"NetRole","v":1,"value":{}}]})", stray, error);
    MigrationReport rs;
    check(!migrate_record(stray, rs) && rs.issues.size() == 1 && rs.issues[0].find("NetRole: the type is not a component") == 0, "a registered type that is no component refuses the record");

    const std::string dir = fresh_dir("saves");
    KvStore store;
    check(store.open(dir, error), "the store opens");
    SaveOptions o;
    o.budget = WriteBudget{64, std::int64_t{32} << 20, 300, 0.75, 4};
    SaveSystem saves(store, o);
    SavePayload p;
    p.entities.push_back(r);
    p.game = Value(Object{{"chapter", Value(2)}});
    const std::uint32_t g = saves.guard().begin("loading");
    double now = 1000;
    check(saves.save(SlotId{SlotKind::Manual, 0}, p, now, error) == SaveResult::Refused && error == "loading", "a manual save is refused while guarded, with the reason");
    check(saves.autosave([&] { return std::optional<SavePayload>(p); }, "checkpoint", now, error) == SaveResult::Queued, "an autosave is queued while guarded");
    saves.guard().end(g);
    saves.tick(now, 10);
    check(!saves.queued() && !saves.info(SlotId{SlotKind::Autosave, 0}).empty, "the queued autosave runs once the guard ends");
    std::uint32_t saved = 0;
    for (int i = 0; i < 400; ++i) if (saves.autosave([&] { return std::optional<SavePayload>(p); }, "interval", now += 0.1, error) == SaveResult::Saved) ++saved;
    const double minutes = 40.0 / 60.0 + 5.0;
    check(static_cast<double>(saves.meter().writes_in_window(now)) <= 64 * 5 * 0.75 && saved < 400, "autosaves stay inside the budget's automatic share (64 writes a minute over five minutes)");
    (void)minutes;
    check(saves.save(SlotId{SlotKind::Manual, 1}, p, now, error) == SaveResult::Saved, "the player's save still fits beside them");
    check(saves.save(SlotId{SlotKind::Manual, 1}, p, now, error) == SaveResult::Saved, "and again");
    check(store.put("save/manual/1", "{damaged", error), "the current copy is damaged");
    SavePayload loaded;
    SlotInfo info;
    MigrationReport lr;
    check(saves.load(SlotId{SlotKind::Manual, 1}, loaded, info, lr, error) && info.backup && loaded.entities.size() == 1, "loading falls back to the last-good copy");
    SaveSystem other(store, o);
    check(other.save(SlotId{SlotKind::Manual, 1}, p, now, error) == SaveResult::Saved, "another writer saves the slot");
    check(saves.save(SlotId{SlotKind::Manual, 1}, p, now, error) == SaveResult::Conflict, "this writer's next save over it is a conflict");
    check(saves.resolve_conflict(SlotId{SlotKind::Manual, 1}, true, &p, now, error), "keeping this writer's save resolves it");
}

JAGE_TEST(save_model, a_slot_of_a_newer_engine_is_refused_and_never_saved_over) {
    std::string error;
    KvStore store;
    check(store.open(fresh_dir("newer-saves"), error), "the store opens");
    SaveOptions o;
    o.autosave_slots = 2;
    SaveSystem saves(store, o);
    SavePayload p;
    const SlotId slot{SlotKind::Manual, 0};
    check(saves.save(slot, p, 1000, error) == SaveResult::Saved && saves.save(slot, p, 1001, error) == SaveResult::Saved, "a slot with its last-good copy");
    const std::string newer = R"({"format":"jage-slot","version":2,"saved":5,"generation":"9","heroes":[]})";
    check(store.put(slot.key(), newer, error) && store.put(SlotId{SlotKind::Autosave, 0}.key(), newer, error), "a newer engine saved the slot and one of the ring");
    SavePayload out;
    SlotInfo info;
    MigrationReport report;
    std::string held;
    check(!saves.load(slot, out, info, report, error) && error.find("newer engine") != std::string::npos, "loading says so and does not take the older copy: " + error);
    check(saves.save(slot, p, 1002, error) == SaveResult::Refused && error.find("newer engine") != std::string::npos, "saving over it is refused: " + error);
    check(store.get(slot.key(), held) && held == newer && !saves.info(slot).compatible, "the slot stays as it is");
    const auto source = [&] { return std::optional<SavePayload>(p); };
    for (int i = 0; i < 3; ++i) check(saves.autosave(source, "checkpoint", 2000 + 1000 * i, error) == SaveResult::Saved, "the ring goes on beside it");
    check(store.get(SlotId{SlotKind::Autosave, 0}.key(), held) && held == newer, "the ring leaves the newer slot out");
    check(store.put(SlotId{SlotKind::Autosave, 1}.key(), newer, error) && saves.autosave(source, "checkpoint", 9000, error) == SaveResult::Refused, "a ring of newer slots takes none");
    EntityRecord r;
    check(!parse_record_text(R"({"format":"jage-save","version":2,"key":"k"})", r, error) && error.find("newer engine") != std::string::npos, "a newer record is refused: " + error);
}

JAGE_TEST(save_model, resolving_a_conflict_respects_the_guard_and_preserves_a_failed_choice) {
    std::string error;
    KvStore store;
    check(store.open(fresh_dir("guarded-choice"), error), "the shared store opens");
    SaveSystem first(store, {}), second(store, {});
    SavePayload p;
    p.title = "Mine";
    check(first.save({}, p, 0, error) == SaveResult::Saved, "first generation");
    SavePayload other;
    other.title = "Other";
    check(second.save({}, other, 1, error) == SaveResult::Saved, "second generation");
    const auto guard = first.guard().begin("Loading");
    check(!first.resolve_conflict({}, true, &p, 2, error) && error == "Loading", "a guard refuses keeping mine");
    first.guard().end(guard);
    check(first.info({}).title == "Other", "the other copy survives");
    check(!first.resolve_conflict({}, true, nullptr, 3, error), "a missing payload fails");
    check(first.save({}, p, 4, error) == SaveResult::Conflict, "the failed choice preserves the generation conflict");
}

// The save at a suspension is the last chance: past the automatic share it still writes from the player's budget, and an open guard queues it.
JAGE_TEST(save_model, a_suspend_save_uses_the_players_budget_and_respects_an_open_guard) {
    std::string error;
    const std::string dir = fresh_dir("suspend-saves");
    KvStore store;
    check(store.open(dir, error), "the store opens");
    SaveOptions o;
    o.budget = WriteBudget{64, std::int64_t{32} << 20, 300, 0.75, 4};
    SaveSystem saves(store, o);
    SavePayload p;
    p.game = Value(Object{{"chapter", Value(3)}});
    double now = 1000;
    const auto source = [&] { return std::optional<SavePayload>(p); };
    while (saves.autosave(source, "interval", now += 0.1, error) == SaveResult::Saved) {}
    check(saves.queued(), "interval autosaves fill the automatic share and the next one waits");
    check(saves.autosave(source, jage::persist::kSuspendTrigger, now, error) == SaveResult::Saved, "the suspend save writes from the player's share");
    const std::uint32_t g = saves.guard().begin("streaming");
    check(saves.autosave(source, jage::persist::kSuspendTrigger, now, error) == SaveResult::Queued, "an open guard queues the suspend save; the last save stands");
    saves.guard().end(g);
}

struct PersistGate { std::int32_t level = 0; };
JAGE_SCHEMA_TRAITS(PersistGate);
JAGE_COMPONENT_IMPL(PersistGate, 1) { b.internal(); b.enableable(); JAGE_FIELD(level); }

// A record keeps an enableable component's bit and the entity's shared values; a record without them writes neither key.
// A record from before its entity had a WorldPosition: the Transform it holds places the body in a flat world and names no place in a Geodetic one
JAGE_TEST(records, a_save_from_before_the_world_position_places_the_body_or_is_refused) {
    const auto old = [](std::string_view extra) {
        EntityRecord r;
        std::string error;
        check(parse_record_text(R"({"format":"jage-save","version":1,"key":"character/9","prefab":"","stable":"0","saved":0,"build":"","components":[{"type":"Transform","v":1,"value":{"position":[120.5,3,-7.25],"rotation":[0,0.6,0,0.8]}})" + std::string(extra) + "]}", r, error), "the record parses: " + error);
        return r;
    };
    for (const auto space : {jage::scene::WorldSpace::Local, jage::scene::WorldSpace::Flat}) {
        ecs::World w;
        jage::scene::set_world_space(w, space);
        const ecs::Entity e = w.create<jage::scene::Transform, jage::scene::WorldPosition>();
        MigrationReport report;
        check(apply_record(w, e, old(""), report) && stands_at(w, e, {120.5, 3, -7.25}), "the body stands where its Transform was saved");
        check(w.get_read<jage::scene::WorldPosition>(e)->rotation.y == static_cast<double>(0.6f), "and faces that way");
        const ecs::Entity later = w.create<jage::scene::Transform, jage::scene::WorldPosition>();
        check(apply_record(w, later, old(R"(,{"type":"WorldPosition","v":1,"value":{"ecef":[700000.1,3,-7.25],"rotation":[0,0,0,1]}})"), report) && w.get_read<jage::scene::WorldPosition>(later)->ecef.x == 700000.1,
              "a record that holds the doubles keeps them");
    }
    ecs::World w;
    jage::scene::set_world_space(w, jage::scene::WorldSpace::Geodetic);
    const ecs::Entity e = w.create<jage::scene::Transform, jage::scene::WorldPosition>();
    const jage::schema::Vec3d prefab{3'900'000, 600'000, 5'000'000};
    w.get<jage::scene::WorldPosition>(e)->ecef = prefab;
    MigrationReport report;
    check(!apply_record(w, e, old(""), report) && !report.issues.empty() && report.issues.back().find("WorldPosition: the save is from before this entity had one") == 0, "a Geodetic world refuses it and says why");
    check(same_place(w.get_read<jage::scene::WorldPosition>(e)->ecef, prefab), "the refused record changed no place");
    // a chunk object has a place of its own in the package: it takes everything else
    check(w.add(e, ecs::type_id<HarbourCargo>()), "the object has a hold");
    w.get<jage::scene::Transform>(e)->position = {1, 2, 3};
    report = {};
    check(apply_record(w, e, old(R"(,{"type":"HarbourCargo","v":1,"value":{"tons":5,"gold":77}})"), report, true) && report.issues.empty() && report.kept_place == 1, "asked to keep the place, the record applies");
    check(same_place(w.get_read<jage::scene::WorldPosition>(e)->ecef, prefab) && w.get_read<jage::scene::Transform>(e)->position.x == 1 && w.get_read<HarbourCargo>(e)->gold == 77, "with its values, where the object stands");
}

// The record of an entity without a WorldPosition is the same text after a load and a save, in a local and in a flat world
JAGE_TEST(records, a_record_without_a_world_position_is_saved_as_it_was) {
    const std::string saved = R"({"format":"jage-save","version":1,"key":"","prefab":"","stable":"0","saved":0,"build":"","components":[{"type":"Transform","v":1,"value":{"position":[120.5,3.0,-7.25],"rotation":[0.5,0.5,0.5,0.5],"scale":[1.0,2.0,1.0]}}]})";
    for (const auto space : {jage::scene::WorldSpace::Local, jage::scene::WorldSpace::Flat}) {
        ecs::World w;
        jage::scene::set_world_space(w, space);
        const ecs::Entity e = w.create<jage::scene::Transform>();
        EntityRecord r, again;
        std::string error, text;
        check(parse_record_text(saved, r, error), "the record parses: " + error);
        MigrationReport report;
        check(apply_record(w, e, r, report) && report.issues.empty() && report.kept_place == 0, "it applies");
        check(capture_text(w, e, EntityRecord{}, text, error) && text == saved, "it is saved as it was: " + text);
        check(capture_entity(w, e, again, error) && record_text(again) == saved, "by either writer: " + record_text(again));
    }
}

// An edit of a Transform moves the WorldPosition whose doubles win over it, or is refused where a Transform names no place
JAGE_TEST(records, a_live_edit_of_a_transform_moves_the_world_position) {
    for (const auto space : {jage::scene::WorldSpace::Flat, jage::scene::WorldSpace::Geodetic}) {
        ecs::World w;
        jage::scene::set_world_space(w, space);
        const ecs::Entity e = w.create<jage::scene::Transform, jage::scene::WorldPosition, ecs::StableId>();
        w.get<ecs::StableId>(e)->value = 77;
        Edit edit;
        edit.chunk = "quay";
        edit.stable = 77;
        edit.component = "Transform";
        edit.field = "position";
        edit.value = Value(jage::core::json::Array{Value(20.5), Value(7.0), Value(-3.0)});
        std::string error;
        const bool flat = space == jage::scene::WorldSpace::Flat;
        check(apply_edit(w, edit, error) == flat, "a Transform names a place in a flat world alone: " + error);
        check(stands_at(w, e, flat ? jage::schema::Vec3d{20.5, 7, -3} : jage::schema::Vec3d{}) && error.empty() == flat, "both components stand where the edit left the object");
        edit.field = "scale";
        edit.value = Value(jage::core::json::Array{Value(2.0), Value(2.0), Value(2.0)});
        check(apply_edit(w, edit, error) && w.get_read<jage::scene::Transform>(e)->scale.x == 2.0f, "a scale is an edit of the Transform in either");
    }
}

// A client whose origin moved since the world was loaded replays an edit at the place its author named
JAGE_TEST(records, a_live_edit_names_an_authored_place_wherever_the_origin_is) {
    for (const auto space : {jage::scene::WorldSpace::Flat, jage::scene::WorldSpace::Geodetic})
        for (const bool world_position : {false, true}) {
            ecs::World w;
            jage::scene::SceneOrigin& o = *w.get<jage::scene::SceneOrigin>(w.create<jage::scene::SceneOrigin>());
            o.space = space;
            if (space == jage::scene::WorldSpace::Geodetic) o.ecef = o.frame_ecef = jage::core::geo::to_ecef({54.5, 10.5, 0});
            o.ecef = jage::scene::to_world(o, {3000, 0, -1000});
            const jage::scene::GridFrame grid(w);
            const ecs::Entity e = w.create<jage::scene::Transform, ecs::StableId>();
            w.get<ecs::StableId>(e)->value = 77;
            if (world_position) check(w.add(e, ecs::type_id<jage::scene::WorldPosition>()), "the object takes a WorldPosition");
            check(jage::scene::move_to(w, e, grid.to_world({15, 7, 20})), "the object stands");
            const auto off = [&](ecs::Entity of, const jage::schema::Vec3d& want) {
                const jage::schema::Vec3d at = grid.from_local(w.get_read<jage::scene::Transform>(of)->position);
                return std::fabs(at.x - want.x) + std::fabs(at.y - want.y) + std::fabs(at.z - want.z);
            };
            Edit edit;
            edit.chunk = "quay";
            edit.stable = 77;
            edit.component = "Transform";
            edit.field = "position";
            edit.value = Value(jage::core::json::Array{Value(20.5), Value(7.0), Value(-3.0)});
            std::string error;
            check(apply_edit(w, edit, error) && off(e, {20.5, 7, -3}) < 2e-3, "the edit puts it where its author saw it: " + error);
            jage::schema::Vec3d stood, stands;
            check(jage::scene::place_of(w, e, stood), "it has a place");
            edit.field = "scale";
            edit.value = Value(jage::core::json::Array{Value(2.0), Value(2.0), Value(2.0)});
            check(apply_edit(w, edit, error) && jage::scene::place_of(w, e, stands) && same_place(stood, stands), "a scale moves nothing: " + error);
            Edit spawn;
            spawn.kind = EditKind::Spawn;
            spawn.chunk = "quay";
            spawn.stable = 78;
            spawn.value = Value(Object{{"components", Value(Object{{"Transform", Value(Object{{"position", Value(jage::core::json::Array{Value(1.0), Value(2.0), Value(3.0)})}})}})}});
            check(apply_edit(w, spawn, error) && off(ecs::find_stable(w, 78), {1, 2, 3}) < 2e-3, "a spawned object stands at its authored place: " + error);
        }
}

JAGE_TEST(records, enable_bits_and_shared_values_round_trip) {
    jage::ecs::World w;
    const jage::ecs::Entity e = w.create<jage::scene::Transform, PersistGate>();
    w.get<PersistGate>(e)->level = 4;
    EntityRecord plain;
    std::string error;
    check(capture_entity(w, e, plain, error), "the entity is captured");
    const std::string plain_text = record_text(plain);
    check(plain_text.find("\"enabled\"") == std::string::npos && plain_text.find("\"shared\"") == std::string::npos, "nothing off and nothing shared: neither key is written");
    constexpr std::uint64_t kBiome = jage::core::fnv1a64("PersistBiome");
    w.set_component_enabled(e, jage::ecs::type_id<PersistGate>(), false);
    w.set_shared(e, jage::ecs::SharedValue{kBiome, 0xffff'0000'0000'0007ull});
    EntityRecord r;
    check(capture_entity(w, e, r, error), "captured again");
    EntityRecord back;
    check(parse_record_text(record_text(r), back, error), "the record parses");
    jage::ecs::World other;
    const jage::ecs::Entity o = other.create<jage::scene::Transform>();
    MigrationReport report;
    check(apply_record(other, o, back, report), "the record applies");
    check(other.get_read<PersistGate>(o) != nullptr && other.get_read<PersistGate>(o)->level == 4, "the value arrives");
    check(!other.component_enabled(o, jage::ecs::type_id<PersistGate>()), "with its bit off");
    check(other.has_shared(o, kBiome) && other.shared_value(o, kBiome) == 0xffff'0000'0000'0007ull, "and the shared value, all 64 bits");
}

// The store keeps a record as one line and reads the indented form older builds wrote: a stored indented record restores the
// same values, the next write of it is one line, and jage kv get and jage save show print the indented form for a reader.
JAGE_TEST(records, a_record_is_stored_as_one_line_and_the_indented_form_still_reads) {
    jage::ecs::World w;
    const jage::ecs::Entity e = w.create<jage::scene::Transform, HarbourCargo>();
    w.get<jage::scene::Transform>(e)->position = jage::schema::Vec3{3, 0, 4};
    w.get<HarbourCargo>(e)->goods[1] = 12;
    w.get<HarbourCargo>(e)->gold = 77;
    EntityRecord r;
    std::string error;
    check(capture_entity(w, e, r, error), "the captain's body is captured: " + error);
    r.key = "character/42";
    const std::string compact = record_text(r);
    const std::string indented = jage::core::json::write(record_json(r));
    std::printf("    the test captain's record: %zu bytes stored, %zu indented\n", compact.size(), indented.size());
    check(compact.find('\n') == std::string::npos && indented.find('\n') != std::string::npos && compact.size() < indented.size(), "the stored form is one line and smaller");
    check(readable_text(compact) == indented, "a reader gets the indented form back");
    const std::string dir = fresh_dir("records-compact");
    {
        KvStore s;
        check(s.open(dir, error) && s.put("character/42", indented, error), "a store an older build wrote, with the indented form");
    }
    KvStore s;
    std::string stored;
    EntityRecord back;
    check(s.open(dir, error) && s.get("character/42", stored) && parse_record_text(stored, back, error), "the indented record reads: " + error);
    jage::ecs::World other;
    const jage::ecs::Entity o = other.create<jage::scene::Transform>();
    MigrationReport report;
    check(apply_record(other, o, back, report) && other.get_read<HarbourCargo>(o) != nullptr && other.get_read<HarbourCargo>(o)->goods[1] == 12 &&
              other.get_read<HarbourCargo>(o)->gold == 77 && other.get_read<jage::scene::Transform>(o)->position.z == 4.0f,
          "and restores the same values");
    EntityRecord again;
    check(capture_entity(other, o, again, error), "captured again");
    again.key = "character/42";
    std::string rewritten;
    check(s.put("character/42", record_text(again), error) && s.get("character/42", rewritten) && rewritten.find('\n') == std::string::npos, "the next write stores it as one line");
    s.close();
    const std::string exe = platform::executable_path();
    for (const char* op : {"kv", "save"}) {
        const std::string_view kv_args[] = {"--command", "kv", "get", dir, "character/42"};
        const std::string_view save_args[] = {"--command", "save", "show", dir, "character/42"};
        platform::ProcessResult printed;
        (void)platform::run_process(platform::ProgramClass::Engine, exe, std::string_view(op) == "kv" ? std::span<const std::string_view>(kv_args) : std::span<const std::string_view>(save_args), printed);
        check(printed.exit_code == 0 && printed.stdout_text == readable_text(rewritten) + "\n", std::string("jage ") + op + " prints the indented form");
    }
    // 50 captains of 122 hold entries each in one commit: the log grows by the frame
    std::size_t one_line = 0, indented_bytes = 0;
    KvBatch batch;
    for (int n = 0; n < 50; ++n) {
        EntityRecord c = again;
        c.key = "character/" + std::to_string(100 + n);
        jage::core::json::Array items;
        for (int i = 0; i < 122; ++i) items.emplace_back(Object{{"id", Value(std::int64_t{100000 + i * 7})}, {"count", Value(std::int64_t{i % 17})}, {"quality", Value(0.37 * i)}, {"slot", Value(std::int64_t{i})}, {"bound", Value(i % 2 == 0)}});
        c.components.push_back(ComponentRecord{"CaptainHold", 1, Value(Object{{"items", Value(std::move(items))}}), true});
        const std::string text = record_text(c);
        one_line += text.size();
        indented_bytes += jage::core::json::write(record_json(c)).size();
        batch.put(c.key, text);
    }
    KvStore big;
    check(big.open(fresh_dir("records-compact-50"), error), "a store for the commit");
    const std::uint64_t before = big.stats().log_bytes;
    check(big.commit(batch, error), "50 captains in one commit: " + error);
    std::printf("    50 captains of 122 hold entries: %zu bytes of record text (%zu indented), the commit's frame %llu bytes\n", one_line, indented_bytes,
                static_cast<unsigned long long>(big.stats().log_bytes - before));
    check(one_line < indented_bytes, "one line is smaller than indented");
}

struct FixedStringTest32Bytes {
    std::uint16_t length = 0;
    std::uint8_t bytes[30] = {};
};
struct PersistCrew {
    FixedStringTest32Bytes name;
    FixedStringTest32Bytes ranks[2];
    jage::schema::Buffer<FixedStringTest32Bytes, 4> posts;
};
JAGE_SCHEMA_TRAITS(FixedStringTest32Bytes);
JAGE_SCHEMA_TRAITS(PersistCrew);
JAGE_STRUCT_IMPL(FixedStringTest32Bytes, 1) { JAGE_FIELD(length); JAGE_FIELD(bytes); }
JAGE_COMPONENT_IMPL(PersistCrew, 1) { b.internal(); JAGE_FIELD(name); JAGE_FIELD(ranks); JAGE_FIELD(posts); }

struct FixedStringTest512Bytes {
    std::uint16_t length = 0;
    std::uint8_t bytes[510] = {};
};
struct PersistClan {
    jage::schema::Buffer<FixedStringTest32Bytes, 1> members;
    jage::schema::Buffer<FixedStringTest512Bytes, 1> posts;
    jage::schema::Buffer<std::int32_t, 1> votes;
};
JAGE_SCHEMA_TRAITS(FixedStringTest512Bytes);
JAGE_SCHEMA_TRAITS(PersistClan);
JAGE_STRUCT_IMPL(FixedStringTest512Bytes, 1) { JAGE_FIELD(length); JAGE_FIELD(bytes); }
JAGE_COMPONENT_IMPL(PersistClan, 1) { b.internal(); JAGE_FIELD(members); JAGE_FIELD(posts); JAGE_FIELD(votes); }

namespace {
void set_text(FixedStringTest32Bytes& f, std::string_view s) {
    f = FixedStringTest32Bytes{};
    f.length = static_cast<std::uint16_t>(s.size());
    std::memcpy(f.bytes, s.data(), s.size());
}
std::string text_of(const FixedStringTest32Bytes& f) { return std::string(reinterpret_cast<const char*>(f.bytes), f.length); }
}  // namespace

// A clan of 50 members, 30 posts of 120 bytes and a vote of 50: its stored record with the texts as strings against the byte form.
JAGE_TEST(records, a_clan_record_stores_its_texts_in_a_fraction_of_the_byte_form) {
    jage::ecs::World w;
    const jage::ecs::Entity e = w.create<PersistClan>();
    PersistClan& c = *w.get<PersistClan>(e);
    c.members.resize(50);
    for (std::size_t i = 0; i < 50; ++i) set_text(c.members[i], "Captain " + std::to_string(1000 + i));
    c.posts.resize(30);
    for (std::size_t i = 0; i < 30; ++i) {
        const std::string post = "Post " + std::to_string(i) + ": " + std::string(112, static_cast<char>('a' + i % 26));
        c.posts[i] = FixedStringTest512Bytes{};
        c.posts[i].length = static_cast<std::uint16_t>(post.size());
        std::memcpy(c.posts[i].bytes, post.data(), post.size());
    }
    c.votes.resize(50);
    for (std::size_t i = 0; i < 50; ++i) c.votes[i] = static_cast<std::int32_t>(i % 3);
    EntityRecord r;
    std::string error;
    check(capture_entity(w, e, r, error), "captured: " + error);
    const std::string text = record_text(r);
    const jage::schema::Type* t = jage::schema::find_type("PersistClan");
    EntityRecord bytes_form = r;
    bytes_form.components[0].value = jage::schema::to_json(*t, w.get_read<PersistClan>(e));
    const std::size_t old_size = record_text(bytes_form).size();
    std::printf("    a clan of 50 members, 30 posts of 120 bytes and 50 votes: %zu bytes stored, %zu in the byte form\n", text.size(), old_size);
    check(text.size() * 5 < old_size, "the texts store in under a fifth of the byte form");
}

// A fixed text struct is stored as its text, also inside a fixed array and a buffer, escaped and with a NUL kept; the byte form
// older builds wrote reads back equal; bytes that are no UTF-8, or a tail that is not zero, stay numbers; a longer text is refused.
JAGE_TEST(records, a_fixed_text_field_is_stored_as_its_text_and_the_byte_form_still_reads) {
    jage::ecs::World w;
    const jage::ecs::Entity e = w.create<PersistCrew>();
    PersistCrew& c = *w.get<PersistCrew>(e);
    set_text(c.name, "M\xc3\xb6we \xe6\xb5\xb7");
    set_text(c.ranks[0], "");
    set_text(c.ranks[1], std::string(30, 'q'));
    c.posts.resize(4);
    set_text(c.posts[0], "aye");
    set_text(c.posts[1], "\xff\xfe");
    const std::string odd("q\"b\\c\x01" "d\0e", 9);
    set_text(c.posts[2], odd);
    set_text(c.posts[3], "ab");
    c.posts[3].bytes[5] = 7;
    EntityRecord r;
    std::string error;
    check(capture_entity(w, e, r, error), "captured: " + error);
    const std::string text = record_text(r);
    std::printf("    %s\n", text.c_str());
    check(text.find("\"name\":\"M\xc3\xb6we \xe6\xb5\xb7\"") != std::string::npos && text.find("\"ranks\":[\"\",\"" + std::string(30, 'q') + "\"]") != std::string::npos &&
              text.find("\"aye\"") != std::string::npos,
          "the texts are JSON strings, in the array too");
    check(text.find("\"bytes\":[255,254") != std::string::npos, "bytes that are no UTF-8 keep the byte form");
    check(text.find(R"("q\"b\\c\u0001d\u0000e")") != std::string::npos, "a quote, a backslash, a control character and a NUL are escaped");
    check(text.find("\"bytes\":[97,98,0,0,0,7") != std::string::npos, "a tail that is not zero keeps the byte form");
    EntityRecord back;
    MigrationReport report;
    const jage::ecs::Entity o = w.create<PersistCrew>();
    check(parse_record_text(text, back, error) && apply_record(w, o, back, report), "the record applies");
    const PersistCrew& d = *w.get_read<PersistCrew>(o);
    check(text_of(d.name) == text_of(c.name) && text_of(d.ranks[0]).empty() && text_of(d.ranks[1]) == std::string(30, 'q') && d.posts.size() == 4 && text_of(d.posts[0]) == "aye" &&
              text_of(d.posts[1]) == "\xff\xfe" && text_of(d.posts[2]) == odd && std::memcmp(&d.posts[3], &c.posts[3], sizeof c.posts[3]) == 0,
          "every text reads back equal, the one with a tail byte for byte");
    std::string read;
    check(jage::schema::fixed_text_of(*back.components[0].value.find("name"), read) && read == text_of(c.name), "a migration reads the string form with fixed_text_of");
    std::string old = R"({"format":"jage-save","version":1,"key":"k","prefab":"","stable":"0","saved":0,"build":"","components":[{"type":"PersistCrew","v":1,"value":{"name":{"length":3,"bytes":[71,117,108)";
    for (int i = 3; i < 30; ++i) old += ",0";
    old += "]}}}]}";
    EntityRecord stored;
    MigrationReport m2;
    const jage::ecs::Entity q = w.create<PersistCrew>();
    check(parse_record_text(old, stored, error) && apply_record(w, q, stored, m2) && text_of(w.get_read<PersistCrew>(q)->name) == "Gul", "a record in the byte form reads back equal");
    check(jage::schema::fixed_text_of(*stored.components[0].value.find("name"), read) && read == "Gul", "and fixed_text_of reads the byte form");
    std::string accents;
    for (int i = 0; i < 16; ++i) accents += "\xc3\xa9";
    const std::string too_long = R"({"format":"jage-save","version":1,"key":"k","prefab":"","stable":"0","saved":0,"build":"","components":[{"type":"PersistCrew","v":1,"value":{"name":")" + accents + "\"}}]}";
    EntityRecord longer;
    MigrationReport m3;
    check(parse_record_text(too_long, longer, error) && !apply_record(w, w.create<PersistCrew>(), longer, m3), "16 characters of 2 bytes into 30 bytes are refused");
    const bool named = std::any_of(m3.issues.begin(), m3.issues.end(), [](const std::string& i) { return i.find("the text is 32 bytes, the field holds 30") != std::string::npos; });
    check(named, "by bytes, not characters: " + (m3.issues.empty() ? std::string("no issue") : m3.issues[0]));
}

struct PersistTally { std::int32_t kept = 0; std::int32_t ticks = 3; };
JAGE_SCHEMA_TRAITS(PersistTally);
JAGE_COMPONENT_IMPL(PersistTally, 1) { b.internal(); JAGE_FIELD(kept); JAGE_FIELD(ticks).not_saved(); }
struct PersistScratch { std::int32_t helm = 0; };
JAGE_SCHEMA_TRAITS(PersistScratch);
JAGE_COMPONENT_IMPL(PersistScratch, 1) { b.internal(); b.not_saved(); JAGE_FIELD(helm); }

namespace {
bool record_has(const EntityRecord& r, std::string_view type) {
    return std::any_of(r.components.begin(), r.components.end(), [&](const ComponentRecord& c) { return c.type == type; });
}
}  // namespace

// A field marked not_saved is in no record; an apply keeps the entity's value there, and a component the apply adds reads the default.
JAGE_TEST(records, a_field_kept_out_is_not_in_the_record_and_keeps_the_entitys_value) {
    jage::ecs::World w;
    const jage::ecs::Entity e = w.create<PersistTally>();
    *w.get<PersistTally>(e) = PersistTally{5, 40};
    EntityRecord r;
    std::string error;
    check(capture_entity(w, e, r, error), "the entity is captured");
    const std::string text = record_text(r);
    check(text.find("\"kept\"") != std::string::npos && text.find("\"ticks\"") == std::string::npos, "the record holds kept and no ticks");
    jage::ecs::World other;
    const jage::ecs::Entity held = other.create<PersistTally>();
    *other.get<PersistTally>(held) = PersistTally{1, 99};
    const jage::ecs::Entity bare = other.create();
    MigrationReport a, b;
    check(apply_record(other, held, r, a) && apply_record(other, bare, r, b), "the record applies to both entities");
    const PersistTally* h = other.get_read<PersistTally>(held);
    const PersistTally* n = other.get_read<PersistTally>(bare);
    check(h != nullptr && h->kept == 5 && h->ticks == 99, "an entity holding ticks 99 gets kept 5 and keeps ticks 99");
    check(n != nullptr && n->kept == 5 && n->ticks == 3, "a component the apply adds reads the type's default ticks 3");
}

// A component marked not_saved is in no record, and an apply neither adds it nor touches the entity's own.
JAGE_TEST(records, a_component_kept_out_is_never_written_and_never_added) {
    jage::ecs::World w;
    const jage::ecs::Entity e = w.create<PersistTally, PersistScratch>();
    w.get<PersistScratch>(e)->helm = 2;
    EntityRecord r;
    std::string error;
    check(capture_entity(w, e, r, error), "the entity is captured");
    check(record_has(r, "PersistTally") && !record_has(r, "PersistScratch") && record_text(r).find("PersistScratch") == std::string::npos, "the record has no PersistScratch");
    jage::ecs::World other;
    const jage::ecs::Entity fresh = other.create();
    const jage::ecs::Entity keeper = other.create<PersistScratch>();
    other.get<PersistScratch>(keeper)->helm = 7;
    MigrationReport a, b;
    check(apply_record(other, fresh, r, a) && apply_record(other, keeper, r, b), "the record applies to both entities");
    check(!other.has<PersistScratch>(fresh) && other.has<PersistTally>(fresh), "a fresh entity gets PersistTally and no PersistScratch");
    check(other.get_read<PersistScratch>(keeper) != nullptr && other.get_read<PersistScratch>(keeper)->helm == 7, "an entity that has PersistScratch keeps helm 7");
}

// A record written before the marks still holds the marked data: it migrates without an issue and without that data.
JAGE_TEST(records, an_older_record_holding_kept_out_data_migrates_without_it) {
    EntityRecord r;
    r.key = "character/1";
    r.components.push_back(ComponentRecord{"PersistTally", 1, Value(Object{{"kept", Value(5)}, {"ticks", Value(40)}}), true});
    r.components.push_back(ComponentRecord{"PersistScratch", 1, Value(Object{{"helm", Value(2)}}), true});
    EntityRecord m = r;
    MigrationReport report;
    check(migrate_record(m, report) && report.issues.empty() && report.kept_out == 2, "the record migrates with no issue, the component and the field kept out: " + std::to_string(report.kept_out));
    check(m.components.size() == 1 && m.components[0].type == "PersistTally" && m.components[0].value.find("kept") != nullptr && m.components[0].value.find("ticks") == nullptr,
          "the migrated record holds PersistTally's kept and nothing marked");
    jage::ecs::World w;
    const jage::ecs::Entity e = w.create<PersistTally>();
    w.get<PersistTally>(e)->ticks = 99;
    MigrationReport applied;
    check(apply_record(w, e, r, applied), "the older record applies");
    const PersistTally* t = w.get_read<PersistTally>(e);
    check(t != nullptr && t->kept == 5 && t->ticks == 99 && !w.has<PersistScratch>(e), "kept 5 arrives, ticks stays 99, PersistScratch is not added");
}

struct PersistMeshTag { static constexpr std::string_view name = "mesh"; };
struct PersistMatTag { static constexpr std::string_view name = "material"; };
struct PersistScriptRender {
    jage::schema::AssetRef<PersistMeshTag> mesh{};
    jage::schema::AssetRef<PersistMatTag> material{};
    jage::schema::AssetRef<PersistMatTag> project_material{};
};
JAGE_COMPONENT(PersistScriptRender, 1) {
    b.internal();
    JAGE_FIELD(mesh);
    JAGE_FIELD(material);
    JAGE_FIELD(project_material);
}

// Script-local render handles are per-process and are stripped to 0 on save while project asset ids survive.
JAGE_TEST(records, script_local_asset_ids_are_stripped_from_save_records_while_project_ids_stay) {
    jage::ecs::World writer;
    const jage::ecs::Entity e = writer.create<PersistScriptRender>();
    PersistScriptRender* r = writer.get<PersistScriptRender>(e);
    r->mesh.id = jage::core::script_local_id(11);
    r->material.id = jage::core::script_local_id(12);
    r->project_material.id = 0x0000000000001234ULL;
    EntityRecord saved;
    std::string error;
    check(capture_entity(writer, e, saved, error), "capture entity: " + error);
    const std::string text = record_text(saved);
    EntityRecord parsed;
    check(parse_record_text(text, parsed, error), "saved record parses: " + error);
    jage::ecs::World reader;
    const jage::ecs::Entity restored = reader.create<PersistScriptRender>();
    MigrationReport report;
    check(apply_record(reader, restored, parsed, report) && report.issues.empty(), "restored record applies cleanly");
    const PersistScriptRender* out = reader.get_read<PersistScriptRender>(restored);
    check(out != nullptr && out->mesh.id == 0 && out->material.id == 0 && out->project_material.id == 0x0000000000001234ULL,
          "script-local handles restore as 0 while project asset ids survive");
}

// version 1 gave the glow from 0 to 1, it is in percent now
struct PersistBeacon { float glow = 50; };
JAGE_COMPONENT(PersistBeacon, 2) { JAGE_FIELD(glow).range(0, 100); }
JAGE_MIGRATION(PersistBeacon, 1)(jage::core::json::Value& v) {
    if (const auto* old = v.find("glow")) v.set("glow", jage::core::json::Value(old->as_double() * 100));
}

// Bug: the check of a client's edit read it as the type's first version, so it refused what the edit then writes as today's.
JAGE_TEST(records, a_clients_edit_is_checked_in_the_version_it_is_written_in) {
    using jage::core::json::Object;
    jage::ecs::World w;
    const jage::ecs::Entity e = w.create<jage::ecs::StableId, PersistBeacon>();
    w.get<jage::ecs::StableId>(e)->value = 0xb1;
    const auto glow = [&](std::uint64_t stable) { const PersistBeacon* b = w.get_read<PersistBeacon>(jage::ecs::find_stable(w, stable)); return b != nullptr ? b->glow : -1.0f; };
    std::string error;
    Edit field;
    field.chunk = "Quay";
    field.stable = 0xb1;
    field.component = "PersistBeacon";
    field.field = "glow";
    field.value = Value(80.0);
    check(validate_client_edit(field, error) && apply_edit(w, field, error) && glow(0xb1) == 80.0f, "a field of today is taken: " + error);
    Edit whole = field;
    whole.field.clear();
    whole.value = Value(Object{{"glow", Value(70.0)}});
    check(validate_client_edit(whole, error) && apply_edit(w, whole, error) && glow(0xb1) == 70.0f, "a whole component of today is taken: " + error);
    Edit spawn;
    spawn.chunk = "Quay";
    spawn.stable = 0xb2;
    spawn.kind = EditKind::Spawn;
    spawn.value = Value(Object{{"components", Value(Object{{"PersistBeacon", Value(Object{{"glow", Value(60.0)}})}})}});
    check(validate_client_edit(spawn, error) && apply_edit(w, spawn, error) && glow(0xb2) == 60.0f, "a spawn with a component of today is taken: " + error);
    field.value = Value(101.0);
    check(!validate_client_edit(field, error), "a value past today's range is refused");
    whole.value = Value(Object{{"$v", Value(1)}, {"glow", Value(0.7)}});
    check(!validate_client_edit(whole, error), "a client names no version");
}

// A signed manifest of `dir` again, with the platform its identity names.
static bool sign_for_platform(const std::string& dir, std::string_view name) {
    std::string text;
    Value m;
    jage::core::json::ParseError pe;
    if (!platform::read_text(platform::join(dir, "manifest.json"), text) || !jage::core::json::parse(text, m, pe) || m.find("identity") == nullptr) return false;
    m.find("identity")->set("platform", Value(std::string(name)));
    text = jage::core::json::write(m) + "\n";
    const std::string sig = jage::build::SigningKey::development().sign_hex(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
    return platform::write_text(platform::join(dir, "manifest.json"), text) && platform::write_text(platform::join(dir, "manifest.sig"), sig + "\n");
}

// Bug: a folder of the running content that could not be read to its end was missing from what the updater compares, and nothing said so.
JAGE_TEST(updater, a_content_folder_that_cannot_be_read_to_its_end_is_named_and_updates_nothing) {
    const std::string root = fresh_dir("base-listing");
    const std::string base = platform::join(root, "base"), origin = platform::join(root, "origin"), dev = jage::build::SigningKey::development().public_hex();
    std::string error;
    check(platform::create_directories(platform::join(base, "a")) && platform::write_text(platform::join(base, "a/one.txt"), "one") && platform::write_text(platform::join(base, "a/two.txt"), "two"), "the base is written");
    const auto cut = [&](const auto& run) {
        error.clear();
        platform::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/base/a"); });
        const bool ok = run();
        platform::detail::set_listing_fault(nullptr);
        std::printf("    %s\n", error.c_str());
        return !ok && error.find("base/a to its end") != std::string::npos;
    };
    check(cut([&] { return jage::build::write_folder_manifest(base, base + "-cut", {}, 1, error); }), "a manifest of a part of the folder is refused");
    jage::build::PublishReport pub;
    check(jage::build::write_folder_manifest(base, base + "-manifest", {}, 1, error) && jage::build::publish_origin(base + "-manifest", base, dev, origin, pub, error), "release 1 is published: " + error);
    UpdaterOptions uo;
    uo.base = base;
    uo.content_root = base;
    uo.trusted_key = dev;
    uo.cache = platform::join(root, "cache");
    uo.platform = "macos";
    Updater u(uo);
    UpdatePlan plan;
    check(cut([&] { return u.check(origin, plan, error); }), "an updater over a part of the folder is refused");
    check(u.check(origin, plan, error), "the next check reads the folder again: " + error);
}

// A release mounted over a project folder lists every folder of its table: one beside a folder with files, and their parent.
JAGE_TEST(updater, a_release_mounted_over_a_project_folder_lists_its_nested_folders) {
    const std::string root = fresh_dir("mounted-folders");
    const std::string base = platform::join(root, "base"), next = platform::join(root, "next"), origin = platform::join(root, "origin");
    const std::string dev = jage::build::SigningKey::development().public_hex();
    std::string error;
    check(platform::create_directories(platform::join(base, "a/b")) && platform::create_directories(platform::join(next, "a/b")) && platform::create_directories(platform::join(next, "a/c")) &&
              platform::write_text(platform::join(base, "a/b/one.txt"), "one") && platform::write_text(platform::join(next, "a/b/one.txt"), "one") &&
              platform::write_text(platform::join(next, "a/c/two.txt"), "two"),
          "the base and its release are written");
    jage::build::PublishReport pub;
    check(jage::build::write_folder_manifest(base, base + "-manifest", {}, 1, error) && jage::build::write_folder_manifest(next, next + "-manifest", {}, 2, error) &&
              jage::build::publish_origin(next + "-manifest", next, dev, origin, pub, error),
          "release 2 is published: " + error);
    UpdaterOptions uo;
    uo.base = base;
    uo.content_root = base;
    uo.trusted_key = dev;
    uo.cache = platform::join(root, "cache");
    uo.platform = "macos";
    uo.mount = true;
    Updater u(uo);
    UpdatePlan plan;
    StagedRelease staged;
    check(u.check(origin, plan, error) && u.download(plan, error), "release 2 is downloaded: " + error);
    const auto added = platform::join(base, "a/c/two.txt");
    bool saw_next = false;
    const auto refuse = [&] {
        std::string text;
        saw_next = platform::read_text(added, text) && text == "two";
        return false;
    };
    check(!u.stage(plan, staged, error, refuse) && !staged.valid() && saw_next, "preparation reads the proposed release and can refuse it");
    check(!platform::exists(added) && !platform::exists(platform::join(uo.cache, "applied/current")), "a refused preview changes neither the mount nor the restart record");
    check(u.stage(plan, staged, error) && staged.valid(), "release 2 is staged: " + error);
    u.activate(std::move(staged));
    std::vector<platform::FileInfo> top, a;
    const bool listed = platform::list_directory(base, top) && platform::list_directory(platform::join(base, "a"), a);
    std::string names;
    for (const platform::FileInfo& f : a) names += f.name + (f.directory ? "/ " : " ");
    std::printf("    a holds: %s\n", names.c_str());
    check(listed && std::any_of(top.begin(), top.end(), [](const platform::FileInfo& f) { return f.name == "a" && f.directory; }), "the release's root lists folder a");
    check(a.size() == 2 && a[0].name == "b" && a[0].directory && a[1].name == "c" && a[1].directory, "folder a lists both of its folders, the new one included");
}

JAGE_TEST(updater, an_origin_that_does_not_answer_over_https_names_what_this_system_lacks) {
    const std::string url = "https://127.0.0.1:1/manifest.json";
    const jage::test::NoAuthorities none(platform::join(fresh_dir("no-authorities"), "absent"));
    std::vector<std::uint8_t> bytes;
    std::string error;
    check(!fetch_url(url, bytes, error) && error == "no answer from " + url + jage::assets::http::https_lack(url, 0), "the refusal names the package: " + error);
#if defined(__linux__) && !defined(__ANDROID__)
    check(error.find("install the package") != std::string::npos, "a Linux system without authorities has a package to install");
#endif
}

JAGE_TEST(updater, the_signed_platform_decides_the_store_policy_through_check_download_and_apply) {
    const std::string root = fresh_dir("signed-platform");
    const std::string base = platform::join(root, "base"), desk = platform::join(root, "desk"), next = platform::join(root, "next"), origin = platform::join(root, "origin");
    std::string error;
    check(platform::create_directories(base) && platform::create_directories(desk) && platform::create_directories(next) && platform::write_text(platform::join(base, "a.txt"), "one") &&
          platform::write_text(platform::join(desk, "a.txt"), "one") && platform::write_text(platform::join(next, "a.txt"), "two"), "the base, a desktop base and the update's folder");
    check(jage::build::write_folder_manifest(base, base, {}, 1, error) && sign_for_platform(base, "a-console"), "a port's signed base: " + error);
    check(jage::build::write_folder_manifest(desk, desk, {}, 1, error), "a desktop base signed for this host: " + error);
    const std::string next_manifest = platform::join(root, "next-manifest");
    check(jage::build::write_folder_manifest(next, next_manifest, {}, 2, error) && sign_for_platform(next_manifest, "a-console"), "the port's signed update: " + error);
    jage::build::PublishReport pub;
    check(jage::build::publish_origin(next_manifest, next, jage::build::SigningKey::development().public_hex(), origin, pub, error), "the update is published: " + error);
    platform::add_platform_data(Value(Object{{"store_patches_content", Value(Object{{"a-console", Value(true)}})}}));

    // the caller leaves the platform at this build's: the signed base names the port, whose store patches content
    UpdaterOptions uo;
    uo.base = base;
    uo.content_root = base;
    uo.trusted_key = jage::build::SigningKey::development().public_hex();
    uo.cache = platform::join(root, "cache");
    Updater port(uo);
    UpdatePlan plan;
    check(!port.check(origin, plan, error) && error.find("a-console") != std::string::npos, "check refuses by the signed base's platform: " + error);
    // a plan made without check, as a caller could: download and apply refuse it on their own
    UpdatePlan made;
    made.origin = origin;
    jage::core::json::ParseError pe;
    check(platform::read_text(platform::join(origin, "manifest.json"), made.manifest_text) && jage::core::json::parse(made.manifest_text, made.manifest, pe), "the origin's manifest");
    made.to_build = "made";
    check(platform::read_text(platform::join(origin, "manifest.sig"), made.signature), "the origin's signature");
    while (!made.signature.empty() && (made.signature.back() == '\n' || made.signature.back() == '\r')) made.signature.pop_back();
    for (const Value& f : made.manifest.find("content")->as_array()) {
        jage::core::Sha256 h;
        const std::string hex = f.find("hash")->as_string();
        for (std::size_t i = 0; i < 32 && hex.size() == 64; ++i) (void)std::from_chars(hex.data() + i * 2, hex.data() + i * 2 + 2, h.bytes[i], 16);
        made.fetch.push_back(h);
    }
    error.clear();
    check(!port.download(made, error) && error.find("a-console") != std::string::npos && !port.cache().has(made.fetch.front()), "download refuses a hand-made plan for the port: " + error);
    error.clear();
    check(!port.apply(made, error) && error.find("a-console") != std::string::npos, "apply refuses it as well: " + error);
    // the same plan with the platform taken out of its text: the signature no longer holds
    UpdatePlan stripped = made;
    stripped.manifest_text.replace(stripped.manifest_text.find("\"platform\""), 10, "\"platfxrm\"");
    (void)jage::core::json::parse(stripped.manifest_text, stripped.manifest, pe);
    error.clear();
    check(!port.download(stripped, error) && error.find("does not verify") != std::string::npos, "download refuses a plan whose text is not the signed one: " + error);
    error.clear();
    check(!port.apply(stripped, error) && error.find("does not verify") != std::string::npos, "apply refuses it as well: " + error);

    // a desktop base takes no update the port's signed manifest names
    uo.base = desk;
    uo.content_root = desk;
    uo.cache = platform::join(root, "desk-cache");
    Updater desktop(uo);
    UpdatePlan desk_plan;
    error.clear();
    check(!desktop.check(origin, desk_plan, error) && error.find("a-console") != std::string::npos, "check refuses by the signed update's platform: " + error);
    // a signed platform this program knows nothing of is refused, not taken as one whose store takes updates
    const std::string other = platform::join(root, "other"), other_origin = platform::join(root, "other-origin");
    check(jage::build::write_folder_manifest(next, other, {}, 2, error) && sign_for_platform(other, "an-unknown-port") &&
          jage::build::publish_origin(other, next, jage::build::SigningKey::development().public_hex(), other_origin, pub, error), "an update signed for an unknown platform: " + error);
    const std::string plain = platform::join(root, "plain");
    check(platform::create_directories(plain) && platform::write_text(platform::join(plain, "a.txt"), "one"), "a project folder as the base");
    uo.base = plain;
    uo.content_root = plain;
    uo.cache = platform::join(root, "plain-cache");
    Updater folder(uo);
    UpdatePlan other_plan;
    error.clear();
    check(!folder.check(other_origin, other_plan, error) && error.find("an-unknown-port is unknown") != std::string::npos, "check refuses an unknown signed platform: " + error);
    error.clear();
    check(!desktop.check(other_origin, other_plan, error) && error.find("signed for an-unknown-port") != std::string::npos, "a signed base refuses an update signed for another platform: " + error);
    check(platform::remove_directory(root), "the folder is removed");
}

// The game's version, icon and texts stand in its program, and a content patch that changes them is a content patch: the games that are out take it.
JAGE_TEST(updater, a_content_patch_takes_a_new_version_name_and_icon_and_refuses_a_new_engine_or_code) {
    namespace b = jage::build;
    const std::string dev = b::SigningKey::development().public_hex();
    struct Form { const char* platform; bool server; const char* player; };
    for (const Form& form : {Form{"windows", false, "jage-player.exe"}, Form{"windows", true, "jage-player.exe"}, Form{"linux", false, "jage-player"}, Form{"macos", true, "jage-player"}}) {
        const std::string what = std::string(form.platform) + (form.server ? " server: " : " client: ");
        const std::string root = fresh_dir("named-program"), project = platform::join(root, "project"), runtime = platform::join(root, "runtime"), module = platform::join(root, "rules.bin");
        std::string error;
        const auto player = [&](std::string_view engine) {
            const std::vector<std::uint8_t> windows = exporting_pe::engine_program(engine), other(engine.begin(), engine.end());
            return platform::write_file(platform::join(runtime, form.player), form.platform == std::string_view("windows") ? windows : other);
        };
        check(platform::create_directories(platform::join(runtime, "csharp")) && platform::write_text(platform::join(runtime, "csharp/Jage.Runtime.dll"), "runtime") && player("0.2.1+abc") && platform::write_text(module, "rules") &&
                  platform::write_text(platform::join(runtime, "runtime.json"), "{\"platform\": \"" + std::string(form.platform) + "\", \"commit\": \"" + b::engine_commit_name() + "\", \"version\": \"" + b::engine_version_name() + "\"}\n") &&
                  platform::write_text(platform::join(runtime, "runtime-notices.json"), R"({"version": 1, "platform": ")" + std::string(form.platform) + R"(", "entries": [{"name": "Fixture", "feature": "", "text": "fixture licence\n"}]})"),
              what + "a runtime");
        check(jage::scene::Project::create(project, "Tide", error) && platform::create_directories(platform::join(project, "assets")), what + error);
        const auto set = [&](std::initializer_list<std::pair<const char*, const char*>> fields) {
            jage::scene::Project p;
            bool ok = p.open(project, error);
            for (const auto& [field, value] : fields) ok = ok && b::set_app_setting(p.settings(), field, Value(value), error);
            check(ok && p.save(error), what + "the settings: " + error);
        };
        const auto build = [&](const std::string& out, std::uint64_t sequence, std::string_view text) {
            check(platform::write_text(platform::join(project, "assets/tide.txt"), text), what + "the content");
            b::BuildOptions o;
            o.project = project;
            o.platform = form.platform;
            o.server = form.server;
            o.runtime = runtime;
            o.modules = {module};
            o.out = platform::join(root, out);
            o.sequence = sequence;
            b::BuildResult r;
            const bool ok = b::testing::listed_build(o, r, error);
            check(ok, what + out + ": " + error);
            return r.executable;
        };
        set({{"version", "1.0"}});
        const std::string installed = build("out", 1, "low");
        std::vector<std::uint8_t> before, after;
        check(platform::read_file(installed, before), what + "the installed program");
        // the installed game checks, downloads and applies what `jage patch publish` wrote of the build
        const auto update = [&](const std::string& name) {
            b::PublishReport pub;
            UpdaterOptions uo;
            uo.base = platform::join(root, "out");
            uo.content_root = platform::join(root, "out/content");
            uo.trusted_key = dev;
            uo.cache = platform::join(root, name + "-cache");
            uo.platform = form.platform;
            uo.mount = false;
            const std::string origin = platform::join(root, name + "-origin");
            check(b::publish_origin(platform::join(root, name), {}, dev, origin, pub, error), what + name + " is published: " + error);
            Updater u(uo);
            UpdatePlan plan;
            std::vector<std::uint8_t> text;
            bool from_base = false;
            error.clear();
            return u.check(origin, plan, error) && u.download(plan, error) && u.apply(plan, error) && u.read("assets/tide.txt", text, from_base, error) && std::string(text.begin(), text.end()) == name;
        };
        set({{"version", "1.0.1"}});
        (void)build("newer", 2, "newer");
        check(update("newer"), what + "1.0.1 over 1.0: " + error);
        jage::assets::Image icon;
        icon.width = icon.height = 1024;
        icon.pixels.resize(std::size_t{1024} * 1024 * 4, 90);
        check(platform::write_file(platform::join(project, "icon.png"), jage::assets::encode_png(icon)), what + "an icon");
        set({{"icon", "icon.png"}, {"company_name", "Mole & Co"}, {"copyright", "2027 Mole & Co"}, {"product_name", "Alder"}});
        const std::string renamed = build("renamed", 3, "renamed");
        check(platform::file_name(renamed) != platform::file_name(installed) && update("renamed"), what + "another icon, company, copyright and name: " + error);
        // a patch is content: the installed program stays as it is
        check(platform::read_file(installed, after) && after == before && !platform::exists(platform::join(root, "out/" + std::string(platform::file_name(renamed)))), what + "the installed program is untouched");
        b::ChunkIndex a, c;
        b::PatchReport estimate;
        check(b::index_builds(platform::join(root, "out"), platform::join(root, "newer"), a, c, error) && b::estimate_patch(a, c, platform::join(root, "newer"), {}, estimate, error) && estimate.runtime == 0 && estimate.content > 0, what + "the estimate counts no runtime: " + error);
        constexpr std::string_view kRefused = "changes the engine runtime or the game code";
        check(platform::write_text(module, "other rules"), what + "another module");
        (void)build("code", 4, "code");
        check(!update("code") && error.find(kRefused) != std::string::npos, what + "other game code is refused: " + error);
        check(platform::write_text(module, "rules") && player("0.2.2+def"), what + "another engine");
        (void)build("engine", 5, "engine");
        check(!update("engine") && error.find(kRefused) != std::string::npos, what + "another engine is refused: " + error);
    }
}

// A login service in another language issues the engine's connect tokens byte for byte: golden vectors, issued here with the same inputs.
JAGE_TEST(token_parity, the_engine_issues_the_golden_tokens) {
    std::string dir;
    check(platform::get_env("JAGE_TOKEN_FIXTURES", dir) && !dir.empty(), "JAGE_TOKEN_FIXTURES names engine/persist/tests/tokens");
    auto seq = [](std::uint8_t start, auto& out) { for (std::size_t i = 0; i < out.size(); ++i) out[i] = static_cast<std::uint8_t>(start + i); };
    net::Key key{};
    seq(0x00, key);
    net::TokenSecrets secrets;
    seq(0x20, secrets.client_to_server);
    seq(0x40, secrets.server_to_client);
    seq(0xa0, secrets.nonce);
    net::Address v4 = net::Address::ipv4(10, 1, 2, 3, 7980), v6;
    v6.kind = net::Address::Kind::IPv6;
    v6.bytes = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    v6.port = 7981;
    for (const auto& [address, file] : {std::pair{v4, "connect-token-v4.b64"}, std::pair{v6, "connect-token-v6.b64"}}) {
        net::TokenRequest req;
        req.protocol_id = 0x4a41474e45540001ull;
        req.client_id = 0x1122334455667788ull;
        req.now_unix = 1'700'000'000;
        req.expire_seconds = 30;
        req.timeout_seconds = 10;
        req.servers = std::span<const net::Address>(&address, 1);
        req.key_id = 7;
        replication::write_ticket(replication::NetTicket{0x0102030405060708ull, 0x1112131415161718ull, 1}, req.user_data);
        std::array<std::uint8_t, net::kConnectTokenBytes> token{};
        std::string golden;
        check(net::issue_connect_token(key, req, secrets, token) && platform::read_text(platform::join(dir, file), golden), std::string("the token and the golden ") + file);
        while (!golden.empty() && (golden.back() == '\n' || golden.back() == '\r')) golden.pop_back();
        check(jage::core::base64_encode(token) == golden, std::string("the engine's token is the golden ") + file);
    }
}

namespace {

// Polls the store until no fold is in flight or queued.
bool folds_settle(KvStore& s) {
    for (const jage::test::HangDeadline wait; s.fold_waiting() && wait.open();) {
        s.poll_fold();
        platform::sleep_ns(1'000'000);
    }
    return !s.fold_waiting();
}

}  // namespace

namespace {

struct CaptainItem {
    std::int64_t id = 0;
    std::int32_t count = 0;
    float quality = 0;
    std::int32_t slot = 0;
    bool bound = false;
};
struct CaptainHold { jage::schema::Buffer<CaptainItem, 512> items; };

}  // namespace

JAGE_SCHEMA_TRAITS(CaptainItem);
JAGE_SCHEMA_TRAITS(CaptainHold);
JAGE_STRUCT_IMPL(CaptainItem, 1) { JAGE_FIELD(id); JAGE_FIELD(count); JAGE_FIELD(quality); JAGE_FIELD(slot); JAGE_FIELD(bound); }
JAGE_COMPONENT_IMPL(CaptainHold, 1) { b.internal(); JAGE_FIELD(items); }

struct PersistMate {
    jage::schema::EntityRef mate{};
    jage::schema::EntityRef runtime{};
};
JAGE_SCHEMA_TRAITS(PersistMate);
JAGE_COMPONENT_IMPL(PersistMate, 1) { b.internal(); JAGE_FIELD(mate); JAGE_FIELD(runtime); }

// A reference survives a migration without a world, as the stable id it was saved as.
JAGE_TEST(save_migration, a_reference_migrates_without_a_world_as_its_stable_id) {
    (void)jage::ecs::type_id<PersistMate>();
    EntityRecord pointing;
    std::string error;
    check(parse_record_text(R"({"format":"jage-save","version":1,"key":"k","prefab":"","stable":"0","saved":0,"build":"","components":[{"type":"PersistMate","v":1,"value":{"mate":"stable:77"}}]})", pointing, error), "the record reads: " + error);
    MigrationReport report;
    const bool kept = migrate_record(pointing, report) && report.kept_out == 0 && pointing.components.size() == 1 && pointing.components[0].value.find("mate") != nullptr;
    check(kept && pointing.components[0].value.find("mate")->as_string() == "stable:77", "a migration without a world keeps an entity reference as its stable id");
}

// capture_text writes record_text of capture_entity byte for byte: the test captain with every record feature, and every
// registered component type on an entity of its own.
JAGE_TEST(records, capture_text_writes_the_trees_record_text_for_every_component_type) {
    jage::ecs::World w;
    EntityRecord header;
    header.key = "character/42";
    header.prefab = "harbour \"ship\"";
    header.stable = 7;
    header.claim = 0x8000'0001;
    header.saved_utc = 1764000000;
    header.build = "b\\1";
    const auto same = [&](jage::ecs::Entity e, std::string& why) {
        EntityRecord tree = header;
        std::string direct, error;
        if (!capture_entity(w, e, tree, error) || !capture_text(w, e, header, direct, error)) { why = "a capture failed: " + error; return false; }
        const std::string want = record_text(tree);
        if (direct == want) return true;
        why = "tree   " + want.substr(0, 400) + "\n  direct " + direct.substr(0, 400);
        return false;
    };
    const jage::ecs::Entity captain = w.create<jage::scene::Transform, HarbourCargo, CaptainHold, PersistCrew, PersistTally, PersistScratch, PersistGate, PersistMate>();
    const jage::ecs::Entity mate = w.create<jage::scene::Transform>(), runtime = w.create<jage::scene::Transform>();
    (void)w.add(mate, jage::ecs::type_id<jage::ecs::StableId>());
    w.get<jage::ecs::StableId>(mate)->value = 4242;
    w.get<PersistMate>(captain)->mate = jage::schema::EntityRef{mate.id()};
    w.get<PersistMate>(captain)->runtime = jage::schema::EntityRef{runtime.id()};
    w.get<jage::scene::Transform>(captain)->position = jage::schema::Vec3{3.25f, -0.0f, 1e-7f};
    w.get<HarbourCargo>(captain)->gold = -77;
    auto& items = w.get<CaptainHold>(captain)->items;
    items.resize(473);
    for (std::size_t i = 0; i < 473; ++i) items[i] = CaptainItem{static_cast<std::int64_t>(100000 + i * 7), static_cast<std::int32_t>(i % 17), 0.37f * static_cast<float>(i), static_cast<std::int32_t>(i), i % 2 == 0};
    PersistCrew& crew = *w.get<PersistCrew>(captain);
    set_text(crew.name, "M\xc3\xb6we \"q\"\\");
    set_text(crew.ranks[0], "\xff\xfe");
    set_text(crew.ranks[1], "ab");
    crew.ranks[1].bytes[9] = 1;
    crew.posts.resize(2);
    set_text(crew.posts[0], std::string("n\0l", 3));
    w.get<PersistTally>(captain)->ticks = 99;
    w.set_component_enabled(captain, jage::ecs::type_id<PersistGate>(), false);
    w.set_shared(captain, jage::ecs::SharedValue{jage::core::fnv1a64("PersistBiome"), 0xffff'0000'0000'0007ull});
    (void)w.add(captain, jage::ecs::type_id<jage::ecs::StableId>());
    w.get<jage::ecs::StableId>(captain)->value = 0xfedc'ba98'7654'3210ull;
    std::string why, mine, error;
    check(same(captain, why), "the test captain: " + why);
    check(capture_text(w, captain, header, mine, error) && mine.find(R"("mate":"stable:4242","runtime":"")") != std::string::npos, "a reference to a stable entity is its stable id, one to a runtime entity none");
    std::size_t types = 0, differ = 0;
    for (const jage::schema::Type* t : jage::schema::types()) {
        if (!t->is_component || transient_component(t->hash)) continue;
        const jage::ecs::Entity e = w.create();
        if (!w.add(e, t->hash)) continue;
        ++types;
        if (!same(e, why)) {
            ++differ;
            std::printf("    %s differs:\n  %s\n", std::string(t->name).c_str(), why.c_str());
        }
    }
    std::printf("    %zu component types on entities of their own, %zu differ\n", types, differ);
    check(types > 50 && differ == 0, "every component type writes the tree's text: " + std::to_string(differ) + " of " + std::to_string(types) + " differ");
}

namespace {

std::vector<std::string> sorted_segment_files(const std::string& dir) {
    std::vector<platform::FileInfo> files;
    std::vector<std::string> out;
    if (!platform::list_directory(dir, files)) return out;
    for (const platform::FileInfo& f : files)
        if (!f.directory && f.name.starts_with("seg-") && f.name.ends_with(".kv")) out.push_back(f.name);
    std::sort(out.begin(), out.end());
    return out;
}

bool copy_store_dir(const std::string& from, const std::string& to) {
    (void)platform::remove_directory(to);
    if (!platform::create_directories(to)) return false;
    std::vector<platform::FileInfo> files;
    if (!platform::list_directory(from, files)) return false;
    for (const platform::FileInfo& f : files) {
        if (f.directory || f.name == "lock") continue;
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(platform::join(from, f.name), bytes)) return false;
        if (!platform::write_file(platform::join(to, f.name), bytes)) return false;
    }
    return true;
}

}  // namespace

// Incremental folds rewrite only changed data within budget, keep cold GC survivors separated from hot writes, and bound segment count.
JAGE_TEST(kv, incremental_fold_rewrites_only_changed_segments_within_budget) {
    const std::string dir = fresh_dir("kv-inc-budget");
    std::string error;
    KvOptions o;
    o.sync = false;
    o.segmented = true;
    o.compact_log_bytes = 256 << 10;
    o.target_segment_bytes = 1 << 20;
    o.fold_rewrite_budget_bytes = 2 << 20;
    o.max_segments = 24;
    KvStore s;
    check(s.open(dir, error, o), "open segmented store: " + error);
    const std::string big(64 << 10, 'c');
    {
        KvBatch seed;
        for (int i = 0; i < 200; ++i) seed.put("cold/" + std::to_string(1000 + i), big);
        for (int i = 0; i < 8; ++i) seed.put("hot/" + std::to_string(i), std::string(64 << 10, 'h'));
        check(s.commit(seed, error) && s.compact(error), "seed and initial compact: " + error);
    }
    const auto initial_segs = sorted_segment_files(dir);
    check(initial_segs.size() >= 10, "cold records split across multiple 1 MiB segments: " + std::to_string(initial_segs.size()));

    // 10 steady-state folds of the 8 hot records (~512 KiB) must never rewrite cold segments.
    for (int r = 0; r < 10; ++r) {
        KvBatch b;
        for (int i = 0; i < 8; ++i) b.put("hot/" + std::to_string(i), std::string(64 << 10, static_cast<char>('a' + (r % 26))));
        const std::uint64_t before_c = s.stats().compactions;
        check(s.commit(b, error) && s.stats().compactions > before_c, "hot fold triggered: " + error);
        check(s.stats().last_fold_written_bytes < (1 << 20), "steady-state fold wrote only hot delta: " + std::to_string(s.stats().last_fold_written_bytes));
    }
    const auto after_hot = sorted_segment_files(dir);
    std::size_t kept_cold = 0;
    for (const std::string& f : initial_segs)
        if (std::binary_search(after_hot.begin(), after_hot.end(), f)) ++kept_cold;
    check(kept_cold >= initial_segs.size() - 1, "cold segments untouched across 10 hot folds: kept=" + std::to_string(kept_cold));

    // Overwrite 60% of segment 1 so it becomes GC-eligible; its surviving cold keys must move into a cold segment never recopied by hot folds.
    const auto snap_before_gc = s.planner_snapshot();
    const std::uint64_t seg1_id = snap_before_gc.segments.front().id;
    std::vector<std::string> seg1_keys;
    for (const auto& [k, owner] : snap_before_gc.key_owner)
        if (owner == seg1_id) seg1_keys.push_back(k);
    check(seg1_keys.size() >= 10, "segment 1 holds >= 10 keys");
    const std::string survivor = seg1_keys.back();
    {
        KvBatch b;
        for (std::size_t i = 0; i < (seg1_keys.size() * 3) / 4; ++i) b.put(seg1_keys[i], std::string(64 << 10, 'u'));
        check(s.commit(b, error), "overwrite 75% of segment 1 to trigger GC: " + error);
    }
    const auto snap_after_gc = s.planner_snapshot();
    const std::uint64_t survivor_seg = snap_after_gc.key_owner.at(survivor);
    check(survivor_seg != seg1_id, "GC moved survivor to a new cold segment");
    for (int r = 0; r < 5; ++r) {
        KvBatch b;
        for (int i = 0; i < 8; ++i) b.put("hot/" + std::to_string(i), std::string(64 << 10, static_cast<char>('A' + r)));
        check(s.commit(b, error), "post-GC hot fold: " + error);
    }
    const auto snap_later = s.planner_snapshot();
    check(snap_later.key_owner.at(survivor) == survivor_seg, "GC survivor stays in its cold segment across subsequent hot folds");

    // Segment count stays bounded under sustained mid-sized churn.
    for (int r = 0; r < 60; ++r) {
        KvBatch b;
        for (int i = 0; i < 5; ++i) b.put("churn/" + std::to_string(r * 5 + i), std::string(64 << 10, 'm'));
        check(s.commit(b, error), "churn fold: " + error);
    }
    const std::uint64_t cap = std::max<std::uint64_t>(o.max_segments, s.stats().value_bytes / o.target_segment_bytes + 32);
    check(s.stats().segments <= cap + 2, "segment count bounded by effective cap: segs=" + std::to_string(s.stats().segments) + " cap=" + std::to_string(cap));
    s.close();
}

// Dropping a 0-live-entry hot segment carries every needed tombstone forward so erased keys never resurrect.
JAGE_TEST(kv, dropped_hot_segment_carries_needed_tombstones_forward) {
    const std::string dir = fresh_dir("kv-tombstone-retain");
    std::string error;
    KvOptions o;
    o.sync = false;
    o.segmented = true;
    o.compact_log_bytes = 64;
    o.small_segment_bytes = 0;
    {
        KvStore s;
        check(s.open(dir, error, o), "open: " + error);
        KvBatch b1;
        for (int i = 0; i < 12; ++i) b1.put("cold/" + std::to_string(i), std::string(128, 'c'));
        b1.put("victim", std::string(128, 'v'));
        b1.put("multi", std::string(128, '1'));
        check(s.commit(b1, error), "fold 1 puts victim and multi in cold segment");
        // Overwrite multi in segment 2, then erase both victim and multi while keeping segment 1 live.
        KvBatch b2;
        b2.put("multi", std::string(128, '2'));
        b2.put("hot/a", std::string(128, 'a'));
        check(s.commit(b2, error), "fold 2 puts multi v2 and hot/a");
        KvBatch b3;
        b3.erase("victim");
        b3.erase("multi");
        b3.put("hot/a", std::string(128, 'b'));
        check(s.commit(b3, error), "fold 3 erases victim and multi and drops segment 2");
        // Two more folds overwrite hot/a so the segment carrying the tombstones drops to 0 live entries.
        check(s.put("hot/a", std::string(128, 'c'), error) && s.put("hot/a", std::string(128, 'd'), error), "folds 4 and 5 drop older hot tombstone segments");
        s.close();
    }
    KvStore reopen;
    std::string val;
    check(reopen.open(dir, error, o), "reopen: " + error);
    check(!reopen.contains("victim") && !reopen.contains("multi"), "neither erased key resurrected after hot tombstone segments dropped");
    check(reopen.get("hot/a", val) && val == std::string(128, 'd') && reopen.contains("cold/0"), "live keys stayed intact");
}

// In-memory segment metadata matches what a fresh open computes from disk after puts, overwrites, erases, tombstones, GC and drops.
JAGE_TEST(kv, in_memory_segment_table_matches_reopen_after_folds) {
    const std::string dir = fresh_dir("kv-planner-parity");
    std::string error;
    KvOptions o;
    o.sync = false;
    o.segmented = true;
    o.compact_log_bytes = 128;
    o.target_segment_bytes = 512;
    o.small_segment_bytes = 0;
    KvStore s;
    check(s.open(dir, error, o), "open: " + error);
    for (int round = 0; round < 6; ++round) {
        KvBatch b;
        for (int i = 0; i < 6; ++i) b.put("k/" + std::to_string(round * 3 + i), std::string(80, static_cast<char>('a' + round)));
        if (round >= 1) b.erase("k/" + std::to_string((round - 1) * 3));
        if (round >= 2) b.put("k/" + std::to_string((round - 2) * 3), std::string(90, 'R'));
        check(s.commit(b, error), "round commit: " + error);
    }
    const KvStore::PlannerSnapshot in_mem = s.planner_snapshot();
    s.close();
    KvStore again;
    check(again.open(dir, error, o), "reopen: " + error);
    const KvStore::PlannerSnapshot from_disk = again.planner_snapshot();
    check(in_mem == from_disk, "in-memory segment table, owners and erased tombstone maps match reopen exactly");
}

namespace {
// Whether one of the store's files, whatever its name, holds the text.
bool files_hold(const std::string& dir, std::string_view text) {
    std::vector<platform::FileInfo> files;
    if (!platform::list_directory(dir, files)) return false;
    for (const platform::FileInfo& f : files) {
        std::string bytes;
        if (!f.directory && platform::read_text(platform::join(dir, f.name), bytes) && bytes.find(text) != std::string::npos) return true;
    }
    return false;
}

KvOptions replaced_options() {
    KvOptions o;
    o.sync = false;
    o.segmented = true;
    o.small_segment_bytes = 0;
    o.compact_log_bytes = std::uint64_t{1} << 30;
    return o;
}

// A store whose first segment holds "first-name" and whose second holds "second-name" for one key, each beside keys that live.
bool seed_replaced(const std::string& dir, std::string& error) {
    KvStore s;
    if (!s.open(dir, error, replaced_options())) return false;
    KvBatch first, second;
    for (int i = 0; i < 12; ++i) first.put("character/" + std::to_string(i), "r" + std::to_string(i) + std::string(200, 'r'));
    first.put("character/7", "first-name" + std::string(200, 'r'));
    second.put("character/7", "second-name" + std::string(200, 'r'));
    second.put("character/20", std::string(200, 's'));
    if (!s.commit(first, error) || !s.compact(error) || !s.commit(second, error)) return false;
    s.set_compact_log_bytes(1);
    const bool folded = s.put("character/21", std::string(200, 't'), error);
    s.close();
    return folded && sorted_segment_files(dir).size() == 2;
}

// After the fold: every key with its last value, and a reopen that reads the same.
bool replaced_store_stands(const std::string& dir, std::string& error) {
    KvStore s;
    std::string v;
    return s.open(dir, error, replaced_options()) && s.stats().keys == 14 && s.get("character/7", v) && v == "third" && s.get("character/3", v) && v.starts_with("r3r") &&
           s.contains("character/20") && s.contains("character/21");
}
}  // namespace

// A replace's older versions leave every file with the next fold, an asked one and a full log's; a put's stay in the segments that live.
JAGE_TEST(kv, a_replaced_value_leaves_the_files_with_the_next_fold_and_a_put_one_does_not) {
    std::string error;
    for (const bool replace : {true, false})
        for (const bool asked : {true, false}) {
            const std::string dir = fresh_dir("kv-replaced"), label = std::string(replace ? "replace" : "put") + (asked ? ", asked fold" : ", full log");
            check(seed_replaced(dir, error), label + ": two segments: " + error);
            KvStore s;
            check(s.open(dir, error, replaced_options()), label + ": open: " + error);
            KvBatch b;
            if (replace) b.replace("character/7", "third");
            else b.put("character/7", "third");
            check(s.commit(b, error) && files_hold(dir, "first-name") && files_hold(dir, "second-name"), label + ": both older versions stand before the fold: " + error);
            if (asked) check(s.fold_now(error) == FoldState::Started && folds_settle(s), label + ": the fold: " + error);
            else {
                s.set_compact_log_bytes(1);
                check(s.put("character/0", "r0" + std::string(200, 'r'), error) && folds_settle(s), label + ": the log folds: " + error);
            }
            s.close();
            check(files_hold(dir, "first-name") == !replace && files_hold(dir, "second-name") == !replace, label + ": the older versions after the fold");
            check(replaced_store_stands(dir, error), label + ": the store reads as before: " + error);
        }
}

// The demand lies in the log: a crash before the fold, and one at any of its steps, loses neither it nor a key.
JAGE_TEST(kv, a_replaced_value_leaves_the_files_after_a_crash_before_or_in_its_fold) {
    std::string error;
    {
        const std::string dir = fresh_dir("kv-replaced-crash"), snap = fresh_dir("kv-replaced-crash-before");
        check(seed_replaced(dir, error), "two segments: " + error);
        KvStore s;
        KvBatch b;
        b.replace("character/7", "third");
        check(s.open(dir, error, replaced_options()) && s.commit(b, error) && copy_store_dir(dir, snap), "the files of a crash before the fold: " + error);
        s.close();
        KvStore r;
        check(r.open(snap, error, replaced_options()) && files_hold(snap, "first-name"), "it opens with the older versions: " + error);
        r.set_compact_log_bytes(1);
        check(r.put("character/0", "r0" + std::string(200, 'r'), error) && folds_settle(r), "a later log folds: " + error);
        r.close();
        check(!files_hold(snap, "first-name") && !files_hold(snap, "second-name") && replaced_store_stands(snap, error), "no older version after that fold: " + error);
    }
    for (const FoldStep target : {FoldStep::Rotated, FoldStep::RotatedEmpty, FoldStep::SegmentsWritten, FoldStep::TableWritten, FoldStep::TableSynced, FoldStep::OldSegmentsRemoved}) {
        const std::string label = "step " + std::to_string(static_cast<int>(target)), dir = fresh_dir("kv-replaced-crash"), snap = fresh_dir("kv-replaced-crash-step");
        check(seed_replaced(dir, error), label + ": two segments: " + error);
        bool cut = false;
        KvOptions o = replaced_options();
        o.background_compaction = true;
        o.after_fold_step = [&](FoldStep at) {
            if (at != target || cut) return true;
            cut = true;
            (void)copy_store_dir(dir, snap);
            return false;
        };
        KvStore s;
        KvBatch b;
        b.replace("character/7", "third");
        check(s.open(dir, error, o) && s.commit(b, error), label + ": the replace: " + error);
        s.set_compact_log_bytes(1);
        check(s.put("character/0", "r0" + std::string(200, 'r'), error) && folds_settle(s) && cut, label + ": the fold stops there");
        s.close();
        KvStore r;
        check(r.open(snap, error, replaced_options()), label + ": the files of that crash open: " + error);
        r.close();
        check(!files_hold(snap, "first-name") && !files_hold(snap, "second-name") && replaced_store_stands(snap, error), label + ": no older version after the open: " + error);
    }
}

// On the writer a put behind a replace in one frame keeps the demand, and a batch cut to its last ops does too, also for keys short enough to lie in the string itself.
JAGE_TEST(kv_writer, a_put_behind_a_replace_keeps_its_demand) {
    KvBatch cut;
    cut.put("a", "1");
    cut.replace("a", "2");
    cut.put("b", "1");
    cut.put("a", "3");
    cut.erase("b");
    const std::uint64_t whole = cut.bytes();
    cut.keep_last();
    check(cut.size() == 2 && cut.bytes() < whole && cut.ops()[0].key == "a" && cut.ops()[0].value == "3" && cut.ops()[0].purge && cut.ops()[1].key == "b" && !cut.ops()[1].put && !cut.ops()[1].purge,
          "one op per key, the last, and the put still replaces");
    std::string error;
    const std::string dir = fresh_dir("kvw-replaced");
    check(seed_replaced(dir, error), "two segments: " + error);
    KvOptions o = replaced_options();
    o.writer = true;
    o.background_compaction = true;
    std::atomic<bool> held{true}, taken{false};
    o.before_write = [&held, &taken] { taken.store(true); for (int i = 0; i < 3000 && held.load(); ++i) platform::sleep_ns(1'000'000); };
    KvStore s;
    check(s.open(dir, error, o), "a writer store: " + error);
    KvBatch other, replace, put;
    other.put("character/21", std::string(200, 't'));
    replace.replace("character/7", "between");
    put.put("character/7", "third");
    (void)s.submit(other, {});  // the writer holds this frame, the next two share one
    for (const jage::test::HangDeadline wait; !taken.load() && wait.open();) platform::sleep_ns(1'000'000);
    (void)s.submit(replace, {});
    (void)s.submit(put, {});
    std::atomic<int> state{-1};
    s.submit_fold([&state](FoldState at, const std::string&) { state.store(static_cast<int>(at)); });
    held.store(false);
    for (const jage::test::HangDeadline wait; state.load() < 0 && wait.open();) platform::sleep_ns(1'000'000);
    for (const jage::test::HangDeadline wait; s.fold_waiting() && wait.open();) platform::sleep_ns(1'000'000);
    check(state.load() == static_cast<int>(FoldState::Started) && !s.fold_waiting(), "the fold ran");
    s.close();
    check(!files_hold(dir, "first-name") && !files_hold(dir, "second-name") && replaced_store_stands(dir, error), "no older version after it: " + error);
}

// Crash injection at every step of an incremental fold, open-time recovery (double crash), v1->v2 migration, and --format 1 downgrade loses no commit.
JAGE_TEST(kv, crash_at_every_fold_step_loses_no_commit) {
    std::string error;
    auto verify_recovery = [&](const std::string& snap_dir, const std::map<std::string, std::string>& expect, std::uint64_t expect_seq, const char* label) {
        KvStats vst;
        std::vector<std::string> findings;
        std::string verr, oerr;
        check(verify_store(snap_dir, vst, findings, verr), std::string(label) + ": verify_store passes: " + verr);
        KvStore r;
        KvOptions ro;
        ro.sync = false;
        ro.segmented = true;
        check(r.open(snap_dir, oerr, ro), std::string(label) + ": open recovers: " + oerr);
        check(r.stats().sequence == expect_seq && r.stats().keys == expect.size(),
              std::string(label) + ": sequence=" + std::to_string(r.stats().sequence) + "/" + std::to_string(expect_seq) +
                  " keys=" + std::to_string(r.stats().keys) + "/" + std::to_string(expect.size()));
        bool match = true;
        for (const auto& [k, v] : expect) {
            std::string got;
            if (!r.get(k, got) || got != v) { match = false; break; }
        }
        check(match && !platform::exists(platform::join(snap_dir, "log.prev")), std::string(label) + ": every key matches and log.prev is gone");
        r.close();
        // Second reopen confirms open-time recovery left a clean store.
        KvStore r2;
        check(r2.open(snap_dir, oerr, ro) && r2.stats().sequence == expect_seq && r2.stats().keys == expect.size(), std::string(label) + ": second reopen clean");
    };

    // 1. Incremental background fold crashed at every FoldStep, plus keys written only in log.prev and in new log.kv.
    for (const FoldStep target : {FoldStep::Rotated, FoldStep::RotatedEmpty, FoldStep::SegmentsWritten, FoldStep::TableWritten, FoldStep::TableSynced, FoldStep::OldSegmentsRemoved}) {
        const std::string dir = fresh_dir("kv-crash-step");
        const std::string snap = fresh_dir("kv-crash-snap");
        std::map<std::string, std::string> expect;
        std::uint64_t expect_seq = 0;
        {
            KvOptions o;
            o.sync = false;
            o.segmented = true;
            o.background_compaction = true;
            o.compact_log_bytes = std::uint64_t{1} << 30;
            o.small_segment_bytes = 0;
            KvStore s;
            check(s.open(dir, error, o), "seed open");
            for (int i = 0; i < 4; ++i) {
                const std::string k = "cold/" + std::to_string(i), v = std::string(100, static_cast<char>('a' + i));
                check(s.put(k, v, error), "seed put");
                expect[k] = v;
            }
            check(s.compact(error), "seed compact");
            s.close();
        }
        {
            bool snapped = false;
            KvOptions o;
            o.sync = false;
            o.segmented = true;
            o.background_compaction = true;
            o.compact_log_bytes = 64;
            o.small_segment_bytes = 0;
            o.after_fold_step = [&](FoldStep st) {
                if (st != target || snapped) return true;
                snapped = true;
                (void)copy_store_dir(dir, snap);
                if (target == FoldStep::SegmentsWritten) (void)platform::write_text(platform::join(snap, "seg-0000000099.kv.tmp-cut"), "partial");
                if (target == FoldStep::TableWritten) (void)platform::write_text(platform::join(snap, "data.kv.tmp-cut"), "partial");
                return false;  // abort at this step (e.g. failed dir sync after TableWritten keeps old segments and log.prev)
            };
            KvStore s;
            check(s.open(dir, error, o), "reopen with fault hook");
            KvBatch prev_only;
            prev_only.put("prev_only_key", std::string(120, 'P'));
            prev_only.erase("cold/0");
            check(s.commit(prev_only, error), "commit triggering fold");
            expect["prev_only_key"] = std::string(120, 'P');
            expect.erase("cold/0");
            expect_seq = s.stats().sequence;
            if (target == FoldStep::RotatedEmpty) {
                // Append a newer commit into fresh log.kv while log.prev still exists on disk.
                check(s.put("after_rotate_key", "live-in-log-kv", error), "commit after rotation");
                expect["after_rotate_key"] = "live-in-log-kv";
                expect_seq = s.stats().sequence;
                (void)copy_store_dir(dir, snap);
            }
            check(folds_settle(s), "settle");
            if (target == FoldStep::SegmentsWritten) {
                // Failed fold before table commit removes uncommitted segments from the live store dir.
                const std::vector<std::string> live_segs = sorted_segment_files(dir);
                check(live_segs.size() == 1, "uncommitted segments cleaned up after failed fold before data.kv commit");
            }
            if (target == FoldStep::TableWritten) {
                check(s.stats().failed_compactions >= 1 && platform::exists(platform::join(dir, "log.prev")), "failed step after data.kv keeps log.prev on dir");
                check(!sorted_segment_files(dir).empty(), "failed step after data.kv keeps old segments on dir");
            }
            s.close();
        }
        verify_recovery(snap, expect, expect_seq, ("step-" + std::to_string(static_cast<int>(target))).c_str());
        check(!platform::exists(platform::join(snap, "seg-0000000099.kv.tmp-cut")) && !platform::exists(platform::join(snap, "data.kv.tmp-cut")), "temp files cleaned on open");
    }

    // 1b. Directory sync failure after data.kv rename keeps old segments and log.prev untouched on dir across settle, next fold and close until sync succeeds.
    {
        const std::string dir = fresh_dir("kv-crash-dirsync-gate");
        std::vector<std::string> old_segs;
        {
            KvOptions o;
            o.sync = false;
            o.segmented = true;
            o.small_segment_bytes = 0;
            KvStore s;
            check(s.open(dir, error, o), "open dirsync seed");
            check(s.put("hot/a", std::string(120, 'a'), error) && s.compact(error), "seed old segment");
            old_segs = sorted_segment_files(dir);
            check(old_segs.size() == 1, "one old segment seeded");
            s.close();
        }
        const std::string old_seg_path = platform::join(dir, old_segs[0]);
        const std::string log_prev_path = platform::join(dir, "log.prev");
        std::atomic<bool> fail_sync{false};
        {
            KvOptions o;
            o.sync = false;
            o.segmented = true;
            o.background_compaction = true;
            o.compact_log_bytes = 64;
            o.small_segment_bytes = 0;
            o.after_fold_step = [&](FoldStep st) {
                if (st == FoldStep::TableWritten) fail_sync.store(true);
                return true;
            };
            o.before_dir_sync = [&] { return !fail_sync.load(); };
            KvStore s;
            check(s.open(dir, error, o), "reopen dirsync gate");
            // Overwrite hot/a so old_segs[0] becomes obsolete and queued in pending_unlink_ when post-table sync fails.
            check(s.put("hot/a", std::string(120, 'b'), error) && folds_settle(s), "fold with failing post-table dir sync");
            check(s.stats().failed_compactions >= 1, "failed dir sync counted");
            check(platform::exists(old_seg_path) && platform::exists(log_prev_path), "old segment and log.prev stay on dir after folds_settle");
            // A subsequent fold while dir sync still fails must not unlink old_segs[0] or log.prev via retry_pending_unlinks.
            check(s.put("hot/a", std::string(120, 'c'), error) && folds_settle(s), "second fold while dir sync still fails");
            check(platform::exists(old_seg_path) && platform::exists(log_prev_path), "old segment and log.prev stay on dir after next fold");
            s.close();
            check(platform::exists(old_seg_path) && platform::exists(log_prev_path), "old segment and log.prev stay on dir after close while dir sync fails");
        }
        // Once dir sync succeeds again, opening and folding removes old segments and log.prev cleanly.
        {
            std::atomic<bool> arm_fail{false};
            KvOptions o;
            o.sync = false;
            o.segmented = true;
            o.background_compaction = true;
            o.compact_log_bytes = 64;
            o.small_segment_bytes = 0;
            o.after_fold_step = [&](FoldStep st) {
                if (st == FoldStep::TableWritten && arm_fail.load()) fail_sync.store(true);
                return true;
            };
            o.before_dir_sync = [&] { return !fail_sync.load(); };
            fail_sync.store(false);
            KvStore s;
            std::string got;
            check(s.open(dir, error, o) && s.get("hot/a", got) && got == std::string(120, 'c'), "reopen after sync recovers keeps latest value");
            check(!platform::exists(old_seg_path) && !platform::exists(log_prev_path), "old segment and log.prev removed once dir sync succeeds");
            // Also verify retry_pending_unlinks removes a deferred segment in-process once dir sync recovers.
            const std::vector<std::string> mid_segs = sorted_segment_files(dir);
            check(!mid_segs.empty(), "active segment before second dir sync failure");
            const std::string mid_seg_path = platform::join(dir, mid_segs[0]);
            arm_fail.store(true);
            check(s.put("hot/a", std::string(120, 'd'), error) && folds_settle(s), "trigger dir sync failure while open");
            check(platform::exists(mid_seg_path) && platform::exists(log_prev_path), "mid segment kept while dir sync fails");
            arm_fail.store(false);
            fail_sync.store(false);
            check(s.compact(error), "compact succeeds once dir sync recovers");
            check(!platform::exists(mid_seg_path) && !platform::exists(log_prev_path), "deferred segment and log.prev removed once dir sync recovers");
            s.close();
        }
    }

    // 2. Partial unlink (half of old segments removed before crash) + double crash inside open-time recovery fold.
    {
        const std::string dir = fresh_dir("kv-crash-partial");
        const std::string snap = fresh_dir("kv-crash-partial-snap");
        std::map<std::string, std::string> expect;
        std::uint64_t expect_seq = 0;
        {
            KvOptions o;
            o.sync = false;
            o.segmented = true;
            o.target_segment_bytes = 200;
            o.small_segment_bytes = 0;
            KvStore s;
            check(s.open(dir, error, o), "open partial");
            for (int i = 0; i < 6; ++i) {
                const std::string k = "k/" + std::to_string(i), v = std::string(120, static_cast<char>('0' + i));
                check(s.put(k, v, error), "put");
                expect[k] = v;
            }
            check(s.compact(error), "compact into multiple segments");
            expect_seq = s.stats().sequence;
            s.close();
        }
        {
            int unlinks = 0;
            KvOptions o;
            o.sync = false;
            o.segmented = true;
            o.target_segment_bytes = 200;
            o.before_unlink = [&](std::string_view) { return ++unlinks <= 1; };
            o.after_fold_step = [&](FoldStep st) {
                if (st == FoldStep::OldSegmentsRemoved) (void)copy_store_dir(dir, snap);
                return true;
            };
            KvStore s;
            check(s.open(dir, error, o) && s.put("extra", "val", error), "open + put");
            expect["extra"] = "val";
            expect_seq = s.stats().sequence;
            (void)s.compact(error);  // fails ok because 2nd unlink blocked, leaves remaining old segments
            s.close();
        }
        verify_recovery(snap, expect, expect_seq, "partial-unlink");

        // Double crash: simulate crash inside open()'s log.prev recovery fold at SegmentsWritten and TableWritten.
        for (const FoldStep double_at : {FoldStep::SegmentsWritten, FoldStep::TableWritten}) {
            const std::string d1 = fresh_dir("kv-double-crash");
            const std::string d2 = fresh_dir("kv-double-crash-copy");
            {
                KvOptions o;
                o.sync = false;
                o.segmented = true;
                o.background_compaction = true;
                o.compact_log_bytes = 64;
                o.before_fold = [] { return false; };
                KvStore s;
                check(s.open(d1, error, o) && s.put("double_key", std::string(100, 'D'), error) && folds_settle(s), "leave log.prev");
                s.close();
            }
            {
                KvOptions o;
                o.sync = false;
                o.segmented = true;
                o.after_fold_step = [&](FoldStep st) {
                    if (st == double_at) { (void)copy_store_dir(d1, d2); return false; }
                    return true;
                };
                KvStore s;
                check(s.open(d1, error, o), "first recovery open aborts mid-fold");
                s.close();
            }
            verify_recovery(d2, {{"double_key", std::string(100, 'D')}}, 1, double_at == FoldStep::SegmentsWritten ? "double-crash-segs" : "double-crash-table");
        }
    }

    // 3. Crash during v1->v2 migration fold and during --format 1 downgrade fold.
    for (const bool downgrade : {false, true}) {
        for (const FoldStep cut : {FoldStep::SegmentsWritten, FoldStep::TableWritten}) {
            if (downgrade && cut == FoldStep::SegmentsWritten) continue;
            const std::string dir = fresh_dir(downgrade ? "kv-crash-down" : "kv-crash-mig");
            const std::string snap = fresh_dir("kv-crash-fmt-snap");
            {
                KvOptions o;
                o.sync = false;
                o.segmented = downgrade;
                KvStore s;
                check(s.open(dir, error, o) && s.put("a", "alpha", error) && s.put("b", "beta", error) && s.compact(error), "seed fmt");
                s.close();
            }
            {
                KvOptions o;
                o.sync = false;
                o.segmented = true;
                o.after_fold_step = [&](FoldStep st) {
                    if (st == cut) { (void)copy_store_dir(dir, snap); return false; }
                    return true;
                };
                KvStore s;
                check(s.open(dir, error, o), "open for fmt fold");
                (void)s.compact_format(downgrade ? 1 : 2, error);
                s.close();
            }
            verify_recovery(snap, {{"a", "alpha"}, {"b", "beta"}}, 2, downgrade ? "downgrade-crash" : "migration-crash");
        }
    }
}

// Rotation open-creates empty log.kv with one directory fsync (no temp file) and recovers cleanly if that dir sync fails.
JAGE_TEST(kv, rotation_open_creates_empty_log_and_recovers_if_dir_sync_fails_before_rotated_empty) {
    const std::string dir = fresh_dir("kv-rotate-open-create");
    const std::string snap = fresh_dir("kv-rotate-open-create-snap");
    std::string error;
    {
        KvOptions o;
        o.sync = false;
        o.segmented = true;
        KvStore s;
        check(s.open(dir, error, o) && s.put("seed/0", std::string(120, 's'), error) && s.compact(error), "seed rotate test");
        s.close();
    }
    std::atomic<bool> in_rotate{false}, saw_rotate_sync{false}, saw_rotated_empty{false};
    bool log_kv_empty_before_sync = false, log_prev_nonempty = false, no_log_tmp = true;
    {
        KvOptions o;
        o.sync = false;
        o.segmented = true;
        o.background_compaction = true;
        o.compact_log_bytes = 64;
        o.small_segment_bytes = 0;
        o.after_fold_step = [&](FoldStep st) {
            if (st == FoldStep::Rotated) in_rotate.store(true);
            if (st == FoldStep::RotatedEmpty) saw_rotated_empty.store(true);
            return true;
        };
        o.before_dir_sync = [&] {
            if (!in_rotate.exchange(false)) return true;
            saw_rotate_sync.store(true);
            platform::FileInfo li{}, pi{};
            log_kv_empty_before_sync = platform::stat(platform::join(dir, "log.kv"), li) && !li.directory && li.size == 0;
            log_prev_nonempty = platform::stat(platform::join(dir, "log.prev"), pi) && !pi.directory && pi.size > 0;
            std::vector<platform::FileInfo> entries;
            if (platform::list_directory(dir, entries)) {
                for (const platform::FileInfo& e : entries)
                    if (e.name.starts_with("log.kv.tmp-")) no_log_tmp = false;
            }
            (void)copy_store_dir(dir, snap);
            return false;
        };
        KvStore s;
        check(s.open(dir, error, o), "open rotate crash test");
        check(s.put("rot/0", std::string(120, 'R'), error), "commit triggering rotation");
        check(saw_rotate_sync.load(), "before_dir_sync ran during log rotation after open-create");
        check(!saw_rotated_empty.load(), "rotation stopped before RotatedEmpty when dir sync failed");
        check(log_kv_empty_before_sync && log_prev_nonempty && no_log_tmp, "empty log.kv open-created with no temp file while log.prev holds commits");
        check(s.stats().failed_compactions >= 1, "failed rotation dir sync counted");
        check(s.put("rot/after", "still-durable", error), "subsequent commit succeeds after failed rotation dir sync");
        s.close();
    }
    // Crash snapshot taken after open-create and before directory fsync recovers every committed key and removes log.prev.
    {
        KvOptions ro;
        ro.sync = false;
        ro.segmented = true;
        KvStore r;
        std::string v0, v1;
        check(r.open(snap, error, ro), "recover from pre-dir-sync crash snapshot: " + error);
        check(r.get("seed/0", v0) && v0 == std::string(120, 's') && r.get("rot/0", v1) && v1 == std::string(120, 'R'), "snapshot recovered every key");
        check(!platform::exists(platform::join(snap, "log.prev")), "log.prev folded and removed on reopen");
        r.close();
    }
    // Live store also recovers both pre-rotation and post-failure commits cleanly on reopen.
    {
        KvOptions ro;
        ro.sync = false;
        ro.segmented = true;
        KvStore r;
        std::string v0, v1, v2;
        check(r.open(dir, error, ro), "reopen live store after failed rotation dir sync: " + error);
        check(r.get("seed/0", v0) && v0 == std::string(120, 's') && r.get("rot/0", v1) && v1 == std::string(120, 'R') && r.get("rot/after", v2) && v2 == "still-durable", "live reopen kept every key");
        check(!platform::exists(platform::join(dir, "log.prev")), "live reopen removed log.prev");
        // Successful background fold populates last_fold_rotate_ns and last_fold_plan_ns separately in KvStats and /status.
        ro.background_compaction = true;
        ro.compact_log_bytes = 64;
        r.close();
        check(r.open(dir, error, ro) && r.put("rot/ok", std::string(120, 'K'), error) && folds_settle(r), "clean background fold after reopen");
        r.close();
        // A fold reads the clock four times; each phase gets a span of its own, so a swap or a merged span fails.
        std::atomic<std::int64_t> reads{0};
        ro.fold_clock_ns = [&] {
            constexpr std::int64_t kOffsets[4] = {0, 1000, 1100, 1110};
            const std::int64_t n = reads.fetch_add(1);
            return (n / 4) * 1'000'000 + kOffsets[n % 4];
        };
        check(r.open(dir, error, ro) && r.put("rot/clock", std::string(120, 'C'), error) && folds_settle(r), "background fold with stepping clock");
        const KvStats sc = r.stats();
        check(reads.load() % 4 == 0 && sc.last_fold_rotate_ns == 1000 && sc.last_fold_plan_ns == 10,
              "KvStats reports rotate_ns and plan_ns separately: " + std::to_string(sc.last_fold_rotate_ns) + " and " + std::to_string(sc.last_fold_plan_ns));
        r.close();
        ro.fold_clock_ns = [] { return std::int64_t{5}; };
        check(r.open(dir, error, ro) && r.put("rot/flat", std::string(120, 'F'), error) && folds_settle(r), "background fold with equal stamps");
        const KvStats sf = r.stats();
        check(sf.last_fold_rotate_ns == 0 && sf.last_fold_plan_ns == 0, "equal stamps report 0 ns for both phases");
        r.close();
    }
}

// Identical commits and synchronous fold points produce bit-for-bit identical data.kv and seg-*.kv files.
JAGE_TEST(kv, identical_commits_produce_bit_identical_segments_and_table) {
    const std::string d1 = fresh_dir("kv-det-1"), d2 = fresh_dir("kv-det-2");
    auto run_script = [&](const std::string& dir) {
        std::string error;
        KvOptions o;
        o.sync = false;
        o.segmented = true;
        o.compact_log_bytes = 128;
        o.target_segment_bytes = 384;
        o.small_segment_bytes = 0;
        KvStore s;
        check(s.open(dir, error, o), "open det: " + error);
        for (int r = 0; r < 8; ++r) {
            KvBatch b;
            for (int i = 0; i < 4; ++i) b.put("k/" + std::to_string((r * 2 + i) % 10), std::string(96, static_cast<char>('a' + r)));
            if (r == 3) b.erase("k/1");
            if (r == 5) b.erase("k/4");
            check(s.commit(b, error), "det commit: " + error);
        }
        s.close();
    };
    run_script(d1);
    run_script(d2);
    const auto f1 = sorted_segment_files(d1), f2 = sorted_segment_files(d2);
    check(!f1.empty() && f1 == f2, "identical segment file lists");
    std::vector<std::uint8_t> t1, t2;
    check(platform::read_file(platform::join(d1, "data.kv"), t1) && platform::read_file(platform::join(d2, "data.kv"), t2) && t1 == t2, "bit-identical data.kv segment table");
    bool all_same = true;
    for (const std::string& name : f1) {
        std::vector<std::uint8_t> s1, s2;
        if (!platform::read_file(platform::join(d1, name), s1) || !platform::read_file(platform::join(d2, name), s2) || s1 != s2) all_same = false;
    }
    check(all_same, "every seg-*.kv file is bit-for-bit identical");
}

// A corrupt or missing segment refuses verify_store and open without modifying files; an unlisted segment is informational in verify_store and cleaned on open.
JAGE_TEST(kv, corrupt_or_missing_segment_refuses_open_and_unlisted_is_info) {
    const std::string dir = fresh_dir("kv-bad-seg");
    std::string error;
    {
        KvOptions o;
        o.sync = false;
        o.segmented = true;
        KvStore s;
        check(s.open(dir, error, o) && s.put("hero", "ready", error) && s.compact(error), "seed v2 store");
    }
    const auto segs = sorted_segment_files(dir);
    check(segs.size() == 1, "one segment written");
    const std::string seg_path = platform::join(dir, segs[0]);

    // 1. Unlisted segment is informational in verify_store and deleted by open().
    const std::string unlisted = platform::join(dir, "seg-0000000099.kv");
    check(platform::write_text(unlisted, "orphan-from-flight"), "write unlisted segment");
    {
        KvStats vst;
        std::vector<std::string> findings;
        check(verify_store(dir, vst, findings, error) && findings.size() == 1 && findings[0].find("unlisted in data.kv") != std::string::npos,
              "verify_store reports unlisted segment as informational finding: " + (findings.empty() ? error : findings[0]));
        KvStore s;
        check(s.open(dir, error) && !platform::exists(unlisted), "open removes unlisted orphan segment: " + error);
    }

    // 2. Corrupt segment refuses verify_store and open without modifying bytes.
    std::vector<std::uint8_t> orig, bad;
    check(platform::read_file(seg_path, orig) && orig.size() > 40, "read segment");
    bad = orig;
    bad[bad.size() / 2] ^= 0xFF;
    check(platform::write_file(seg_path, bad), "write damaged segment");
    {
        KvStats vst;
        std::vector<std::string> findings;
        std::string verr, oerr;
        check(!verify_store(dir, vst, findings, verr) && verr.find(segs[0]) != std::string::npos && verr.find("checksum") != std::string::npos,
              "verify_store refuses damaged segment naming file and checksum: " + verr);
        KvStore s;
        check(!s.open(dir, oerr) && oerr.find(segs[0]) != std::string::npos && oerr.find("checksum") != std::string::npos,
              "open refuses damaged segment naming file and checksum: " + oerr);
        std::vector<std::uint8_t> after;
        check(platform::read_file(seg_path, after) && after == bad, "damaged segment stays untouched on disk");
    }

    // 3. Missing listed segment refuses verify_store and open.
    check(platform::remove_file(seg_path), "remove segment");
    {
        KvStats vst;
        std::vector<std::string> findings;
        std::string verr, oerr;
        check(!verify_store(dir, vst, findings, verr) && verr.find(segs[0]) != std::string::npos, "verify_store refuses missing segment");
        KvStore s;
        check(!s.open(dir, oerr) && oerr.find(segs[0]) != std::string::npos, "open refuses missing segment");
    }
}

// Plain stores stay JAGEKV01; segmented stores upgrade v1->v2 on first fold; `jage kv compact --format 1` produces a byte-identical JAGEKV01 data.kv.
JAGE_TEST(kv, plain_store_stays_v1_segmented_upgrades_v2_and_format_1_rolls_back) {
    const std::string dir = fresh_dir("kv-fmt-scope"), ref_v1 = fresh_dir("kv-fmt-ref-v1");
    std::string error;
    // 1. Plain store (segmented = false) writes JAGEKV01.
    {
        KvStore s;
        check(s.open(dir, error) && s.put("alpha", "one", error) && s.put("beta", "two", error) && s.compact(error), "plain store commits and compacts");
        std::vector<std::uint8_t> d;
        check(platform::read_file(platform::join(dir, "data.kv"), d) && d.size() >= 8 && std::memcmp(d.data(), "JAGEKV01", 8) == 0 && sorted_segment_files(dir).empty(),
              "plain store stays JAGEKV01 with 0 segments");
    }
    // 2. Opening the v1 store with segmented = true reads cleanly and upgrades to JAGEKV02 on first fold.
    {
        KvOptions o;
        o.sync = false;
        o.segmented = true;
        KvStore s;
        std::string v;
        check(s.open(dir, error, o) && s.get("alpha", v) && v == "one" && s.put("gamma", "three", error) && s.compact(error), "segmented open upgrades v1->v2");
        std::vector<std::uint8_t> d;
        check(platform::read_file(platform::join(dir, "data.kv"), d) && d.size() >= 8 && std::memcmp(d.data(), "JAGEKV02", 8) == 0 && !sorted_segment_files(dir).empty(),
              "upgraded store wrote JAGEKV02 and segments");
    }
    // 3. `jage kv compact <store> --format 1` converts back to JAGEKV01, byte-identical to a plain v1 store at the same sequence.
    const jage::core::Command* kv = jage::core::find_command("kv");
    check(kv != nullptr, "kv command registered");
    if (kv != nullptr) {
        const std::string_view args[] = {"compact", dir, "--format", "1"};
        check(jage::core::run_command(*kv, args) == 0, "jage kv compact --format 1 succeeds");
    }
    check(sorted_segment_files(dir).empty(), "all seg-*.kv files removed after --format 1");
    {
        KvStore ref;
        check(ref.open(ref_v1, error) && ref.put("alpha", "one", error) && ref.put("beta", "two", error) && ref.put("gamma", "three", error) && ref.compact(error), "reference plain v1 store");
    }
    std::vector<std::uint8_t> rolled, expected_v1;
    check(platform::read_file(platform::join(dir, "data.kv"), rolled) && platform::read_file(platform::join(ref_v1, "data.kv"), expected_v1) && rolled == expected_v1,
          "rolled-back --format 1 data.kv is byte-identical to a plain JAGEKV01 store");
}

// Concurrent read_store (--read-only with 3-attempt retry) reads consistent commit prefixes beside background incremental folds; every step of three folds waits for one read inside it.
JAGE_TEST(kv, read_store_reads_consistent_state_beside_incremental_folds) {
    const std::string dir = fresh_dir("kv-live-read");
    std::string error;
    constexpr int kHeldFolds = 3;
    constexpr std::size_t kSteps = static_cast<std::size_t>(FoldStep::OldSegmentsRemoved) + 1;
    std::atomic<bool> stop{false}, first_read{false};
    std::atomic<int> reads{0}, bad{0}, overlapped{0}, held_folds{0};
    std::atomic<std::uint64_t> holds{0}, hold{0}, read_in_hold{0};
    std::array<std::atomic<int>, kSteps> step_holds{};
    KvOptions o;
    o.sync = false;
    o.segmented = true;
    o.background_compaction = true;
    o.compact_log_bytes = 256;
    o.small_segment_bytes = 0;
    o.after_fold_step = [&](FoldStep step) {
        if (stop.load() || held_folds.load() >= kHeldFolds) return true;
        const std::uint64_t h = ((holds.fetch_add(1) + 1) << 3) | (static_cast<std::uint64_t>(step) + 1);
        hold.store(h);
        for (const jage::test::HangDeadline wait; read_in_hold.load() != h && !stop.load() && wait.open();) std::this_thread::yield();
        if (read_in_hold.load() == h) ++step_holds[static_cast<std::size_t>(step)];
        hold.store(0);
        if (step == FoldStep::OldSegmentsRemoved) ++held_folds;
        return true;
    };
    KvStore s;
    check(s.open(dir, error, o), "open live read store");
    std::thread reader([&] {
        while (!stop.load()) {
            std::vector<std::pair<std::string, std::string>> entries;
            std::uint64_t seq = 0;
            std::string rerr;
            bool ok = false;
            const std::uint64_t h = hold.load();
            for (int attempt = 0; attempt < 3 && !ok; ++attempt) ok = read_store(dir, "pair/", entries, seq, rerr);
            if (!ok) continue;
            ++reads;
            first_read.store(true);
            if (entries.size() == 2 && entries[0].second != entries[1].second) ++bad;
            if (h == 0 || hold.load() != h) continue;
            ++overlapped;
            read_in_hold.store(h);
        }
    });
    for (const jage::test::HangDeadline wait; !first_read.load() && wait.open();) std::this_thread::yield();
    check(first_read.load(), "the reader thread reads the store before the first commit");
    int i = 1;
    for (const jage::test::HangDeadline wait; first_read.load() && held_folds.load() < kHeldFolds && wait.open(); ++i) {
        // a held fold step takes its read before the log grows on
        while (hold.load() != 0 && wait.open()) std::this_thread::yield();
        KvBatch b;
        const std::string v = "gen-" + std::to_string(i) + "-" + std::string(80, 'x');
        b.put("pair/a", v);
        b.put("pair/b", v);
        check(s.commit(b, error), "paired commit: " + error);
    }
    stop.store(true);
    reader.join();
    std::string per_step;
    bool every_step = true;
    for (const std::atomic<int>& n : step_holds) {
        per_step += (per_step.empty() ? "" : " ") + std::to_string(n.load());
        every_step = every_step && n.load() >= kHeldFolds;
    }
    check(held_folds.load() == kHeldFolds && every_step,
          "every step of 3 folds holds until a read inside it returns: " + std::to_string(held_folds.load()) + " held folds, holds with a read per step " + per_step +
              ", " + std::to_string(overlapped.load()) + " of " + std::to_string(reads.load()) + " reads inside a hold across " + std::to_string(i - 1) + " commits");
    check(folds_settle(s) && bad.load() == 0 && reads.load() >= 1,
          "live read_store saw 0 torn pairs across " + std::to_string(reads.load()) + " reads");
}

namespace jage::persist::test_detail {
void clear_temp_dirs() {
    std::lock_guard<std::mutex> lock(fresh_dir_mutex());
    fresh_dirs().clear();
}
}  // namespace jage::persist::test_detail

struct JournalCrateV1 {
    std::int32_t tons = 0;
    std::int32_t gold = 0;
    std::int32_t pad[3]{};
};
struct JournalCrateV2 {
    std::int32_t goods[4]{};
    std::int32_t gold = 0;
};
static_assert(sizeof(JournalCrateV1) == sizeof(JournalCrateV2) && alignof(JournalCrateV1) == alignof(JournalCrateV2));

jage::schema::Type make_journal_crate_v1() {
    static const JournalCrateV1 def{};
    jage::schema::Type t;
    t.name = "JournalCrate";
    t.hash = jage::core::fnv1a64(t.name);
    t.version = 1;
    t.size = sizeof(JournalCrateV1);
    t.align = alignof(JournalCrateV1);
    t.trivial = true;
    t.is_component = true;
    t.internal = true;
    t.defaults = &def;
    jage::schema::Field f1;
    f1.name = "tons";
    f1.kind = jage::schema::Kind::I32;
    f1.offset = offsetof(JournalCrateV1, tons);
    f1.size = sizeof(std::int32_t);
    jage::schema::Field f2;
    f2.name = "gold";
    f2.kind = jage::schema::Kind::I32;
    f2.offset = offsetof(JournalCrateV1, gold);
    f2.size = sizeof(std::int32_t);
    t.fields = {f1, f2};
    return t;
}

jage::schema::Type make_journal_crate_v2() {
    static const JournalCrateV2 def{};
    jage::schema::Type t;
    t.name = "JournalCrate";
    t.hash = jage::core::fnv1a64(t.name);
    t.version = 2;
    t.size = sizeof(JournalCrateV2);
    t.align = alignof(JournalCrateV2);
    t.trivial = true;
    t.is_component = true;
    t.internal = true;
    t.defaults = &def;
    jage::schema::Field f1;
    f1.name = "goods";
    f1.kind = jage::schema::Kind::I32;
    f1.offset = offsetof(JournalCrateV2, goods);
    f1.size = sizeof(std::int32_t);
    f1.count = 4;
    jage::schema::Field f2;
    f2.name = "gold";
    f2.kind = jage::schema::Kind::I32;
    f2.offset = offsetof(JournalCrateV2, gold);
    f2.size = sizeof(std::int32_t);
    t.fields = {f1, f2};
    return t;
}

JAGE_TEST(records, a_stored_edit_migrates_with_its_component_version) {
    const std::string root = fresh_dir("journal-ver");
    const std::string proj_dir = platform::join(root, "project");
    const std::string store_dir = platform::join(root, "store");
    (void)platform::create_directories(platform::join(proj_dir, "scenes/Quay/objects"));
    (void)platform::write_text(
        platform::join(proj_dir, "project.json"),
        R"({"format":"jage-project","version":1,"name":"CrateHarbour","documents":[{"name":"Quay","kind":"scene","path":"scenes/Quay","boot":false,"persistent":false}],"settings":{},"profiles":[]})");
    (void)platform::write_text(
        platform::join(proj_dir, "scenes/Quay/scene.json"),
        R"({"format":"jage-scene","version":1,"name":"Quay","kind":"scene","singletons":{},"objects":["aaaaab","aaaaac","aaaaad"],"next_id":5})");
    (void)platform::write_text(
        platform::join(proj_dir, "scenes/Quay/objects/aaaaab.json"),
        R"({"id":"aaaaab","stable":"00000000000000a1","name":"CrateA","components":{"JournalCrate":{"tons":1,"gold":10}},"children":[]})");
    (void)platform::write_text(
        platform::join(proj_dir, "scenes/Quay/objects/aaaaac.json"),
        R"({"id":"aaaaac","stable":"00000000000000a2","name":"CrateB","components":{"JournalCrate":{"tons":2,"gold":55}},"children":[]})");
    (void)platform::write_text(
        platform::join(proj_dir, "scenes/Quay/objects/aaaaad.json"),
        R"({"id":"aaaaad","stable":"00000000000000a3","name":"CrateC","components":{"JournalCrate":{"tons":3,"gold":60}},"children":[]})");

    // Step 1: Register JournalCrate at version 1 and store whole-component, field, and spawn edits via LiveWorld::edit.
    jage::schema::register_type(make_journal_crate_v1());
    const std::uint64_t crate_hash = jage::core::fnv1a64("JournalCrate");
    std::uint64_t spawned_stable = 0;
    {
        std::string error;
        KvStore store;
        check(store.open(store_dir, error), "open v1 store: " + error);
        jage::scene::Project proj;
        check(proj.open(proj_dir, error), "open v1 project: " + error);
        ecs::World w;
        LiveWorld live(w, std::move(proj), &store);
        check(live.load("Quay", error), "load v1 chunk: " + error);

        // Whole component set at v1.
        Edit set_whole;
        set_whole.chunk = "Quay";
        set_whole.stable = 0xa1;
        set_whole.kind = EditKind::Set;
        set_whole.component = "JournalCrate";
        set_whole.value = Value(Object{{"tons", Value(7)}, {"gold", Value(40)}});
        check(live.edit(set_whole, error), "store v1 whole-component set: " + error);
        check(set_whole.value.find("$v") != nullptr && set_whole.value.find("$v")->as_int() == 1, "whole set stamped $v=1");

        // Single field set of migrated field ("tons") and preserved field ("gold") at v1.
        Edit set_tons;
        set_tons.chunk = "Quay";
        set_tons.stable = 0xa2;
        set_tons.kind = EditKind::Set;
        set_tons.component = "JournalCrate";
        set_tons.field = "tons";
        set_tons.value = Value(11);
        check(live.edit(set_tons, error), "store v1 field set tons: " + error);
        check(set_tons.component_version == 1, "field set stamped component_version=1");

        Edit set_gold;
        set_gold.chunk = "Quay";
        set_gold.stable = 0xa2;
        set_gold.kind = EditKind::Set;
        set_gold.component = "JournalCrate";
        set_gold.field = "gold";
        set_gold.value = Value(99);
        check(live.edit(set_gold, error), "store v1 field set gold: " + error);
        check(set_gold.component_version == 1, "unchanged field set stamped component_version=1");

        // Spawn at v1.
        Edit spawn;
        spawn.chunk = "Quay";
        spawn.kind = EditKind::Spawn;
        spawn.value = Value(Object{{"components", Value(Object{{"JournalCrate", Value(Object{{"tons", Value(13)}, {"gold", Value(90)}})}})}});
        check(live.edit(spawn, error), "store v1 spawn: " + error);
        spawned_stable = spawn.stable;
        check(spawned_stable != 0, "spawn got stable id");
        const Value* sp_comp = spawn.value.find("components")->find("JournalCrate");
        check(sp_comp != nullptr && sp_comp->find("$v") != nullptr && sp_comp->find("$v")->as_int() == 1, "spawn component stamped $v=1");

        // Client edits carrying $v or component_version are refused.
        Edit bad_client_v;
        bad_client_v.chunk = "Quay";
        bad_client_v.stable = 0xa1;
        bad_client_v.kind = EditKind::Set;
        bad_client_v.component = "Transform";
        bad_client_v.value = Value(Object{{"$v", Value(1)}, {"position", Value(Array{Value(0.0), Value(1.0), Value(0.0)})}});
        check(!validate_client_edit(bad_client_v, error), "client edit with $v refused");
        Edit bad_client_cv;
        bad_client_cv.chunk = "Quay";
        bad_client_cv.stable = 0xa1;
        bad_client_cv.kind = EditKind::Set;
        bad_client_cv.component = "Transform";
        bad_client_cv.field = "position";
        bad_client_cv.component_version = 1;
        bad_client_cv.value = Value(Array{Value(0.0), Value(1.0), Value(0.0)});
        check(!validate_client_edit(bad_client_cv, error), "client edit with component_version refused");
        Edit bad_client_spawn;
        bad_client_spawn.chunk = "Quay";
        bad_client_spawn.kind = EditKind::Spawn;
        bad_client_spawn.value = Value(Object{{"components", Value(Object{{"Transform", Value(Object{{"$v", Value(1)}, {"position", Value(Array{Value(0.0), Value(0.0), Value(0.0)})}})}})}});
        check(!validate_client_edit(bad_client_spawn, error), "client spawn with $v refused");
    }

    // Step 2: Upgrade JournalCrate to version 2, append legacy unstamped v2 edits directly, and reload the chunk.
    jage::schema::register_type(make_journal_crate_v2());
    jage::schema::register_migration("JournalCrate", 1, [](jage::core::json::Value& o) {
        const jage::core::json::Value* tons = o.find("tons");
        const std::int64_t val = tons != nullptr ? tons->as_int() : 0;
        o.erase("tons");
        o.set("goods", jage::core::json::Value(jage::core::json::Array{
            jage::core::json::Value(val), jage::core::json::Value(0), jage::core::json::Value(0), jage::core::json::Value(0)}));
    });
    {
        std::string error;
        KvStore store;
        check(store.open(store_dir, error), "reopen store at v2: " + error);
        // Legacy unstamped whole-component and field edits written directly to the journal stay readable as v2.
        Journal j(store);
        Edit legacy_whole;
        legacy_whole.chunk = "Quay";
        legacy_whole.stable = 0xa3;
        legacy_whole.kind = EditKind::Set;
        legacy_whole.component = "JournalCrate";
        legacy_whole.value = Value(Object{{"goods", Value(Array{Value(4), Value(5), Value(0), Value(0)})}, {"gold", Value(88)}});
        check(j.append(legacy_whole, error), "append legacy unstamped whole edit: " + error);
        Edit legacy_field;
        legacy_field.chunk = "Quay";
        legacy_field.stable = 0xa3;
        legacy_field.kind = EditKind::Set;
        legacy_field.component = "JournalCrate";
        legacy_field.field = "gold";
        legacy_field.value = Value(123);
        check(j.append(legacy_field, error), "append legacy unstamped field edit: " + error);

        jage::scene::Project proj;
        check(proj.open(proj_dir, error), "open v2 project: " + error);
        ecs::World w;
        LiveWorld live(w, std::move(proj), &store);
        check(live.load("Quay", error), "load chunk at v2: " + error);

        const auto read_crate = [&](std::uint64_t stable) -> const JournalCrateV2* {
            const ecs::Entity e = ecs::find_stable(w, stable);
            if (!w.alive(e) || !w.has(e, crate_hash)) return nullptr;
            return static_cast<const JournalCrateV2*>(w.get_read(e, crate_hash));
        };
        const JournalCrateV2* a = read_crate(0xa1);
        check(a != nullptr && a->goods[0] == 7 && a->goods[1] == 0 && a->gold == 40,
              "v1 whole-component set migrated to v2 goods[0]=7 gold=40");
        const JournalCrateV2* b = read_crate(0xa2);
        check(b != nullptr && b->goods[0] == 11 && b->goods[1] == 0 && b->gold == 99,
              "v1 field sets migrated tons->goods[0]=11 and preserved gold=99");
        const JournalCrateV2* sp = read_crate(spawned_stable);
        check(sp != nullptr && sp->goods[0] == 13 && sp->goods[1] == 0 && sp->gold == 90,
              "v1 spawn migrated to v2 goods[0]=13 gold=90");
        const JournalCrateV2* c = read_crate(0xa3);
        check(c != nullptr && c->goods[0] == 4 && c->goods[1] == 5 && c->gold == 123,
              "legacy unstamped edits stayed readable as v2 goods=[4,5,0,0] gold=123");
    }
}

struct JournalMountV2 {
    float angle = 0.0f;
    std::int32_t pitch = 0;
    std::int32_t keep = 0;
};
struct JournalTurretV2 {
    std::int32_t energy = 0;
    JournalMountV2 mount{};
};
struct JournalBox {
    std::int32_t x = 0;
    std::int32_t y = 0;
};
struct JournalPoseV2 {
    jage::schema::Vec3 position{};
    JournalBox box{};
};

jage::schema::Type make_journal_mount(std::uint32_t version) {
    static const JournalMountV2 def{};
    jage::schema::Type t;
    t.name = "JournalMount";
    t.hash = jage::core::fnv1a64(t.name);
    t.version = version;
    t.size = sizeof(JournalMountV2);
    t.align = alignof(JournalMountV2);
    t.trivial = true;
    t.is_component = false;
    t.internal = true;
    t.defaults = &def;
    jage::schema::Field f1;
    f1.name = "angle";
    f1.kind = jage::schema::Kind::F32;
    f1.offset = offsetof(JournalMountV2, angle);
    f1.size = sizeof(float);
    jage::schema::Field f2;
    f2.name = version == 1 ? "old_pitch" : "pitch";
    f2.kind = jage::schema::Kind::I32;
    f2.offset = offsetof(JournalMountV2, pitch);
    f2.size = sizeof(std::int32_t);
    jage::schema::Field f3;
    f3.name = "keep";
    f3.kind = jage::schema::Kind::I32;
    f3.offset = offsetof(JournalMountV2, keep);
    f3.size = sizeof(std::int32_t);
    t.fields = {f1, f2, f3};
    return t;
}

jage::schema::Type make_journal_turret(std::uint32_t version) {
    static const JournalTurretV2 def{};
    jage::schema::Type t;
    t.name = "JournalTurret";
    t.hash = jage::core::fnv1a64(t.name);
    t.version = version;
    t.size = sizeof(JournalTurretV2);
    t.align = alignof(JournalTurretV2);
    t.trivial = true;
    t.is_component = true;
    t.internal = true;
    t.defaults = &def;
    jage::schema::Field f1;
    f1.name = version == 1 ? "power" : "energy";
    f1.kind = jage::schema::Kind::I32;
    f1.offset = offsetof(JournalTurretV2, energy);
    f1.size = sizeof(std::int32_t);
    jage::schema::Field f2;
    f2.name = "mount";
    f2.kind = jage::schema::Kind::Struct;
    f2.type = jage::core::fnv1a64("JournalMount");
    f2.offset = offsetof(JournalTurretV2, mount);
    f2.size = sizeof(JournalMountV2);
    t.fields = {f1, f2};
    return t;
}

jage::schema::Type make_journal_box() {
    static const JournalBox def{};
    jage::schema::Type t;
    t.name = "JournalBox";
    t.hash = jage::core::fnv1a64(t.name);
    t.version = 1;
    t.size = sizeof(JournalBox);
    t.align = alignof(JournalBox);
    t.trivial = true;
    t.is_component = false;
    t.internal = true;
    t.defaults = &def;
    jage::schema::Field fx;
    fx.name = "x";
    fx.kind = jage::schema::Kind::I32;
    fx.offset = offsetof(JournalBox, x);
    fx.size = sizeof(std::int32_t);
    jage::schema::Field fy;
    fy.name = "y";
    fy.kind = jage::schema::Kind::I32;
    fy.offset = offsetof(JournalBox, y);
    fy.size = sizeof(std::int32_t);
    t.fields = {fx, fy};
    return t;
}

jage::schema::Type make_journal_pose_v2() {
    static const JournalPoseV2 def{};
    jage::schema::Type t;
    t.name = "JournalPose";
    t.hash = jage::core::fnv1a64(t.name);
    t.version = 2;
    t.size = sizeof(JournalPoseV2);
    t.align = alignof(JournalPoseV2);
    t.trivial = true;
    t.is_component = true;
    t.internal = true;
    t.defaults = &def;
    jage::schema::Field fp;
    fp.name = "position";
    fp.kind = jage::schema::Kind::Vec3;
    fp.offset = offsetof(JournalPoseV2, position);
    fp.size = sizeof(jage::schema::Vec3);
    jage::schema::Field fb;
    fb.name = "box";
    fb.kind = jage::schema::Kind::Struct;
    fb.type = jage::core::fnv1a64("JournalBox");
    fb.offset = offsetof(JournalPoseV2, box);
    fb.size = sizeof(JournalBox);
    t.fields = {fp, fb};
    return t;
}

// Nested struct field edits climb their struct's ladder, list/struct edits equal to migration defaults apply, and dropped plain fields fail by name.
JAGE_TEST(records, nested_struct_and_default_matching_and_dropped_plain_field_migrations) {
    // Stamp v1 nested field edits (rescaled and renamed) and replay at v2 of both Mount and Turret.
    jage::schema::register_type(make_journal_mount(1));
    jage::schema::register_type(make_journal_turret(1));
    Edit set_angle;
    set_angle.chunk = "Quay";
    set_angle.stable = 0xc1;
    set_angle.kind = EditKind::Set;
    set_angle.component = "JournalTurret";
    set_angle.field = "mount.angle";
    set_angle.value = Value(45.0);
    stamp_edit(set_angle);
    check(set_angle.component_version == 1 && set_angle.field_version == 1, "nested angle edit stamped component_version=1 and field_version=1");

    Edit set_pitch;
    set_pitch.chunk = "Quay";
    set_pitch.stable = 0xc1;
    set_pitch.kind = EditKind::Set;
    set_pitch.component = "JournalTurret";
    set_pitch.field = "mount.old_pitch";
    set_pitch.value = Value(17);
    stamp_edit(set_pitch);
    check(set_pitch.component_version == 1 && set_pitch.field_version == 1, "nested renamed edit stamped component_version=1 and field_version=1");

    std::string error;
    Edit decoded;
    check(decode_edit(encode_edit(set_angle), decoded, error) && decoded.component_version == 1 && decoded.field_version == 1,
          "encode/decode preserves field_version");
    Edit parsed;
    check(parse_edit(edit_json(set_angle), parsed, error) && parsed.component_version == 1 && parsed.field_version == 1,
          "edit_json/parse_edit preserves field_version");
    Edit bad_client_fv;
    bad_client_fv.chunk = "Quay";
    bad_client_fv.stable = 0xc1;
    bad_client_fv.kind = EditKind::Set;
    bad_client_fv.component = "Transform";
    bad_client_fv.field = "position";
    bad_client_fv.field_version = 1;
    bad_client_fv.value = Value(Array{Value(0.0), Value(0.0), Value(0.0)});
    check(!validate_client_edit(bad_client_fv, error), "client edit with field_version refused");

    jage::schema::register_type(make_journal_mount(2));
    jage::schema::register_migration("JournalMount", 1, [](Value& o) {
        if (const Value* a = o.find("angle")) o.set("angle", Value(a->as_double() * 2.0));
        if (const Value* p = o.find("old_pitch")) { o.set("pitch", *p); o.erase("old_pitch"); }
    });
    jage::schema::register_type(make_journal_turret(2));
    jage::schema::register_migration("JournalTurret", 1, [](Value& o) {
        if (const Value* p = o.find("power")) { o.set("energy", *p); o.erase("power"); }
    });
    {
        ecs::World w;
        const std::uint64_t turret_hash = jage::core::fnv1a64("JournalTurret");
        const ecs::Entity e = w.create<ecs::StableId>();
        w.get<ecs::StableId>(e)->value = 0xc1;
        check(w.add(e, turret_hash), "add JournalTurret");
        auto* turret = static_cast<JournalTurretV2*>(w.get(e, turret_hash));
        turret->energy = 50;
        turret->mount = {1.0f, 2, 77};
        check(apply_edit(w, set_angle, error), "apply migrated nested rescaled edit: " + error);
        check(apply_edit(w, set_pitch, error), "apply migrated nested renamed edit: " + error);
        const auto* after = static_cast<const JournalTurretV2*>(w.get_read(e, turret_hash));
        check(after->energy == 50 && after->mount.angle == 90.0f && after->mount.pitch == 17 && after->mount.keep == 77,
              "nested struct edits climbed Mount v1->v2 for rescaled angle=90 and renamed pitch=17 while keeping energy=50 and keep=77");

        // Newer nested struct version is refused.
        Edit newer_nested = set_angle;
        newer_nested.field_version = 3;
        error.clear();
        check(!apply_edit(w, newer_nested, error) && error.find("written by a newer version") != std::string::npos,
              "newer nested field_version refused: " + error);

        // Dropped or unknown nested field is refused naming the field.
        Edit missing_nested = set_angle;
        missing_nested.field = "mount.gone";
        missing_nested.value = Value(9);
        error.clear();
        check(!apply_edit(w, missing_nested, error) && error.find("mount.gone") != std::string::npos,
              "missing migrated nested field refused by name: " + error);
    }

    // Array and struct edits whose value equals what the migration writes on empty input are not dropped.
    jage::schema::register_type(make_journal_box());
    jage::schema::register_type(make_journal_pose_v2());
    jage::schema::register_migration("JournalPose", 1, [](Value& o) {
        if (const Value* p = o.find("old_pos")) { o.set("position", *p); o.erase("old_pos"); }
        else o.set("position", Value(Array{Value(0.0), Value(0.0), Value(0.0)}));
        if (const Value* b = o.find("old_box")) { o.set("box", *b); o.erase("old_box"); }
        else o.set("box", Value(Object{{"x", Value(0)}, {"y", Value(0)}}));
        o.erase("dropped_plain");
    });
    {
        ecs::World w;
        const std::uint64_t pose_hash = jage::core::fnv1a64("JournalPose");
        const ecs::Entity e = w.create<ecs::StableId>();
        w.get<ecs::StableId>(e)->value = 0xc2;
        check(w.add(e, pose_hash), "add JournalPose");
        auto* pose = static_cast<JournalPoseV2*>(w.get(e, pose_hash));
        pose->position = {5.0f, 6.0f, 7.0f};
        pose->box = {8, 9};

        Edit zero_pos;
        zero_pos.chunk = "Quay";
        zero_pos.stable = 0xc2;
        zero_pos.kind = EditKind::Set;
        zero_pos.component = "JournalPose";
        zero_pos.field = "old_pos";
        zero_pos.component_version = 1;
        zero_pos.value = Value(Array{Value(0.0), Value(0.0), Value(0.0)});
        check(apply_edit(w, zero_pos, error), "apply zero position edit matching migration default: " + error);
        const auto* after_pos = static_cast<const JournalPoseV2*>(w.get_read(e, pose_hash));
        check(after_pos->position.x == 0.0f && after_pos->position.y == 0.0f && after_pos->position.z == 0.0f &&
              after_pos->box.x == 8 && after_pos->box.y == 9,
              "migrated [0,0,0] list edit applied and preserved box");

        Edit zero_box;
        zero_box.chunk = "Quay";
        zero_box.stable = 0xc2;
        zero_box.kind = EditKind::Set;
        zero_box.component = "JournalPose";
        zero_box.field = "old_box";
        zero_box.component_version = 1;
        zero_box.value = Value(Object{{"x", Value(0)}, {"y", Value(0)}});
        check(apply_edit(w, zero_box, error), "apply zero struct edit matching migration default: " + error);
        const auto* after_box = static_cast<const JournalPoseV2*>(w.get_read(e, pose_hash));
        check(after_box->box.x == 0 && after_box->box.y == 0, "migrated {0,0} struct edit applied");

        // A plain field dropped by migration or absent from the target schema is refused by name.
        Edit dropped;
        dropped.chunk = "Quay";
        dropped.stable = 0xc2;
        dropped.kind = EditKind::Set;
        dropped.component = "JournalPose";
        dropped.field = "dropped_plain";
        dropped.component_version = 1;
        dropped.value = Value(42);
        error.clear();
        check(!apply_edit(w, dropped, error) && error.find("dropped_plain") != std::string::npos,
              "plain field dropped by migration refused by name: " + error);

        Edit ghost;
        ghost.chunk = "Quay";
        ghost.stable = 0xc2;
        ghost.kind = EditKind::Set;
        ghost.component = "JournalPose";
        ghost.field = "ghost_plain";
        ghost.component_version = 1;
        ghost.value = Value(42);
        error.clear();
        check(!apply_edit(w, ghost, error) && error.find("ghost_plain") != std::string::npos,
              "unknown migrated plain field refused by name: " + error);
    }
}

namespace streaming = jage::streaming;
namespace scene = jage::scene;

// A source is runtime state of the process that placed it: no capture writes it, and a record that holds one migrates and applies without it.
JAGE_TEST(records, a_streaming_source_is_in_no_record_and_an_older_record_reads_without_it) {
    jage::ecs::World w;
    const jage::ecs::Entity e = w.create<scene::Transform, streaming::StreamingSource>();
    w.get<streaming::StreamingSource>(e)->activate_radius = 4;
    EntityRecord r;
    std::string error, text;
    check(capture_entity(w, e, r, error) && capture_text(w, e, EntityRecord{}, text, error), "the entity is captured: " + error);
    check(record_has(r, "Transform") && !record_has(r, "StreamingSource") && text.find("StreamingSource") == std::string::npos, "neither form of the record holds the source");
    EntityRecord old = r;
    old.components.push_back(ComponentRecord{"StreamingSource", 1, Value(Object{{"activate_radius", Value(4)}, {"load_radius", Value(4)}}), true});
    EntityRecord migrated = old;
    MigrationReport report, applied;
    check(migrate_record(migrated, report) && report.issues.empty() && report.kept_out == 1 && record_has(migrated, "Transform") && !record_has(migrated, "StreamingSource"),
          "an older record migrates without its source and counts it as kept out: " + std::to_string(report.kept_out));
    jage::ecs::World other;
    const jage::ecs::Entity fresh = other.create();
    check(apply_record(other, fresh, old, applied) && other.has<scene::Transform>(fresh) && !other.has<streaming::StreamingSource>(fresh), "its apply adds the Transform and no source");
}
