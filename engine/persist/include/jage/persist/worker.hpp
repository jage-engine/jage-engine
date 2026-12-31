#pragma once
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>

#include "jage/platform/thread.hpp"

namespace jage::persist {

// One background thread: jobs in, results back to the main thread.
class Worker {
public:
    Worker() { started_ = platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{1} << 20, &Worker::main, this, thread_); }
    ~Worker() {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        if (started_) platform::join_thread(thread_);
    }
    void post(std::function<void()> job) {
        {
            std::lock_guard lock(mutex_);
            jobs_.push_back(std::move(job));
        }
        wake_.notify_one();
    }
    [[nodiscard]] std::size_t pending() {
        std::lock_guard lock(mutex_);
        return jobs_.size() + (busy_ ? 1 : 0);
    }
private:
    static void main(void* self) { static_cast<Worker*>(self)->run(); }
    void run() {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [&] { return stop_ || !jobs_.empty(); });
                if (jobs_.empty()) return;
                job = std::move(jobs_.front());
                jobs_.pop_front();
                busy_ = true;
            }
            job();
            std::lock_guard lock(mutex_);
            busy_ = false;
        }
    }
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> jobs_;
    platform::ThreadHandle thread_{};
    bool started_ = false, stop_ = false, busy_ = false;
};

}  // namespace jage::persist
