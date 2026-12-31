#include "jage/framework/achievements.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/time.hpp"

#include <algorithm>
#include <cmath>

namespace jage::framework {
namespace {
void warning(const std::string& text) {
    jage::core::emit(jage::core::Severity::Warning, "achievements", text);
}

double percent(double value, int target) {
    return target ? std::floor(value * 100 / target) : 0;
}
}  // namespace

void Achievements::reject(const std::string& id) {
    auto& row = record_.rows[id];
    if (!row.local_only) {
        warning(std::string(backend_name(backend_)) + " keeps '" + id + "' locally");
        ++result_.rejected;
    }
    row.local_only = true;
    std::erase_if(record_.queue, [&](const Change& change) { return change.id == id; });
    dirty_ = true;
}

bool Achievements::merge(const Snapshot& snapshot) {
    for (const auto& [id, d] : catalog_) {
        const auto it = snapshot.find(d.name(backend_, id));
        if (it == snapshot.end()) continue;
        const double n = it->second.value;
        if (!std::isfinite(n) || it->second.unlocked < 0 ||
            (d.kind == Kind::Achievement && (n < 0 || n > (backend_ == Backend::GameCenter ? 100 : d.target)))) return false;
    }
    for (const auto& [id, d] : catalog_) {
        if (d.kind != Kind::Achievement && backend_ != Backend::Steam) continue;
        auto& row = record_.rows[id];
        const auto it = snapshot.find(d.name(backend_, id));
        if (it == snapshot.end()) {
            reject(id);
            continue;
        }
        const auto& remote = it->second;
        const bool restored = std::exchange(row.local_only, false);
        if (d.kind != Kind::Achievement) {
            baseline_[id] = remote_[id] = d.clamp(remote.value);
            if (restored && row.value != remote_[id]) enqueue({Op::Set, id, row.value});
            row.value = remote_[id];
            if (auto desired = correction_.find(id); desired != correction_.end()) {
                if (!corrected_.insert(id).second) {
                    warning("keeping the corrected value for " + id);
                    std::erase_if(record_.queue, [&](const Change& c) { return c.id == id; });
                } else if (desired->second != row.value && !pending(id)) {
                    enqueue({Op::Set, id, desired->second});
                }
            }
            continue;
        }
        const bool center = backend_ == Backend::GameCenter;
        const double value = center ? std::ceil(remote.value * d.target / 100) : std::trunc(remote.value);
        const bool unlocked = remote.unlocked || (center && remote.value >= 100) || (d.target && value >= d.target);
        remote_[id] = unlocked ? (center ? 100 : d.target) : remote.value;
        if (unlocked) {
            row.value = d.target;
            if (remote.unlocked) row.unlocked = remote.unlocked;
            else if (!row.unlocked) row.unlocked = jage::platform::wall_ns() / 1'000'000'000;
            row.resent = false;
            std::erase_if(record_.queue, [&](const Change& c) { return c.id == id; });
        } else {
            if (restored && row.unlocked) enqueue({Op::Unlock, id, d.target * 1.0, row.unlocked});
            else if (restored && row.value > value) enqueue({Op::Progress, id, row.value});
            if (backend_ == Backend::GooglePlay && row.accepted && row.unlocked) {
                warning("Play Games reports a previously accepted unlock as locked: " + id);
                if (!row.resent) {
                    enqueue({Op::Unlock, id, row.value, row.unlocked});
                    row.resent = true;
                }
            }
            if (backend_ == Backend::Steam && !restored) row.unlocked = 0;
            if (backend_ == Backend::Steam && !row.unlocked && row.value == d.target && !pending(id)) row.value = 0;
            row.value = std::max(row.value, value);
        }
    }
    correction_.clear();
    for (const auto& c : record_.queue) replay(c);
    for (const auto& [id, d] : catalog_) if (d.kind != Kind::Achievement) follow(id, false);
    dirty_ = true;
    return true;
}

void Achievements::synced(bool ok, std::string error) {
    result_.succeeded = ok;
    result_.error = std::move(error);
    notify(Event::Synced);
}

void Achievements::sync() {
    if (user_.empty() || user_ != platform_user_) return;
    if (backend_ == Backend::Local) { synced(save()); return; }
    reload_ = true;
    if (needs_store_) store_due_ = true;
    retry_ = 0;
}

void Achievements::store() {
    if (backend_ == Backend::Steam) store_due_ = true;
    retry_ = 0;
    save();
}

Request Achievements::issue(RequestKind kind, std::string id, double value, int target) {
    sent_ = elapsed_;
    flight_ = {kind, ++serial_, std::move(id), value, target};
    return flight_;
}

Request Achievements::next() {
    if (!valid_ || user_ != platform_user_ || user_.empty() || backend_ == Backend::Local || flight_.token || elapsed_ < retry_) return {};
    if (reload_ && !needs_store_) { loading_ = true; reload_ = false; }
    if (loading_) {
        result_ = {};
        return issue(RequestKind::Load);
    }
    auto& queue = record_.queue;
    while (!queue.empty() && !partial_) {
        auto& change = queue.front();
        const auto& id = change.id;
        const auto& d = catalog_.at(id);
        const auto& name = d.name(backend_, id);
        const bool unlock = change.op == Op::Unlock;
        if (d.kind != Kind::Achievement) {
            const double current = remote_[id];
            const double desired = d.clamp(change.op == Op::Add ? current + change.value : change.value);
            if (desired != current && (!d.increment_only || desired > current)) {
                change.op = Op::Set;
                change.value = desired;
                dirty_ = true;
                const double base = baseline_[id];
                const double step = d.max_change > 0 ? std::clamp(desired, base - d.max_change, base + d.max_change) : desired;
                const double value = d.clamp(step);
                if (value != current)
                    return issue(d.kind == Kind::Int ? RequestKind::SetInt : RequestKind::SetFloat, name, value);
                if (needs_store_) { partial_ = true; break; }
                warning("stat step is below the available precision: " + id);
            }
        } else if (backend_ == Backend::GameCenter) {
            const double value = unlock ? 100 : percent(change.value, d.target);
            if (value > remote_[id]) return issue(RequestKind::Percent, name, value, d.target);
        } else if (backend_ == Backend::GooglePlay && d.target) {
            if (change.value > remote_[id]) return issue(RequestKind::Steps, name, change.value, d.target);
        } else if (unlock) return issue(RequestKind::Unlock, name);
        else if (backend_ == Backend::Steam && d.notify_steps && change.value > remote_[id])
            return issue(RequestKind::Indicate, name, change.value, d.target);
        queue.pop_front();
        dirty_ = true;
    }
    if (needs_store_ && (store_due_ || elapsed_ - stored_ >= 60)) return issue(RequestKind::Store);
    return {};
}

void Achievements::commit(Outcome outcome) {
    stored_ = elapsed_;
    store_due_ = needs_store_ = partial_ = false;
    result_.stored = outcome == Outcome::Accepted;
    result_.corrected = outcome == Outcome::Corrected;
    if (result_.corrected) {
        correction_ = std::move(staged_);
        loading_ = true;
    } else {
        for (const auto& [id, value] : staged_) {
            baseline_[id] = value;
            corrected_.erase(id);
        }
    }
    staged_.clear();
    synced(result_.stored, result_.stored ? "" : "store corrected");
}

bool Achievements::finish(std::uint64_t token, Outcome outcome, const Snapshot& snapshot) {
    if (!token || token != flight_.token || user_ != platform_user_) return false;
    const auto request = std::exchange(flight_, Request{});
    const bool load = request.kind == RequestKind::Load;
    const bool storing = request.kind == RequestKind::Store;
    if (outcome == Outcome::Retry || (load && (outcome != Outcome::Accepted || !merge(snapshot))) ||
        (storing && outcome == Outcome::Rejected) || (!storing && outcome == Outcome::Corrected)) {
        offline_ = true;
        retry_ = elapsed_ + delay_;
        delay_ = std::min(delay_ * 2, 120.0);
        synced(false, "platform call failed");
        return true;
    }
    offline_ = false;
    delay_ = 5;
    retry_ = 0;
    if (load) {
        loading_ = false;
        synced(true);
        return true;
    }
    if (storing) {
        commit(outcome);
        return true;
    }
    const auto change = record_.queue.front();
    const auto& id = change.id;
    if (outcome == Outcome::Rejected) reject(id);
    else {
        ++result_.applied;
        dirty_ = true;
        remote_[id] = request.value;
        if (change.op == Op::Unlock) {
            if (backend_ == Backend::GooglePlay) record_.rows[id].accepted = true;
            if (backend_ == Backend::Steam) store_due_ = needs_store_ = true;
        }
        if (change.op == Op::Set) {
            needs_store_ = true;
            staged_[id] = request.value;
            partial_ = request.value != change.value;
        }
        if (!partial_) record_.queue.pop_front();
        else {
            // The uncommitted remainder and any changes queued during the call share one absolute goal.
            auto& queue = record_.queue;
            queue.front().value = record_.rows[id].value;
            queue.erase(std::remove_if(queue.begin() + 1, queue.end(),
                [&](const Change& other) { return other.id == id; }), queue.end());
        }
    }
    if (!pending() && !needs_store_) synced(true);
    return true;
}
}  // namespace jage::framework
