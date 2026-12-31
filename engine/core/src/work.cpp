#include "jage/core/work.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <utility>

namespace jage::core {

struct Work::Shared {
    std::uint64_t id = 0;
    std::string title;
    bool cancellable = false;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    std::atomic<std::uint64_t> done{0}, total{0};
    std::atomic<bool> cancel{false};
    std::string step;  // under the list's mutex
};

namespace {
struct List {
    std::mutex mutex;
    std::vector<std::shared_ptr<Work::Shared>> running;
    std::uint64_t next_id = 1;
};
List& list() { static auto* l = new List(); return *l; }  // work may end while statics do

std::atomic<std::uint64_t> g_revision{0};
std::atomic<void (*)() noexcept> g_listener{nullptr};

void moved() noexcept {
    g_revision.fetch_add(1, std::memory_order_release);
    if (const auto listener = g_listener.load(std::memory_order_acquire); listener != nullptr) listener();
}

std::uint64_t percent(std::uint64_t done, std::uint64_t total) noexcept { return total == 0 ? 0 : std::min(done, total) / std::max<std::uint64_t>(1, total / 100); }
}  // namespace

Work::Work(std::string_view title, bool cancellable) : shared_(std::make_shared<Shared>()) {
    shared_->title = std::string(title);
    shared_->cancellable = cancellable;
    {
        List& l = list();
        const std::lock_guard lock(l.mutex);
        shared_->id = l.next_id++;
        l.running.push_back(shared_);
    }
    moved();
}

Work::~Work() {
    if (shared_ == nullptr) return;  // moved away
    {
        List& l = list();
        const std::lock_guard lock(l.mutex);
        std::erase(l.running, shared_);
    }
    moved();
}

Work& Work::operator=(Work&& other) noexcept {
    if (this != &other) {
        const Work ended(std::move(*this));
        shared_ = std::move(other.shared_);
    }
    return *this;
}

void Work::step(std::string_view name, std::uint64_t done, std::uint64_t total) {
    if (shared_ == nullptr) return;
    {
        const std::lock_guard lock(list().mutex);
        shared_->step = std::string(name);
        shared_->done.store(done, std::memory_order_relaxed);
        shared_->total.store(total, std::memory_order_relaxed);
    }
    moved();
}

void Work::advance(std::uint64_t done) noexcept {
    if (shared_ == nullptr) return;
    const std::uint64_t total = shared_->total.load(std::memory_order_relaxed), before = shared_->done.exchange(done, std::memory_order_relaxed);
    if (percent(before, total) != percent(done, total)) moved();
}

void Work::cancel() noexcept {
    if (shared_ == nullptr) return;
    shared_->cancel.store(true, std::memory_order_release);
    moved();
}

bool Work::cancelled() const noexcept { return shared_ != nullptr && shared_->cancel.load(std::memory_order_acquire); }

std::vector<WorkState> running_work() {
    const auto now = std::chrono::steady_clock::now();
    List& l = list();
    const std::lock_guard lock(l.mutex);
    std::vector<WorkState> out;
    out.reserve(l.running.size());
    for (auto it = l.running.rbegin(); it != l.running.rend(); ++it) {
        const Work::Shared& w = **it;
        out.push_back({w.id, w.title, w.step, w.done.load(std::memory_order_relaxed), w.total.load(std::memory_order_relaxed), w.cancellable, w.cancel.load(std::memory_order_acquire),
                       std::chrono::duration<double>(now - w.started).count()});
    }
    return out;
}

bool cancel_work(std::uint64_t id) noexcept {
    {
        List& l = list();
        const std::lock_guard lock(l.mutex);
        const auto it = std::find_if(l.running.begin(), l.running.end(), [&](const auto& w) { return w->id == id; });
        if (it == l.running.end() || !(*it)->cancellable) return false;
        (*it)->cancel.store(true, std::memory_order_release);
    }
    moved();
    return true;
}

std::uint64_t work_revision() noexcept { return g_revision.load(std::memory_order_acquire); }
void set_work_listener(void (*listener)() noexcept) noexcept { g_listener.store(listener, std::memory_order_release); }

}  // namespace jage::core
