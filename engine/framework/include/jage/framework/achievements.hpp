#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::persist { class KvStore; }

namespace jage::framework {
enum class Backend { Local, Steam, GooglePlay, GameCenter };
enum class Kind { Achievement, Int, Float };
enum class Event { Unlocked, ProgressChanged, StatChanged, Synced, UserChanged };
enum class SyncState { NoUser, Offline, Syncing, Pending, Synced };
enum class RequestKind { None, Load, SetInt, SetFloat, Indicate, Steps, Percent, Unlock, Store };
enum class Outcome { Accepted, Retry, Rejected, Corrected };

struct Definition {
    Kind kind = Kind::Achievement;
    int target = 0, notify_steps = 0;
    std::string stat, steam, google_play, game_center, title;
    bool hidden = false, increment_only = false;
    double initial = 0, minimum = 0, maximum = 0, max_change = 0;
    const std::string& name(Backend backend, const std::string& id) const;
    double clamp(double value) const;
};

using Catalog = std::map<std::string, Definition, std::less<>>;
bool read_catalog(std::string_view json, Catalog& catalog, std::string& error);
std::string_view backend_name(Backend backend);

struct AchievementState {
    double value = 0;
    std::int64_t unlocked = 0;
    bool local_only = false, accepted = false, resent = false;
};
struct Remote {
    double value = 0;
    std::int64_t unlocked = 0;
};
using Snapshot = std::map<std::string, Remote>;
struct Request {
    RequestKind kind = RequestKind::None;
    std::uint64_t token = 0;
    std::string id;
    double value = 0;
    int target = 0;
};
struct SyncResult {
    bool succeeded = true, stored = false, corrected = false;
    int applied = 0, rejected = 0;
    std::string error;
};

class Achievements {
public:
    // The catalog comes from read_catalog. The optional borrowed store stays pinned to its storage account.
    Achievements(Catalog catalog, Backend backend, jage::persist::KvStore* store = nullptr);
    ~Achievements();
    Achievements(const Achievements&) = delete;
    Achievements& operator=(const Achievements&) = delete;

    std::function<void(Event, const std::string&)> listen;
    bool bind(std::string user);
    const std::string& platform_user() const { return platform_user_; }
    bool unlock(const std::string& id);
    bool report(const std::string& id, int value);
    bool advance(const std::string& id, int delta);
    bool set(const std::string& id, int value) { return stat(id, Kind::Int, value, false); }
    bool set(const std::string& id, float value) { return stat(id, Kind::Float, static_cast<double>(value), false); }
    bool add(const std::string& id, int delta) { return stat(id, Kind::Int, delta, true); }
    bool add(const std::string& id, float delta) { return stat(id, Kind::Float, static_cast<double>(delta), true); }
    AchievementState get(std::string_view id) const;
    const Catalog& catalog() const { return catalog_; }
    const std::string& user() const { return user_; }
    Backend backend() const { return backend_; }
    SyncState sync_state() const;
    const SyncResult& result() const { return result_; }
    std::size_t pending() const;
    bool pending(std::string_view id) const;
    std::string debug() const;
    std::string snapshot() const;
    std::string_view toast() const;
    bool shows_unlocked() const { return show_unlocked_; }
    void show_unlocked(bool visible) { show_unlocked_ = visible; if (!visible) notices_.clear(); }
    void update(double seconds);
    bool save();
    void sync();
    void store();
    void show_debug(bool visible) { debug_ = visible; }
    bool debug_visible() const { return debug_; }

    // The platform consumes one command at a time on the game thread. Stale completions are ignored.
    Request next();
    bool finish(std::uint64_t token, Outcome outcome, const Snapshot& snapshot = {});
private:
    enum class Op { Unlock, Progress, Set, Add };
    struct Change {
        Op op;
        std::string id;
        double value;
        std::int64_t time = 0;
    };
    struct Record {
        std::map<std::string, AchievementState, std::less<>> rows;
        std::deque<Change> queue;
        jage::core::json::Object unknown;
    };
    bool stat(const std::string& id, Kind kind, double value, bool increment);
    bool progress(const std::string& id, double value, bool direct);
    void follow(const std::string& id, bool events, bool binding = false);
    void enqueue(Change change);
    void replay(const Change& change);
    void reject(const std::string& id);
    bool merge(const Snapshot& snapshot);
    bool read(std::string_view user, Record& record);
    bool write(std::string_view user, const Record& record, bool consume);
    void notify(Event event, const std::string& id = {});
    void synced(bool ok, std::string error = {});
    void commit(Outcome outcome);
    Request issue(RequestKind kind, std::string id = {}, double value = 0, int target = 0);
    Catalog catalog_;
    Backend backend_;
    jage::persist::KvStore* storage_;
    std::string user_, platform_user_;
    Record record_;
    std::deque<std::string> notices_;
    std::map<std::string, double> remote_, baseline_, staged_, correction_;
    std::set<std::string> corrected_;
    std::uint64_t serial_ = 0;
    Request flight_;
    SyncResult result_;
    bool show_unlocked_ = true;
    bool debug_ = false, valid_ = false, dirty_ = false, urgent_ = false, loading_ = false, offline_ = false;
    bool store_due_ = false, needs_store_ = false, partial_ = false, reload_ = false;
    double elapsed_ = 0, saved_ = 0, stored_ = 0, sent_ = 0, retry_ = 0, delay_ = 5, notice_time_ = 0;
};

// The optional player's service is available after start_achievements and until project teardown.
bool start_achievements(std::string_view json, Backend backend, std::string user);
Achievements* achievements();
}  // namespace jage::framework
JAGE_FP_STRICT_END
