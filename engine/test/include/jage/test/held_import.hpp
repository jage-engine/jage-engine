#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <semaphore>
#include <string>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/core/frame_thread.hpp"

namespace jage::test {
// A synchronous regression must fail the check, never deadlock the test thread.
class HeldImport {
    struct Stop {
        std::string path;
        std::binary_semaphore entered{0}, resume{0};
        std::atomic<bool> worker{false};
    };
    inline static std::mutex mutex_;
    inline static std::shared_ptr<Stop> active_;
    std::shared_ptr<Stop> stop_ = std::make_shared<Stop>();
public:
    explicit HeldImport(std::string path) {
        stop_->path = std::move(path);
        { const std::lock_guard lock(mutex_); active_ = stop_; }
        assets::detail::import_pause.store([](std::string_view input) {
            std::shared_ptr<Stop> stop;
            {
                const std::lock_guard lock(mutex_);
                if (!active_ || active_->path != input) return;
                stop = std::move(active_);
            }
            stop->worker.store(!core::on_frame_thread());
            stop->entered.release();
            if (!stop->worker.load()) return;
            if (!stop->resume.try_acquire_for(std::chrono::seconds(30))) stop->worker.store(false);
        });
        core::reset_frame_load_waits();
    }
    bool waiting() const { return stop_->worker.load(); }
    bool entered() const { return stop_->entered.try_acquire_for(std::chrono::seconds(10)) && waiting(); }
    void release() {
        assets::detail::import_pause.store(nullptr);
        { const std::lock_guard lock(mutex_); active_.reset(); }
        if (stop_) stop_->resume.release();
        stop_.reset();
    }
    ~HeldImport() { release(); }
};
}  // namespace jage::test
