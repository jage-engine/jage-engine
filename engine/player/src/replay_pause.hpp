#pragma once
#include <condition_variable>
#include <cstdint>
#include <mutex>

#include "jage/rhi/rhi.hpp"

namespace jage::player::detail {

// The pipeline list made beside play stands back for the pipelines play itself asks for (manual 26, "Prewarm").
class ReplayPause {
public:
    void begin() {
        const std::lock_guard lock(mutex_);
        asked_ = finished_ = pauses_ = 0;
        ended_ = false;
    }
    void end() {
        {
            const std::lock_guard lock(mutex_);
            ended_ = true;
        }
        changed_.notify_all();
    }
    // The frame's thread, every frame: what play handed its workers so far, and how much of it is not finished.
    void play_asked(std::uint64_t asked, std::uint64_t unfinished) {
        const std::uint64_t finished = asked > unfinished ? asked - unfinished : 0;
        {
            const std::lock_guard lock(mutex_);
            if (asked == asked_ && finished == finished_) return;
            asked_ = asked;
            finished_ = finished;
        }
        changed_.notify_all();
    }
    // With what the world holds out of view: it holds the list only after a frame that drew the world, as no other asks for more of it.
    void play_asked(const rhi::LazyWork& drawn, const rhi::LazyWork& unseen, bool drew_world) {
        play_asked(drawn.asked + unseen.asked, drawn.unfinished + (drew_world ? unseen.unfinished : 0));
    }
    // A thread of the list, before each pipeline: waits for what play had asked for by now, not for what it asks meanwhile. False: the run ends.
    [[nodiscard]] bool pass() {
        std::unique_lock lock(mutex_);
        const std::uint64_t by_now = asked_;
        // a worker that is replaced counts from nothing again
        const auto may_go_on = [&] { return ended_ || finished_ >= by_now || asked_ < by_now; };
        if (!may_go_on()) {
            ++pauses_;
            changed_.wait(lock, may_go_on);
        }
        return !ended_;
    }
    [[nodiscard]] std::uint64_t pauses() const {
        const std::lock_guard lock(mutex_);
        return pauses_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::uint64_t asked_ = 0, finished_ = 0, pauses_ = 0;
    bool ended_ = false;
};

}  // namespace jage::player::detail
