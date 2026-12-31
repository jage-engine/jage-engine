#include "jage/framework/achievements.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/time.hpp"

#include <algorithm>
#include <cmath>

namespace jage::framework {
namespace {
using namespace jage::core::json;
std::int64_t utc() { return jage::platform::wall_ns() / 1'000'000'000; }
constexpr const char* states[] = {"NoUser", "Offline", "Syncing", "Pending", "Synced"};
constexpr const char* operations[] = {"unlock", "progress", "set", "add"};
}  // namespace

Achievements::Achievements(Catalog catalog, Backend backend, jage::persist::KvStore* store)
    : catalog_(std::move(catalog)), backend_(backend), storage_(store) {
    valid_ = read({}, record_);
}

Achievements::~Achievements() { save(); }

AchievementState Achievements::get(std::string_view id) const {
    const auto it = record_.rows.find(id);
    return it == record_.rows.end() ? AchievementState{} : it->second;
}

void Achievements::notify(Event event, const std::string& id) {
    if (listen) listen(event, id);
}

bool Achievements::bind(std::string user) {
    if (!valid_ || user.size() > 512 || user.find('\0') != user.npos) return false;
    platform_user_ = user;
    if (user == user_) return true;
    if (!user_.empty() && !save()) return false;
    Record next;
    if (!read(user, next)) return false;
    const bool consume = user_.empty() && !record_.queue.empty();
    auto old = std::move(record_);
    auto previous = std::exchange(user_, std::move(user));
    record_ = std::move(next);
    if (consume) {
        for (const auto& change : old.queue) {
            replay(change);
            enqueue(change);
        }
        for (const auto& change : old.queue) {
            if (catalog_.at(change.id).kind != Kind::Achievement) follow(change.id, false, true);
        }
        if (!write(user_, record_, true)) {
            user_ = std::move(previous);
            record_ = std::move(old);
            return false;
        }
    }
    notices_.clear();
    flight_ = {};
    result_ = {};
    remote_.clear();
    baseline_.clear();
    staged_.clear();
    correction_.clear();
    corrected_.clear();
    dirty_ = urgent_ = needs_store_ = store_due_ = partial_ = reload_ = offline_ = false;
    retry_ = 0;
    delay_ = 5;
    saved_ = stored_ = elapsed_;
    loading_ = !user_.empty() && backend_ != Backend::Local;
    notify(Event::UserChanged, user_);
    if (!loading_ && !user_.empty()) synced(true);
    return true;
}

void Achievements::enqueue(Change change) {
    auto& row = record_.rows[change.id];
    const auto& d = catalog_.at(change.id);
    dirty_ = true;
    if (!user_.empty() && (backend_ == Backend::Local || row.local_only ||
        (d.kind != Kind::Achievement && backend_ != Backend::Steam) ||
        (change.op == Op::Progress && backend_ == Backend::Steam && !d.notify_steps))) return;
    auto& queue = record_.queue;
    const bool sending = flight_.kind != RequestKind::None && flight_.kind != RequestKind::Load && flight_.kind != RequestKind::Store;
    for (auto it = queue.begin(); it != queue.end(); ++it) {
        if (sending && it == queue.begin()) continue;
        if (it->id != change.id) continue;
        if (it->op == Op::Unlock) return;
        if (change.op == Op::Add) {
            if (it->op == Op::Add) change.value += it->value;
            else { change.op = Op::Set; change.value = row.value; }
        }
        if (change.op == Op::Progress) change.value = std::max(change.value, it->value);
        *it = std::move(change);
        return;
    }
    queue.push_back(std::move(change));
}

void Achievements::replay(const Change& change) {
    const auto& d = catalog_.at(change.id);
    auto& row = record_.rows[change.id];
    switch (change.op) {
    case Op::Unlock:
        if (!row.unlocked) row.unlocked = change.time;
        row.value = d.target;
        break;
    case Op::Progress: row.value = std::max(row.value, change.value); break;
    case Op::Set:
    case Op::Add: {
        const double value = d.clamp(change.op == Op::Add ? row.value + change.value : change.value);
        if (!d.increment_only || value > row.value) row.value = value;
        break;
    }
    }
}

bool Achievements::stat(const std::string& id, Kind kind, double value, bool increment) {
    const auto it = catalog_.find(id);
    if (!valid_ || user_ != platform_user_ || it == catalog_.end() || it->second.kind != kind || !std::isfinite(value)) return false;
    const auto& d = it->second;
    auto& row = record_.rows[id];
    const double next = d.clamp(increment ? row.value + value : value);
    const double delta = next - row.value;
    if (delta == 0 || (d.increment_only && delta < 0) || (d.max_change > 0 && std::abs(delta) > d.max_change)) return false;
    row.value = next;
    enqueue({increment ? Op::Add : Op::Set, id, increment ? delta : next, utc()});
    notify(Event::StatChanged, id);
    follow(id, true);
    return true;
}

void Achievements::follow(const std::string& id, bool events, bool binding) {
    const double stat_value = record_.rows[id].value;
    for (const auto& [key, d] : catalog_) {
        if (d.stat != id) continue;
        auto& row = record_.rows[key];
        if (row.unlocked) continue;
        const double value = std::clamp(stat_value, 0.0, static_cast<double>(d.target));
        if (events && value > row.value) progress(key, value, false);
        else {
            row.value = events || binding ? value : std::max(row.value, value);
            if (value == d.target) row.unlocked = utc();
            if (binding && value > 0) enqueue({row.unlocked ? Op::Unlock : Op::Progress, key, value, utc()});
        }
    }
}

bool Achievements::progress(const std::string& id, double value, bool direct) {
    if (!valid_ || user_ != platform_user_ || !catalog_.contains(id)) return false;
    const auto& d = catalog_.at(id);
    auto& row = record_.rows[id];
    if (d.kind != Kind::Achievement || row.unlocked || (!direct && (!d.target || value <= row.value))) return false;
    const double old = row.value;
    row.value = direct ? d.target : std::min(value, static_cast<double>(d.target));
    const auto time = utc();
    const bool unlocked = row.value == d.target;
    if (unlocked) {
        row.unlocked = time;
        urgent_ = true;
        if (show_unlocked_) {
            if (notices_.empty()) notice_time_ = 0;
            notices_.push_back(id);
        }
        enqueue({Op::Unlock, id, row.value, time});
    } else {
        dirty_ = true;
        if (backend_ != Backend::Steam || user_.empty() ||
            std::floor(row.value * d.notify_steps / d.target) > std::floor(old * d.notify_steps / d.target))
            enqueue({Op::Progress, id, row.value, time});
    }
    if (row.value > old) notify(Event::ProgressChanged, id);
    if (unlocked) notify(Event::Unlocked, id);
    return true;
}

bool Achievements::unlock(const std::string& id) { return progress(id, 0, true); }
bool Achievements::report(const std::string& id, int value) {
    return catalog_.contains(id) && catalog_.at(id).stat.empty() && progress(id, value, false);
}
bool Achievements::advance(const std::string& id, int delta) {
    return delta > 0 && catalog_.contains(id) && catalog_.at(id).stat.empty() && progress(id, get(id).value + delta, false);
}

SyncState Achievements::sync_state() const {
    if (user_.empty()) return SyncState::NoUser;
    if (offline_ || user_ != platform_user_) return SyncState::Offline;
    if (loading_ || flight_.token) return SyncState::Syncing;
    return pending() || needs_store_ ? SyncState::Pending : SyncState::Synced;
}
std::size_t Achievements::pending() const { return record_.queue.size(); }
bool Achievements::pending(std::string_view id) const {
    return std::ranges::any_of(record_.queue, [&](const auto& change) { return change.id == id; });
}
std::string_view Achievements::toast() const {
    return notices_.empty() ? std::string_view{} : notices_.front();
}

void Achievements::update(double seconds) {
    JAGE_PROFILE_ZONE("framework.achievements", "framework");
    if (!std::isfinite(seconds) || seconds < 0) return;
    elapsed_ += seconds;
    if (!notices_.empty() && (notice_time_ += seconds) >= 3) {
        notices_.pop_front();
        notice_time_ = 0;
    }
    if (flight_.token && elapsed_ - sent_ >= 30) finish(flight_.token, Outcome::Retry);
    if (urgent_ || elapsed_ - saved_ >= 30) save();
}

std::string Achievements::debug() const {
    std::string text = std::string(backend_name(backend_)) + " user=" + (user_.empty() ? "-" : user_) +
        " platform=" + (platform_user_.empty() ? "-" : platform_user_) + " " + states[static_cast<int>(sync_state())] + "\n";
    for (const auto& [id, d] : catalog_) {
        const auto row = get(id);
        if (d.kind == Kind::Achievement) text += row.unlocked ? "[x] " : "[ ] ";
        text += id;
        if (d.kind != Kind::Achievement || d.target) text += " " + shortest_number(row.value);
        if (d.target) text += "/" + std::to_string(d.target);
        if (!d.stat.empty()) text += " (" + d.stat + ")";
        if (d.hidden) text += " hidden";
        if (row.unlocked) text += " utc=" + std::to_string(row.unlocked);
        if (pending(id)) text += " pending";
        if (row.local_only) text += " local-only";
        text += '\n';
    }
    text += "Queue " + std::to_string(pending());
    int shown = 0;
    for (const auto& c : record_.queue) {
        if (++shown > 20) break;
        text += "\n" + c.id + " " + operations[static_cast<int>(c.op)] + " " + shortest_number(c.value);
    }
    return text;
}

std::string Achievements::snapshot() const {
    Array entries, queue;
    for (const auto& [id, d] : catalog_) {
        const auto row = get(id);
        entries.emplace_back(Object{{"id", id}, {"name", d.name(backend_, id)}, {"kind", static_cast<int>(d.kind)},
            {"target", d.target}, {"value", row.value}, {"utc", row.unlocked}, {"pending", pending(id)}, {"local", row.local_only}});
    }
    for (const auto& c : record_.queue)
        queue.emplace_back(Object{{"id", c.id}, {"op", operations[static_cast<int>(c.op)]}, {"value", c.value}, {"utc", c.time}});
    return write_line(Object{{"user", user_}, {"state", static_cast<int>(sync_state())}, {"entries", std::move(entries)},
        {"queue", std::move(queue)}, {"ok", result_.succeeded}, {"stored", result_.stored}, {"corrected", result_.corrected},
        {"applied", result_.applied}, {"rejected", result_.rejected}, {"error", result_.error}});
}
}  // namespace jage::framework
