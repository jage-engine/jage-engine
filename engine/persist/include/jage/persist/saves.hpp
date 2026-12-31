#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/persist/kv.hpp"
#include "jage/persist/records.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The framework's save model on the key-value store (manual 33): slots, autosaves, guard, write budget, backups, conflicts.
namespace jage::persist {

enum class SlotKind : std::uint8_t { Manual = 0, Autosave = 1, Quicksave = 2 };
struct SlotId {
    SlotKind kind = SlotKind::Manual;
    std::uint32_t index = 0;
    [[nodiscard]] std::string key() const;     // "save/manual/3", "save/auto/1", "save/quick/0"
    [[nodiscard]] std::string name() const;    // "manual 3"
    [[nodiscard]] bool operator==(const SlotId&) const noexcept = default;
};

// A save's content: entity records with their component versions, and the game's own section with its schema version.
struct SavePayload {
    std::vector<EntityRecord> entities;
    core::json::Value game;                  // an object, or null
    std::uint32_t game_schema = 1;
    std::string title, detail, trigger;
    double playtime = 0;
};

struct SlotInfo {
    SlotId slot;
    bool empty = true;
    std::int64_t saved_utc = 0;
    double playtime = 0;
    std::string title, detail, trigger, build;
    std::uint32_t game_schema = 0;
    std::uint64_t generation = 0;            // counts the slot's writes, the conflict check's witness
    std::uint64_t bytes = 0;
    bool compatible = true;                  // this build loads it
    bool backup = false;                     // a last-good copy exists
};

// A platform's write limit as averages over a window; a port's adapter supplies its own (platform::write_budget()).
struct WriteBudget {
    std::int32_t writes_per_minute = -1;     // -1: no limit
    std::int64_t bytes_per_minute = -1;
    std::uint32_t window_seconds = 60;
    double automatic_share = 0.75;           // what autosaves and server write-behind may use; the rest stays for the player
    std::uint32_t writes_per_commit = 1;
    [[nodiscard]] static WriteBudget unlimited() { return {}; }
    [[nodiscard]] bool limited() const noexcept { return writes_per_minute >= 0 || bytes_per_minute >= 0; }
};

class WriteMeter {
public:
    explicit WriteMeter(WriteBudget budget = {}) : budget_(budget) {}
    void set_budget(const WriteBudget& b) { budget_ = b; }
    [[nodiscard]] const WriteBudget& budget() const noexcept JAGE_LIFETIMEBOUND { return budget_; }
    // Whether one more commit of `bytes` fits the window at `now` (seconds); automatic writes get their share only.
    [[nodiscard]] bool allows(std::uint64_t bytes, bool automatic, double now) const;
    void record(std::uint64_t bytes, double now);
    [[nodiscard]] std::uint64_t writes_in_window(double now) const;
    [[nodiscard]] std::uint64_t bytes_in_window(double now) const;
    [[nodiscard]] std::uint64_t total_writes() const noexcept { return total_writes_; }
    [[nodiscard]] std::uint64_t total_bytes() const noexcept { return total_bytes_; }
private:
    void trim(double now) const;
    WriteBudget budget_;
    mutable std::deque<std::pair<double, std::uint64_t>> commits_;
    std::uint64_t total_writes_ = 0, total_bytes_ = 0;
};

class SaveGuard {
public:
    // A phase in which nothing should be saved; ends with end(handle).
    [[nodiscard]] std::uint32_t begin(std::string_view reason);
    void end(std::uint32_t handle);
    [[nodiscard]] bool blocked() const noexcept { return !scopes_.empty(); }
    [[nodiscard]] std::string reason() const;
private:
    std::vector<std::pair<std::uint32_t, std::string>> scopes_;
    std::uint32_t next_ = 1;
};

enum class SaveResult : std::uint8_t { Saved, Refused, Queued, Delayed, Skipped, Conflict, Failed };
[[nodiscard]] std::string_view save_result_name(SaveResult r) noexcept;

struct SaveOptions {
    std::uint32_t manual_slots = 10;
    std::uint32_t autosave_slots = 3;
    bool quicksave = true;
    std::uint32_t game_schema = 1;           // the game section's current schema version
    double autosave_interval = 300;          // seconds of play, 0: off
    double autosave_cooldown = 30;
    WriteBudget budget;
    std::string build;
};

// One game section migration step: the JSON of version `from` into `from + 1`.
using GameMigration = std::function<bool(core::json::Value& game, std::string& error)>;

// The trigger of the save a game makes when the system suspends it (manual 33, "The save model").
inline constexpr std::string_view kSuspendTrigger = "suspend";

class SaveSystem {
public:
    SaveSystem(KvStore& store, SaveOptions options);
    [[nodiscard]] const SaveOptions& options() const noexcept JAGE_LIFETIMEBOUND { return options_; }
    void add_migration(std::uint32_t from, GameMigration step);
    [[nodiscard]] SaveGuard& guard() noexcept JAGE_LIFETIMEBOUND { return guard_; }
    [[nodiscard]] WriteMeter& meter() noexcept JAGE_LIFETIMEBOUND { return meter_; }

    // The player's saves: refused while guarded, delayed past the budget, written at once otherwise.
    SaveResult save(SlotId slot, const SavePayload& payload, double now, std::string& error);
    SaveResult quicksave(const SavePayload& payload, double now, std::string& error);
    // An autosave into the ring (empty slot first, then the oldest): queued while guarded or past the budget's automatic share;
    // the trigger kSuspendTrigger (Application.Suspending's save) counts against the whole budget, as the player's own saves do.
    SaveResult autosave(std::function<std::optional<SavePayload>()> source, std::string_view trigger, double now, std::string& error);
    // Runs a queued autosave once the guard is gone and the budget allows, and the interval autosave; call once per frame.
    void tick(double now, double play_seconds);

    // Loads a slot through migrations; falls back to its last-good copy when the current one does not read.
    [[nodiscard]] bool load(SlotId slot, SavePayload& out, SlotInfo& info, MigrationReport& report, std::string& error);
    [[nodiscard]] bool preview(SlotId slot, SavePayload& out, SlotInfo& info, MigrationReport& report, std::string& error) const;
    [[nodiscard]] std::uint64_t revision() const { return store_.stats().sequence; }
    [[nodiscard]] std::vector<SlotInfo> list() const;
    [[nodiscard]] SlotInfo info(SlotId slot) const;
    bool remove(SlotId slot, std::string& error);
    // The generation this writer last read or wrote; a write over another generation is a conflict until resolved.
    [[nodiscard]] std::uint64_t known_generation(SlotId slot) const;
    [[nodiscard]] bool newer_slot(SlotId slot, std::string& why) const;  // written by a newer engine: never saved over, nor read from its older copy
    bool resolve_conflict(SlotId slot, bool keep_mine, const SavePayload* mine, double now, std::string& error);

    [[nodiscard]] bool queued() const noexcept { return pending_.has_value(); }
    [[nodiscard]] double playtime() const noexcept { return playtime_; }

    [[nodiscard]] static std::string encode(const SavePayload& p, std::uint32_t game_schema, const std::string& build, std::int64_t utc, std::uint64_t generation);
    [[nodiscard]] static bool decode(std::string_view bytes, SavePayload& out, SlotInfo& info, std::string& error);

private:
    SaveResult write(SlotId slot, const SavePayload& p, bool automatic, double now, std::string& error);
    bool migrate_game(SavePayload& p, std::uint32_t from, std::string& error) const;
    KvStore& store_;
    SaveOptions options_;
    SaveGuard guard_;
    WriteMeter meter_;
    std::vector<std::pair<std::uint32_t, GameMigration>> migrations_;
    struct Pending {
        std::function<std::optional<SavePayload>()> source;
        std::string trigger;
    };
    std::optional<Pending> pending_;
    std::vector<std::pair<std::string, std::uint64_t>> generations_;
    std::function<std::optional<SavePayload>()> interval_source_;
    double last_save_ = -1e18, playtime_ = 0, last_interval_ = 0;
public:
    void set_interval_source(std::function<std::optional<SavePayload>()> source) { interval_source_ = std::move(source); }
};

// The visitor runs under the store lock. Run game callbacks outside it.
bool visit_saves(std::uint64_t store, const std::function<void(SaveSystem&)>& visit);
bool read_save_payload(std::string_view text, SavePayload& out);

}  // namespace jage::persist

JAGE_FP_STRICT_END
