// The splash's own thread (manual 26, "The splash's thread").
#include "splash_thread.hpp"

#include <chrono>

#include "jage/core/diagnostics.hpp"

namespace jage::player {

SplashThread::~SplashThread() { stop(); }

void SplashThread::body(void* p) {
    platform::set_current_thread_name("jage-splash");
    if (!platform::set_current_thread_priority(platform::ThreadPriority::High))
        core::emit(core::Severity::Info, "player", "the splash thread keeps its priority: the system refused High");
    Run& r = *static_cast<Run*>(p);
    for (;;) {
        {
            std::unique_lock lock(r.mutex);
            if (r.lockstep) r.wake.wait(lock, [&r] { return r.stop || r.ticks > r.done; });
            if (r.stop) {
                r.ended = true;
                r.wake.notify_all();
                return;
            }
        }
        r.frame(r.user);
        if (r.lockstep) {
            const std::lock_guard lock(r.mutex);
            ++r.done;
            r.wake.notify_all();
        }
    }
}

bool SplashThread::launch() {
    run_ = std::make_unique<Run>();
    run_->frame = frame_;
    run_->user = user_;
    run_->lockstep = lockstep_;
    halted_ = false;
    if (!platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{1} << 20, &SplashThread::body, run_.get(), run_->thread)) {
        run_.reset();
        return false;
    }
    ++starts_;
    return true;
}

bool SplashThread::start(Frame frame, void* user, bool lockstep) {
    if (!idle() || frame == nullptr) return false;
    frame_ = frame;
    user_ = user;
    lockstep_ = lockstep;
    restart_ = false;
    return launch();
}

void SplashThread::halt() {
    Run& r = *run_;
    std::unique_lock lock(r.mutex);
    r.stop = true;
    r.wake.notify_all();
    r.wake.wait(lock, [&r] { return r.ended; });
    halted_ = true;
}

void SplashThread::join() {
    platform::join_thread(run_->thread);
    run_.reset();
    halted_ = false;
}

void SplashThread::tick(Pump pump, void* user) {
    if (!run_ || !run_->lockstep || waits_ > 0 || halted_) return;
    Run& r = *run_;
    ++waits_;
    bool ended = false;
    {
        std::unique_lock lock(r.mutex);
        ++r.ticks;
        r.wake.notify_all();
        while (r.done < r.ticks && !r.ended) {
            if (pump == nullptr) { r.wake.wait(lock); continue; }
            lock.unlock();
            pump(user);
            lock.lock();
            (void)r.wake.wait_for(lock, std::chrono::milliseconds(1));
        }
        ended = r.ended;
    }
    --waits_;
    if (!ended) return;
    // a surface loss or a stop came through the pump: this wait joins, and a surface loss gets its thread back
    join();
    if (restart_) {
        restart_ = false;
        if (!launch()) core::emit(core::Severity::Error, "player", "the splash's thread could not start again");
    }
}

void SplashThread::stop(Pump pump, void* user) {
    restart_ = false;
    if (!run_) return;
    if (waits_ > 0) {
        if (!halted_) halt();
        return;
    }
    if (!halted_) {
        Run& r = *run_;
        ++waits_;
        {
            std::unique_lock lock(r.mutex);
            r.stop = true;
            r.wake.notify_all();
            while (!r.ended) {
                if (pump == nullptr) { r.wake.wait(lock); continue; }
                lock.unlock();
                pump(user);
                lock.lock();
                (void)r.wake.wait_for(lock, std::chrono::milliseconds(1));
            }
        }
        --waits_;
    }
    join();
}

void SplashThread::surface_lost(Drop drop, void* user) {
    if (!run_) {
        drop(user);
        return;
    }
    bool stopping = halted_;
    if (!stopping) {
        const std::lock_guard lock(run_->mutex);
        stopping = run_->stop;
    }
    if (!halted_) halt();
    drop(user);
    if (waits_ > 0) {
        restart_ = restart_ || !stopping;
        return;
    }
    join();
    if (!stopping && !launch()) core::emit(core::Severity::Error, "player", "the splash's thread could not start again");
}

}  // namespace jage::player
