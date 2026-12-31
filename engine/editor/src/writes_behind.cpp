#include "writes_behind.hpp"

#include <algorithm>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"

namespace jage::editor {
namespace {
bool has_any(std::span<const std::string> a, std::span<const std::string> b) noexcept {
    for (const std::string& x : a)
        if (std::find(b.begin(), b.end(), x) != b.end()) return true;
    return false;
}
}  // namespace

WritesBehind::~WritesBehind() {
    std::string ignored;
    (void)settle({}, ignored, true);
    std::vector<std::function<void()>> cancels;
    (void)give_up_scope({}, cancels);
    for (auto& fn : cancels) if (fn) fn();
}

bool WritesBehind::of_scope(std::string_view scope, std::string_view world) noexcept {
    return scope.empty() || scope == world || (scope.starts_with(world) && scope.substr(world.size()).starts_with('/'));
}

bool WritesBehind::overlaps(const Step& a, const Step& b) noexcept {
    return has_any(a.chunks, b.chunks) || has_any(a.paths, b.paths);
}

bool WritesBehind::overlaps_keys(const Step& a, std::span<const std::string> chunks, std::span<const std::string> paths) noexcept {
    return has_any(a.chunks, chunks) || has_any(a.paths, paths);
}

void WritesBehind::sync_failed_count(Queue& q) noexcept {
    std::size_t failed = 0;
    for (const Item& it : q.steps) if (!it.failure.empty()) ++failed;
    q.failed_count.store(failed, std::memory_order_release);
}

std::vector<bool> WritesBehind::blocking_closure(const Queue& q, const std::function<bool(const Item&)>& match) {
    const std::size_t n = q.steps.size();
    std::vector<bool> want(n, false);
    for (std::size_t i = n; i-- > 0;) {
        if (match(q.steps[i])) want[i] = true;
        if (!want[i]) continue;
        for (std::size_t j = 0; j < i; ++j) {
            if (!want[j] && overlaps(q.steps[j].step, q.steps[i].step)) want[j] = true;
        }
    }
    return want;
}

bool WritesBehind::run_next(Queue& q, std::unique_lock<std::mutex>& lock, const std::function<bool(const Item&)>& match) {
    std::size_t chosen = q.steps.size();
    for (std::size_t i = 0; i < q.steps.size(); ++i) {
        const Item& it = q.steps[i];
        if (!it.failure.empty() || it.running) continue;
        if (match && !match(it)) continue;
        bool blocked = false;
        for (std::size_t j = 0; j < i; ++j) {
            if (overlaps(q.steps[j].step, it.step)) { blocked = true; break; }
        }
        if (!blocked) { chosen = i; break; }
    }
    if (chosen == q.steps.size()) return false;
    q.steps[chosen].running = true;
    const std::uint64_t id = q.steps[chosen].step.id;
    const CallerMarks caller = q.steps[chosen].caller;
    auto fn = q.steps[chosen].step.run;
    lock.unlock();

    std::string error;
    bool outside = false;
    std::vector<std::string> changed;
    bool ok = false;
    {
        const CallerMarksScope as_caller(caller);
        ok = fn(error, outside, changed);
    }

    std::string emit_msg;
    lock.lock();
    const auto it = std::find_if(q.steps.begin(), q.steps.end(), [&](const Item& x) { return x.step.id == id; });
    if (it != q.steps.end()) {
        it->running = false;
        if (ok) {
            q.steps.erase(it);
        } else {
            if (!it->reported) {
                emit_msg = q.what + " not on the disk: " + error + ". The change stays unsaved; undo takes it back, or retry / save as copies.";
                it->reported = true;
            }
            it->failure = error.empty() ? "cannot write" : error;
            it->outside = outside;
            it->changed_paths = std::move(changed);
        }
        sync_failed_count(q);
    }
    q.moved.notify_all();
    if (!emit_msg.empty()) {
        lock.unlock();
        core::emit(core::Severity::Error, "editor", emit_msg);
        lock.lock();
    }
    return true;
}

void WritesBehind::drain(Queue& q) {
    std::unique_lock lock(q.mutex);
    while (run_next(q, lock, {})) {}
    q.draining = false;
    q.moved.notify_all();
}

void WritesBehind::start(const std::shared_ptr<Queue>& q) {
    const auto work = [q] {
        {
            const std::lock_guard lock(q->mutex);
            if (q->draining || q->steps.empty()) return;
            q->draining = true;
        }
        drain(*q);
    };
    if (!jobs::started()) { work(); return; }
    jobs::JobDesc job;
    job.name = "editor.writes";
    job.subsystem = "editor";
    job.background = true;
    job.fn = work;
    jobs::run(std::move(job));
}

std::uint64_t WritesBehind::add(Step step) {
    Queue& q = *queue_;
    std::uint64_t id = 0;
    {
        std::unique_lock lock(q.mutex);
        const auto queued_ready_bytes = [&] {
            std::size_t sum = 0;
            for (const Item& it : q.steps) if (it.failure.empty()) sum += it.step.bytes;
            return sum;
        };
        while (queued_ready_bytes() > 0 && queued_ready_bytes() + step.bytes > kMaxQueuedBytes) {
            if (q.draining) {
                q.moved.wait(lock);
            } else if (!run_next(q, lock, {})) {
                break;
            }
        }
        id = q.next_id++;
        step.id = id;
        Item item;
        item.step = std::move(step);
        item.caller = CallerMarks::current();
        q.steps.push_back(std::move(item));
    }
    start(queue_);
    return id;
}

bool WritesBehind::settle_matching(const std::function<bool(const Item&)>& match, std::string& error, bool retry_failed) {
    Queue& q = *queue_;
    std::unique_lock lock(q.mutex);
    if (retry_failed) {
        const std::vector<bool> want = blocking_closure(q, match);
        for (std::size_t i = 0; i < q.steps.size(); ++i)
            if (want[i] && !q.steps[i].running && !q.steps[i].failure.empty() && !q.steps[i].outside) q.steps[i].failure.clear();
        sync_failed_count(q);
    }
    for (;;) {
        const std::vector<bool> want = blocking_closure(q, match);
        std::vector<std::uint64_t> ids;
        for (std::size_t i = 0; i < q.steps.size(); ++i) if (want[i]) ids.push_back(q.steps[i].step.id);
        if (ids.empty()) return true;
        if (run_next(q, lock, [&](const Item& it) { return std::find(ids.begin(), ids.end(), it.step.id) != ids.end(); })) continue;
        const std::vector<bool> after = blocking_closure(q, match);
        bool any_running = false;
        for (std::size_t i = 0; i < q.steps.size(); ++i) if (after[i] && q.steps[i].running) { any_running = true; break; }
        if (!any_running) break;
        q.moved.wait(lock);
    }
    const std::vector<bool> left = blocking_closure(q, match);
    for (std::size_t i = 0; i < q.steps.size(); ++i) {
        if (left[i] && !q.steps[i].failure.empty()) { error = q.steps[i].failure; return false; }
    }
    for (std::size_t i = 0; i < q.steps.size(); ++i) {
        if (left[i]) { error = "pending write did not finish"; return false; }
    }
    return true;
}

bool WritesBehind::settle(std::string_view scope, std::string& error, bool retry_failed) {
    return settle_matching([&](const Item& it) { return of_scope(scope, it.step.world); }, error, retry_failed);
}

bool WritesBehind::settle_chunks(std::span<const std::string> chunks, std::span<const std::string> paths, std::string& error, bool retry_failed) {
    return settle_matching([&](const Item& it) { return overlaps_keys(it.step, chunks, paths); }, error, retry_failed);
}

void WritesBehind::wait_running(std::string_view scope) {
    Queue& q = *queue_;
    std::unique_lock lock(q.mutex);
    q.moved.wait(lock, [&] {
        return std::none_of(q.steps.begin(), q.steps.end(), [&](const Item& it) { return it.running && of_scope(scope, it.step.world); });
    });
}

WritesBehind::CancelResult WritesBehind::cancel_step(std::uint64_t id, std::function<void()>& out_cancel) {
    Queue& q = *queue_;
    bool kick = false;
    {
        std::unique_lock lock(q.mutex);
        q.moved.wait(lock, [&] {
            const auto it = std::find_if(q.steps.begin(), q.steps.end(), [&](const Item& x) { return x.step.id == id; });
            return it == q.steps.end() || !it->running;
        });
        const auto it = std::find_if(q.steps.begin(), q.steps.end(), [&](const Item& x) { return x.step.id == id; });
        if (it == q.steps.end()) return CancelResult::NotFound;
        for (auto next = std::next(it); next != q.steps.end(); ++next) {
            if (overlaps(it->step, next->step)) return CancelResult::Conflict;
        }
        out_cancel = std::move(it->step.on_cancel);
        q.steps.erase(it);
        sync_failed_count(q);
        q.moved.notify_all();
        kick = !q.steps.empty();
    }
    if (kick) start(queue_);
    return CancelResult::Cancelled;
}

bool WritesBehind::finish_step(std::uint64_t id, std::function<void()>& out_cancel) {
    Queue& q = *queue_;
    bool kick = false;
    {
        std::unique_lock lock(q.mutex);
        q.moved.wait(lock, [&] {
            const auto it = std::find_if(q.steps.begin(), q.steps.end(), [&](const Item& x) { return x.step.id == id; });
            return it == q.steps.end() || !it->running;
        });
        const auto it = std::find_if(q.steps.begin(), q.steps.end(), [&](const Item& x) { return x.step.id == id; });
        if (it == q.steps.end()) return false;
        out_cancel = std::move(it->step.on_cancel);
        q.steps.erase(it);
        sync_failed_count(q);
        q.moved.notify_all();
        kick = !q.steps.empty();
    }
    if (kick) start(queue_);
    return true;
}

std::vector<std::uint64_t> WritesBehind::give_up_scope(std::string_view scope, std::vector<std::function<void()>>& cancels) {
    Queue& q = *queue_;
    std::vector<std::uint64_t> dropped;
    bool kick = false;
    {
        std::unique_lock lock(q.mutex);
        q.moved.wait(lock, [&] {
            return std::none_of(q.steps.begin(), q.steps.end(), [&](const Item& it) { return it.running && of_scope(scope, it.step.world); });
        });
        for (auto it = q.steps.begin(); it != q.steps.end();) {
            if (of_scope(scope, it->step.world)) {
                dropped.push_back(it->step.id);
                if (it->step.on_cancel) cancels.push_back(std::move(it->step.on_cancel));
                it = q.steps.erase(it);
            } else {
                ++it;
            }
        }
        sync_failed_count(q);
        q.moved.notify_all();
        kick = !q.steps.empty();
    }
    if (kick) start(queue_);
    return dropped;
}

bool WritesBehind::idle(std::string_view scope) const {
    const std::lock_guard lock(queue_->mutex);
    return std::none_of(queue_->steps.begin(), queue_->steps.end(), [&](const Item& it) { return of_scope(scope, it.step.world); });
}

bool WritesBehind::contains(std::uint64_t id) const {
    const std::lock_guard lock(queue_->mutex);
    return std::any_of(queue_->steps.begin(), queue_->steps.end(), [&](const Item& it) { return it.step.id == id; });
}

bool WritesBehind::holds(std::string_view path) const {
    const std::lock_guard lock(queue_->mutex);
    return std::any_of(queue_->steps.begin(), queue_->steps.end(), [&](const Item& it) {
        return std::find(it.step.paths.begin(), it.step.paths.end(), path) != it.step.paths.end();
    });
}

bool WritesBehind::failed_outside(std::string_view path) const {
    const std::lock_guard lock(queue_->mutex);
    return std::any_of(queue_->steps.begin(), queue_->steps.end(), [&](const Item& it) {
        return it.outside && std::find(it.changed_paths.begin(), it.changed_paths.end(), path) != it.changed_paths.end();
    });
}

bool WritesBehind::failed_for(std::span<const std::string> chunks, std::span<const std::string> paths, std::string& reason) const {
    const std::lock_guard lock(queue_->mutex);
    for (const Item& it : queue_->steps) {
        if (it.failure.empty()) continue;
        if (overlaps_keys(it.step, chunks, paths)) { reason = it.failure; return true; }
    }
    return false;
}

bool WritesBehind::failed_chunk(std::string_view chunk, std::string& reason) const {
    const std::lock_guard lock(queue_->mutex);
    for (const Item& it : queue_->steps) {
        if (it.failure.empty()) continue;
        if (std::find(it.step.chunks.begin(), it.step.chunks.end(), chunk) != it.step.chunks.end()) { reason = it.failure; return true; }
    }
    return false;
}

std::vector<WritesBehind::Failure> WritesBehind::failures(std::string_view scope) const {
    const std::lock_guard lock(queue_->mutex);
    std::vector<Failure> out;
    for (const Item& it : queue_->steps) {
        if (it.failure.empty() || !of_scope(scope, it.step.world)) continue;
        out.push_back(Failure{it.step.id, it.step.world, it.failure, it.outside, it.step.paths, it.step.chunks, it.changed_paths});
    }
    return out;
}

std::vector<std::uint64_t> WritesBehind::pending_ids(std::string_view scope) const {
    const std::lock_guard lock(queue_->mutex);
    std::vector<std::uint64_t> out;
    for (const Item& it : queue_->steps) if (of_scope(scope, it.step.world)) out.push_back(it.step.id);
    return out;
}

}  // namespace jage::editor
