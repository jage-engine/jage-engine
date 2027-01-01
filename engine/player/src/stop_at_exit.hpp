#pragma once
#include <functional>

namespace jage::player::detail {

// Runs `stop` once: as it is destroyed, or in the C runtime's `exit` before a static object older than this one goes (manual 26, "Process end").
class StopAtExit {
public:
    explicit StopAtExit(std::function<void()> stop);
    ~StopAtExit();  // waits for a `stop` that runs
    StopAtExit(const StopAtExit&) = delete;
    StopAtExit& operator=(const StopAtExit&) = delete;
    // Each thread that a `stop` waits for says so: an exit it calls itself then waits for none.
    static void waited_for() noexcept;

private:
    static void stop_all() noexcept;
    const std::function<void()> stop_;
};

}  // namespace jage::player::detail
