#pragma once
// source: own, manual 15 "Scene clipmap"
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <utility>

#include "jage/jobs/jobs.hpp"
#include "jage/platform/thread.hpp"

namespace jage::renderer {
// A pool with only its caller has no thread to take a background job.
class BackgroundReader {
public:
    ~BackgroundReader() {
        if (!thread_.joinable) return;
        { const std::lock_guard lock(mutex_); stop_ = true; }
        wake_.notify_one();
        platform::join_thread(thread_);
    }

    bool submit(std::function<void()> read) {
        const std::lock_guard lock(mutex_);
        const auto run = [](void* arg) { static_cast<BackgroundReader*>(arg)->serve(); };
        if (!thread_.joinable && !platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, run, this, thread_)) return false;
        queue_.push_back(std::move(read));
        wake_.notify_one();
        return true;
    }

private:
    void serve() {
        const jobs::BackgroundScope background;
        std::unique_lock lock(mutex_);
        for (;;) {
            wake_.wait(lock, [this] { return stop_ || !queue_.empty(); });
            if (stop_) return;
            auto next = std::move(queue_.front());
            queue_.pop_front();
            lock.unlock();
            next();
            lock.lock();
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    platform::ThreadHandle thread_;
    std::deque<std::function<void()>> queue_;
    bool stop_ = false;
};

}  // namespace jage::renderer
