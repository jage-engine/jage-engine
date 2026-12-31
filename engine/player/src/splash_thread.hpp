#pragma once
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>

#include "jage/platform/thread.hpp"

// The splash's own thread `jage-splash` (manual 26, "The splash's thread"): every call comes from the window's thread, and a
// call that arrives through the pump of one of its own waits (a surface loss, a stop) never starts, joins or frees the thread.
namespace jage::player {

class SplashThread {
public:
    using Frame = void (*)(void* user);  // one of the thread's frames
    using Pump = void (*)(void* user);   // the window's messages, pumped while a wait runs
    using Drop = void (*)(void* user);   // what goes with the surface, called while no frame runs

    SplashThread() = default;
    ~SplashThread();
    SplashThread(const SplashThread&) = delete;
    SplashThread& operator=(const SplashThread&) = delete;

    // A thread that calls `frame` until stopped; lockstep: one frame for each tick(). False while one runs or a wait pumps.
    [[nodiscard]] bool start(Frame frame, void* user, bool lockstep);
    void tick(Pump pump = nullptr, void* user = nullptr);  // lockstep: the frame for the game frame that ran, waited for
    void stop(Pump pump = nullptr, void* user = nullptr);  // no more frames, the thread joined

    // The window's surface goes: the frame in flight ends, `drop` runs, then the thread presents again (after the wait that
    // pumped this one); a thread that was being stopped stays stopped.
    void surface_lost(Drop drop, void* user);
    [[nodiscard]] bool running() const noexcept { return run_ != nullptr && !halted_; }  // frames go on
    [[nodiscard]] bool idle() const noexcept { return run_ == nullptr && waits_ == 0; }    // start() takes a new thread
    [[nodiscard]] std::uint64_t starts() const noexcept { return starts_; }                // threads started so far

private:
    struct Run {
        Frame frame = nullptr;
        void* user = nullptr;
        bool lockstep = false, stop = false, ended = false;
        std::uint64_t ticks = 0, done = 0;  // lockstep: ticks asked for, frames run for them
        std::mutex mutex;
        std::condition_variable wake;
        platform::ThreadHandle thread;
    };
    static void body(void* run);
    [[nodiscard]] bool launch();
    void halt();  // the thread asked to end and waited for without a pump; joined by the wait above or by the caller
    void join();
    std::unique_ptr<Run> run_;
    Frame frame_ = nullptr;
    void* user_ = nullptr;
    bool lockstep_ = false;
    int waits_ = 0;          // tick() and stop() waits under way on this thread, each pumping
    bool halted_ = false;    // a call from inside a wait's pump ended the thread; the wait joins it
    bool restart_ = false;   // and a surface loss wants it back once the wait is over
    std::uint64_t starts_ = 0;
};

}  // namespace jage::player
