// source: own, manual 26 "Prewarm"
#include "replay_lanes.hpp"
#include "stop_at_exit.hpp"

#include <algorithm>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <vector>

#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::player::detail {

ReplayLook ReplayLook::of_the_machine() noexcept { return {platform::system_cpu_times(), platform::free_memory_bytes(), platform::monotonic_ns()}; }

void ReplayWidth::look(const ReplayLook& now, std::int64_t worked_ns) noexcept {
    if (start_bytes_ && now.free_bytes && *start_bytes_ > *now.free_bytes && *start_bytes_ - *now.free_bytes > *now.free_bytes) { lanes_ = 1; return; }
    const std::int64_t wall = now.now_ns - last_.now_ns;
    if (!now.cpu.known || !last_.cpu.known || wall < kBetweenNs) return;
    const std::int64_t idle = std::max<std::int64_t>((now.cpu.total_ns - last_.cpu.total_ns) - (now.cpu.busy_ns - last_.cpu.busy_ns), 0);
    // the lanes at work and a further one for each idle core, but one that stays for the frame
    const std::int64_t room = (idle + worked_ns - last_worked_ns_) / wall - 1;
    // with no core idle a lane at work may only be waiting for one: half of them go
    lanes_ = static_cast<std::uint32_t>(std::clamp<std::int64_t>(idle * 2 < wall ? std::min<std::int64_t>(room, lanes_ / 2) : room, 1, most_));
    last_ = now;
    last_worked_ns_ = worked_ns;
}

struct ReplayLanes::Run {
    ReplayLanes& of;
    const std::size_t count;
    const std::function<void(std::size_t)>& body;
    const std::function<bool()>& step;
    std::mutex mutex;
    std::condition_variable changed;
    std::size_t next = 0;
    std::uint32_t at_work = 0;
    std::int64_t since_ns = 0;  // at_work stands since then
    bool ended = false;
    struct Lane { Run* run; std::uint32_t index; platform::ThreadHandle thread; };
    std::vector<std::unique_ptr<Lane>> beside;
    bool no_more = false;  // the system started no further thread
    const bool uncounted = rhi::compiles_uncounted();

    // Under the mutex.
    void work(std::int32_t more) {
        const std::int64_t now = platform::monotonic_ns();
        of.worked_ns_ += static_cast<std::int64_t>(at_work) * (now - since_ns);
        since_ns = now;
        at_work = static_cast<std::uint32_t>(static_cast<std::int32_t>(at_work) + more);
        of.seen_ = std::max(of.seen_, at_work);
    }
    void widen() {
        while (!no_more && !ended && next < count && beside.size() + 1 < std::min<std::size_t>(of.width_.lanes(), count)) {
            auto lane = std::make_unique<Lane>(Lane{this, static_cast<std::uint32_t>(beside.size() + 1), {}});
            no_more = !platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, [](void* self) {
                Lane& mine = *static_cast<Lane*>(self);
                platform::set_current_thread_name("jage-pipelines");
                StopAtExit::waited_for();
                (void)platform::set_current_thread_priority(platform::ThreadPriority::Low);
                std::optional<rhi::UncountedCompiles> beside_play;
                if (mine.run->uncounted) beside_play.emplace();
                mine.run->go(mine.index);
            }, lane.get(), lane->thread);
            if (!no_more) beside.push_back(std::move(lane));
        }
    }
    void go(std::uint32_t index) {
        std::unique_lock lock(mutex);
        while (!ended && next < count) {
            if (index >= of.width_.lanes()) { changed.wait(lock); continue; }
            lock.unlock();
            const bool on = step();
            lock.lock();
            if (!on) ended = true;
            if (ended || next >= count) break;
            const std::size_t i = next++;
            work(1);
            lock.unlock();
            body(i);
            const ReplayLook now = of.look_();
            lock.lock();
            work(-1);
            const std::uint32_t before = of.width_.lanes();
            of.width_.look(now, of.worked_ns_);
            if (of.width_.lanes() > before) changed.notify_all();
            widen();
        }
        changed.notify_all();
    }
};

bool ReplayLanes::run(std::size_t count, const std::function<void(std::size_t)>& body, const std::function<bool()>& step) {
    Run run{*this, count, body, step, {}, {}, 0, 0, platform::monotonic_ns(), false, {}, false};
    {
        const std::lock_guard lock(run.mutex);
        run.widen();
    }
    run.go(0);
    for (const std::unique_ptr<Run::Lane>& lane : run.beside) platform::join_thread(lane->thread);
    return !run.ended;
}

}  // namespace jage::player::detail
