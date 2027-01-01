#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"

// The durable key-value store (manual 33): a snapshot or segment table plus an append-only log of whole commits, fsynced, torn tails dropped on open.
namespace jage::persist {

// Fault/snapshot points during a fold (used by crash-injection tests).
enum class FoldStep : std::uint8_t {
    Rotated,            // after rename(log.kv, log.prev), before empty log.kv is created
    RotatedEmpty,       // after empty log.kv is created and synced, before segments are written
    SegmentsWritten,    // after new seg-*.kv files are written and dir synced, before data.kv is replaced
    TableWritten,       // after atomic write_file(data.kv), before sync_directory(dir)
    TableSynced,        // after sync_directory(dir) following data.kv replace, before unlinks
    OldSegmentsRemoved  // after obsolete seg-*.kv files are removed, before log.prev is removed
};

struct KvOptions {
    std::uint64_t compact_log_bytes = std::uint64_t{4} << 20;  // the log is folded past this
    bool sync = true;                                          // fsync every commit (tests of throughput may turn it off)
    bool background_compaction = false;                        // the fold writes on a thread of its own; the lock is held only to rotate and plan
    bool segmented = false;                                    // a server's store that folds beside its game writes JAGEKV02, a segment table and seg-*.kv; plain stores keep JAGEKV01
    std::uint64_t target_segment_bytes = std::uint64_t{4} << 20;
    std::uint64_t fold_rewrite_budget_bytes = std::uint64_t{8} << 20;
    std::uint32_t gc_dead_percent = 50;
    std::uint64_t small_segment_bytes = std::uint64_t{256} << 10;
    std::uint32_t max_small_segments = 16;
    std::uint32_t max_segments = 64;
    std::function<bool()> after_write{};                        // tests: between a frame's write and its sync; false fails the commit
    std::function<void()> before_write{};                       // tests: a crash before a frame reaches the file is a copy taken here
    std::function<bool()> before_fold{};                        // tests: on the fold thread before it writes, may hold it there; false fails the fold
    std::function<bool(FoldStep)> after_fold_step{};            // tests: after each fold step; false aborts/fails that step
    std::function<bool(std::string_view)> before_unlink{};      // tests: before removing an obsolete segment file; false simulates failed unlink
    std::function<bool()> before_dir_sync{};                    // tests: before fold/unlink directory sync; false simulates failed dir sync
    std::function<std::int64_t()> fold_clock_ns{};              // tests: replaces the monotonic clock behind last_fold_rotate_ns and last_fold_plan_ns
    bool writer = false;  // commits are submitted: the view takes them at once, the store's own thread writes and syncs them in order
};

struct KvStats {
    std::uint64_t keys = 0, value_bytes = 0;
    std::uint64_t sequence = 0;            // commits since the store was created
    std::uint64_t log_bytes = 0, snapshot_bytes = 0;
    std::uint64_t commits = 0, compactions = 0;  // since open
    std::uint64_t failed_compactions = 0;        // since open: rotations or folds that failed after a durable commit
    std::uint64_t recovered_tail_bytes = 0;      // bytes of a torn last commit dropped at open
    std::uint64_t submitted = 0, durable = 0;    // a writer store's batches since open: submitted, and of them written and synced
    std::uint64_t segments = 0;                  // active seg-*.kv files in a segmented store (0 for v1)
    std::uint64_t last_fold_written_bytes = 0;   // bytes written (segments + data.kv) in the last completed fold
    std::uint64_t last_fold_rotate_ns = 0;       // time spent rotating log.kv under io_mutex_ in the last fold
    std::uint64_t last_fold_plan_ns = 0;         // time spent building the fold plan under io_mutex_ in the last fold
    std::uint64_t last_fold_ns = 0;              // time spent executing the last completed fold off the lock
    std::uint64_t planner_bytes = 0;             // memory held by the segment planner metadata beside the map
};

// A writer store's queue (manual 33, "Where each step runs").
struct KvQueue {
    std::uint64_t bytes = 0, frames = 0, batches = 0;  // waiting to be written
    std::int64_t oldest_ns = 0;                        // monotonic_ns of the oldest unwritten batch, 0 when none waits
    std::uint64_t failed_frames = 0;                   // frame writes that failed since open; each was tried again
    std::string last_error;                            // the reason of the last failed frame write
    std::uint64_t write_ns_max = 0;                    // the longest frame write with its sync since the last take_write_max
};

class KvBatch {
public:
    void put(std::string_view key, std::string_view value) { ops_.push_back({true, std::string(key), std::string(value)}); }
    void erase(std::string_view key) { ops_.push_back({false, std::string(key), {}}); }
    // A put whose older versions leave a segmented store's files with the next fold, whatever started it (manual 33, "What a fold leaves").
    void replace(std::string_view key, std::string_view value) { ops_.push_back({true, std::string(key), std::string(value), true}); }
    [[nodiscard]] bool empty() const noexcept { return ops_.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return ops_.size(); }
    [[nodiscard]] std::uint64_t bytes() const noexcept;
    void clear() noexcept { ops_.clear(); }
    void append(const KvBatch& later) { ops_.insert(ops_.end(), later.ops_.begin(), later.ops_.end()); }  // its ops after these
    void keep_last();  // one op per key, the last: the same result in fewer bytes; a put after a replace stays one
    struct Op {
        bool put = true;
        std::string key, value;
        bool purge = false;  // a put by replace
    };
    [[nodiscard]] const std::vector<Op>& ops() const noexcept JAGE_LIFETIMEBOUND { return ops_; }
private:
    std::vector<Op> ops_;
};

// What fold_now did (manual 33, "Incremental segmented folds").
enum class FoldState : std::uint8_t { None, Started, Queued, Blocked, Failed, Asked };
[[nodiscard]] std::string_view fold_state_name(FoldState s) noexcept;  // "none", "started", "queued", "blocked", "failed", "asked" (queued on a writer)

// Runs once on the store's writer thread: true after the batch's frame was synced, false only when the store closed without writing it.
using KvDone = std::function<void(bool ok, const std::string& error)>;
using KvFoldDone = std::function<void(FoldState state, const std::string& error)>;

class KvStore;
// The store a script opened (KeyValueStore.Handle), null for none; who holds it keeps it open past the script's close.
[[nodiscard]] std::shared_ptr<KvStore> open_store(std::uint64_t handle);

// One process owns a store; every call is thread safe.
class KvStore {
public:
    KvStore();
    ~KvStore();
    KvStore(const KvStore&) = delete;
    KvStore& operator=(const KvStore&) = delete;

    [[nodiscard]] bool open(std::string_view directory, std::string& error, KvOptions options = {});
    void close();
    [[nodiscard]] bool is_open() const;
    [[nodiscard]] const std::string& directory() const noexcept JAGE_LIFETIMEBOUND { return dir_; }

    [[nodiscard]] bool get(std::string_view key, std::string& out) const;
    [[nodiscard]] bool contains(std::string_view key) const;
    // `same` on the view's value of the key under the map's lock, without a copy; false when the key is absent; `same` calls no method of this store.
    [[nodiscard]] bool matches(std::string_view key, const std::function<bool(std::string_view)>& same) const;
    void set_compact_log_bytes(std::uint64_t bytes) noexcept { compact_log_bytes_.store(bytes); }  // the fold threshold from now on
    [[nodiscard]] std::uint64_t compact_log_bytes() const noexcept { return compact_log_bytes_.load(); }
    // A batch is durable as a whole or not at all once this returns true; a writer store's commit waits for its submit and fails on the submitting thread.
    [[nodiscard]] bool commit(const KvBatch& batch, std::string& error);
    // Writer stores: the view takes the batch now, the writer writes it in submit order; the submit number.
    std::uint64_t submit(const KvBatch& batch, KvDone done);
    void barrier(KvDone done);            // done once everything submitted before it is durable
    void submit_fold(KvFoldDone done);    // fold_now on the writer, after everything submitted before it
    void bind_submitter() noexcept;       // the thread that submits: a commit there would block it
    [[nodiscard]] bool has_writer() const noexcept { return writer_ != nullptr; }
    [[nodiscard]] bool flush(std::string& error);  // waits until everything submitted is durable, or the first failed write
    [[nodiscard]] KvQueue queue() const;
    std::uint64_t take_write_max() noexcept;  // the longest frame write with its sync since the last call, then 0
    [[nodiscard]] bool put(std::string_view key, std::string_view value, std::string& error);
    [[nodiscard]] bool erase(std::string_view key, std::string& error);
    [[nodiscard]] std::vector<std::string> keys(std::string_view prefix = {}) const;
    // At most `limit` keys under `prefix` after `after` with their values, from the view; true when more follow.
    bool page(std::string_view prefix, std::string_view after, std::size_t limit, std::vector<std::pair<std::string, std::string>>& out) const;
    // `fn` on each key under `prefix` under the map's lock; `fn` calls no method of this store.
    void scan(std::string_view prefix, const std::function<void(const std::string& key, const std::string& value)>& fn) const;
    [[nodiscard]] bool compact(std::string& error);
    // Compacts into an explicit store format (0 = keep current format, 1 = JAGEKV01, 2 = JAGEKV02).
    [[nodiscard]] bool compact_format(int format, std::string& error);
    // Folds the log on the fold thread now, or once the fold in flight ends; never rewrites on the calling thread.
    [[nodiscard]] FoldState fold_now(std::string& error);
    // Once a step: collects a finished fold and starts a queued one; takes the log's lock only when one is due, and never waits for it.
    void poll_fold();
    [[nodiscard]] bool fold_waiting() const noexcept { return fold_queued_.load() || fold_running_.load(); }
    [[nodiscard]] KvStats stats() const;

    // Inspection of in-memory segment metadata for parity tests against reopen.
    struct SegmentInfo {
        std::uint64_t id = 0, bytes = 0, total_entries = 0, total_payload_bytes = 0, live_entries = 0, live_bytes = 0;
        bool operator==(const SegmentInfo&) const noexcept = default;
    };
    struct PlannerSnapshot {
        std::vector<SegmentInfo> segments;
        std::map<std::string, std::uint64_t, std::less<>> key_owner;
        std::map<std::string, std::set<std::uint64_t>, std::less<>> erased_puts;
        std::map<std::string, std::uint64_t, std::less<>> erased_tombstone_owner;
        bool operator==(const PlannerSnapshot&) const noexcept = default;
    };
    [[nodiscard]] PlannerSnapshot planner_snapshot() const;

    using Map = std::map<std::string, std::shared_ptr<const std::string>, std::less<>>;
    struct Fold;
    struct Writer;
    struct SegmentMeta;
    enum class FoldMode : std::uint8_t { Incremental, PurgeErased, Full };

private:
    bool append_frame(const KvBatch& batch, std::uint64_t& written, std::string& error);
    bool write_locked(const KvBatch& batch, std::string& error);
    FoldState fold_now_locked(std::string& error);
    void poll_fold_locked();
    void writer_main();
    void stop_writer();
    Map& image() noexcept { return writer_ ? durable_ : data_; }
    bool write_snapshot(std::string& error, FoldMode mode = FoldMode::Full, int force_format = 0);
    bool start_fold(std::string& error, bool inline_without_thread = true, FoldMode mode = FoldMode::Incremental);
    std::unique_ptr<Fold> build_segmented_fold_plan(FoldMode mode, std::uint64_t sequence, std::set<std::string> dirty, std::set<std::string> purged, std::set<std::string> replaced);
    void apply_committed_fold(Fold& f);
    void retry_pending_unlinks();
    void cleanup_uncommitted_segments(const Fold& f);
    [[nodiscard]] bool key_has_segment_put(const std::string& key) const;
    void remove_temp_files();
    void remove_orphan_segments();
    [[nodiscard]] std::uint64_t compute_planner_bytes() const noexcept;
    bool reopen_log(std::string& error);
    bool cut_failed_frame(std::string& error);
    void close_locked();
    void finish_fold();
    mutable std::mutex io_mutex_;  // the log, segment table, planner state and open/close; taken before mutex_
    mutable std::mutex mutex_;     // the live map and stats, held only to read or apply durable commits
    std::string dir_;
    KvOptions options_;
    Map data_;                         // the view: what reads see; a writer store's view runs ahead of the disk by the queue
    Map durable_;                      // a writer store's synced frames, which folds read; only the writer thread touches it
    std::unique_ptr<Writer> writer_;   // the writer holds no lock across encode, write, sync, rotation or fold that submit or a read takes
    std::unique_ptr<Fold> fold_;       // a fold in flight, written beside commits
    platform::ThreadHandle fold_thread_{};
    std::atomic<std::uint64_t> compact_log_bytes_{std::uint64_t{4} << 20};
    std::atomic<bool> fold_queued_{false};    // a queued erase fold: runs PurgeErased at poll or close
    std::atomic<bool> fold_running_{false};   // a fold in flight
    std::atomic<bool> fold_finished_{false};  // the fold in flight has written: the next poll collects it
    platform::AppendFile log_;
    platform::FileLock lock_;  // one process opens a store at a time
    KvStats stats_;
    bool open_ = false;
    bool torn_ = false;       // a frame failed and its cut too: the log is cut back to good_ before the next commit or the close
    std::uint64_t good_ = 0;  // the log's bytes of whole, durable frames; io_mutex_ owns it
    // Segmented format and planner state, owned exclusively under io_mutex_.
    bool is_segmented_ = false;
    bool legacy_v1_ = false;
    std::uint64_t next_segment_id_ = 1;
    std::vector<SegmentMeta> segments_;
    std::unordered_map<std::string, std::uint64_t> key_owner_;
    std::map<std::string, std::set<std::uint64_t>, std::less<>> erased_puts_;
    std::map<std::string, std::uint64_t, std::less<>> erased_tombstone_owner_;
    std::set<std::string> dirty_keys_;
    std::set<std::string> erased_since_purge_;
    std::set<std::string> replaced_since_fold_;  // replaced keys with an older version in a segment: the next fold of any mode rewrites it
    std::set<std::string> pending_unlink_;
};

// Reads a store's files without opening it for writing: the keys, the sequence and any damage.
[[nodiscard]] bool verify_store(std::string_view directory, KvStats& stats, std::vector<std::string>& findings, std::string& error);
// The keys under `prefix` and their values as the files hold them, read without the store's lock beside the process that holds it:
// what a crash now would leave. A fold that rotates during the read fails it; read again.
[[nodiscard]] bool read_store(std::string_view directory, std::string_view prefix, std::vector<std::pair<std::string, std::string>>& out, std::uint64_t& sequence, std::string& error);

}  // namespace jage::persist
