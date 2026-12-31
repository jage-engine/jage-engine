// The player's render thread (manual chapter 26, "Frame pipeline").
#include "render_thread.hpp"
#include "jage/core/frame_thread.hpp"

#include <algorithm>
#include <utility>

#include "jage/core/profiler.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/time.hpp"

namespace jage::player {

RenderThread::~RenderThread() { stop(); }

bool RenderThread::start() {
    if (running_) return true;
    quit_ = false;
    running_ = platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &RenderThread::body, this, thread_);
    return running_;
}

void RenderThread::stop() {
    if (!running_) return;
    wait();
    {
        std::lock_guard lock(mutex_);
        quit_ = true;
    }
    wake_.notify_one();
    platform::join_thread(thread_);
    running_ = false;
    thread_id_.store(0);
}

void RenderThread::submit(std::function<void()> job) {
    if (!running_) {
        job();
        return;
    }
    {
        std::lock_guard lock(mutex_);
        job_ = std::move(job);
        pending_ = true;
    }
    wake_.notify_one();
}

void RenderThread::wait() {
    if (!running_ || on_thread()) return;
    // no helping: the render thread runs its own parallel recording when no worker is free (chapter 05)
    std::unique_lock lock(mutex_);
    done_.wait(lock, [this] { return !pending_; });
}

bool RenderThread::busy() {
    std::lock_guard lock(mutex_);
    return pending_;
}

bool RenderThread::on_thread() const noexcept {
    const std::uint64_t id = thread_id_.load();
    return id != 0 && platform::current_thread_id() == id;
}

void RenderThread::body(void* self) {
    auto& t = *static_cast<RenderThread*>(self);
    platform::set_current_thread_name("jage-render");
    if (!platform::set_current_thread_priority(platform::ThreadPriority::High))
        core::emit(core::Severity::Info, "player", "the render thread keeps its priority: the system refused High");
    t.thread_id_.store(platform::current_thread_id());
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock(t.mutex_);
            t.wake_.wait(lock, [&t] { return t.pending_ || t.quit_; });
            if (t.quit_ && !t.pending_) return;
            job = std::move(t.job_);
        }
        {
            JAGE_PROFILE_ZONE("player.record", "player");
            const core::FrameThread frames("the render thread");
            const std::int64_t began = platform::monotonic_ns();
            job();
            t.longest_ns_.store(std::max(t.longest_ns_.load(), platform::monotonic_ns() - began));
        }
        {
            std::lock_guard lock(t.mutex_);
            t.pending_ = false;
        }
        t.done_.notify_all();
    }
}

}  // namespace jage::player
