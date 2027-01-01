// source: own, manual 26 "Process end"
#include "stop_at_exit.hpp"

#include <cstdlib>
#include <mutex>
#include <utility>
#include <vector>

namespace jage::player::detail {

namespace {
struct Live {
    std::mutex mutex;
    std::vector<const StopAtExit*> stops;
};
Live& live() {
    static Live* const l = new Live;  // never destroyed: a host may end beside the process
    return *l;
}
constinit thread_local bool t_waited_for = false;
}  // namespace

StopAtExit::StopAtExit(std::function<void()> stop) : stop_(std::move(stop)) {
    {
        Live& l = live();
        const std::lock_guard lock(l.mutex);
        l.stops.push_back(this);
    }
    (void)std::atexit(&stop_all);  // not under the mutex: a C runtime may hold one lock here and around stop_all
}

StopAtExit::~StopAtExit() {
    Live& l = live();
    const std::lock_guard lock(l.mutex);
    if (std::erase(l.stops, this) != 0) stop_();
}

void StopAtExit::waited_for() noexcept { t_waited_for = true; }

void StopAtExit::stop_all() noexcept {
    if (t_waited_for) return;
    Live& l = live();
    const std::lock_guard lock(l.mutex);
    for (const StopAtExit* each : std::exchange(l.stops, {})) each->stop_();
}

}  // namespace jage::player::detail
