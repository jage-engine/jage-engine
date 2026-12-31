#include "jage/platform/deadline.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>

#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {

struct Deadline::State {
    Expired expired = nullptr;
    void* user = nullptr;
    std::mutex mutex;
    std::condition_variable wake;
    std::uint64_t next_token = 1;
    std::uint64_t armed = 0;  // the armed token, 0 when nothing is armed
    std::int64_t start_ns = 0;
    std::int64_t limit_ns = 0;
    bool stop = false;
    bool refused = false;
    ThreadHandle thread;
};

namespace {
// Room for a callback that formats text and writes a file.
constexpr std::size_t kDeadlineStackBytes = std::size_t{256} << 10;
std::atomic<int> g_live_threads{0};  // started and not returned, in the whole process
}  // namespace

void Deadline::watch(void* state) noexcept {
    auto& s = *static_cast<State*>(state);
    set_current_thread_name("deadline");
    std::unique_lock lock(s.mutex);
    while (!s.stop) {
        if (s.armed == 0) {
            s.wake.wait(lock);
            continue;
        }
        const std::int64_t now = monotonic_ns(), end = s.start_ns + s.limit_ns;
        if (now < end) {
            s.wake.wait_for(lock, std::chrono::nanoseconds(end - now));
            continue;
        }
        const std::uint64_t token = s.armed;
        const std::int64_t elapsed_ns = now - s.start_ns;
        s.armed = 0;
        lock.unlock();
        s.expired(token, elapsed_ns, s.user);
        lock.lock();
    }
    g_live_threads.fetch_sub(1);
}

Deadline::Deadline(Expired expired, void* user) noexcept : state_(std::make_unique<State>()) {
    state_->expired = expired;
    state_->user = user;
}

Deadline::~Deadline() {
    if (!state_->thread.joinable) return;
    {
        const std::lock_guard lock(state_->mutex);
        state_->armed = 0;
        state_->stop = true;
    }
    state_->wake.notify_one();
    join_thread(state_->thread);
}

std::uint64_t Deadline::arm(std::int64_t limit_ns) noexcept {
    State& s = *state_;
    if (s.refused || s.expired == nullptr) return 0;
    if (!s.thread.joinable) {
        g_live_threads.fetch_add(1);
        if (!start_thread_with_stack(ThreadKind::Service, kDeadlineStackBytes, &watch, &s, s.thread)) {
            g_live_threads.fetch_sub(1);
            s.refused = true;
            return 0;
        }
    }
    std::uint64_t token = 0;
    {
        const std::lock_guard lock(s.mutex);
        token = s.next_token++;
        s.armed = token;
        s.start_ns = monotonic_ns();
        s.limit_ns = limit_ns > 0 ? limit_ns : 1;
    }
    s.wake.notify_one();
    return token;
}

void Deadline::disarm(std::uint64_t token) noexcept {
    if (token == 0 || !state_->thread.joinable) return;
    const std::lock_guard lock(state_->mutex);
    if (state_->armed == token) state_->armed = 0;
}

int Deadline::live_threads() noexcept { return g_live_threads.load(); }

}  // namespace jage::platform
