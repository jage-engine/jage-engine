#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>

#include "jage/platform/thread.hpp"

namespace jage::player {

// The frame pipeline's render thread: it records and submits frame N while the main thread simulates N + 1.
class RenderThread {
public:
    RenderThread() = default;
    ~RenderThread();
    RenderThread(const RenderThread&) = delete;
    RenderThread& operator=(const RenderThread&) = delete;

    // False when the system refuses a thread: jobs then run inline in `submit`.
    bool start();
    void stop();
    // Hands one frame's recording over; the previous one must have been waited for.
    void submit(std::function<void()> job);
    // Until the job handed over last has finished.
    void wait();
    [[nodiscard]] bool busy();
    [[nodiscard]] bool running() const noexcept { return running_; }
    [[nodiscard]] bool on_thread() const noexcept;
    // The longest recording since the call before, 0 for none.
    [[nodiscard]] std::int64_t take_longest_ns() noexcept { return longest_ns_.exchange(0); }
    [[nodiscard]] std::uint64_t thread_id() const noexcept { return thread_id_.load(std::memory_order_acquire); }

private:
    static void body(void* self);
    std::mutex mutex_;
    std::condition_variable wake_, done_;
    std::function<void()> job_;
    bool pending_ = false, quit_ = false, running_ = false;
    std::atomic<std::uint64_t> thread_id_{0};
    std::atomic<std::int64_t> longest_ns_{0};
    platform::ThreadHandle thread_;
};

}  // namespace jage::player
