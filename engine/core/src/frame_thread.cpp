#include "jage/core/frame_thread.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <set>

#include "jage/core/diagnostics.hpp"

namespace jage::core {
namespace {

constinit thread_local std::string_view t_frame_thread;
constinit thread_local unsigned t_allowed = 0;
constinit thread_local unsigned t_waits = 0;

struct Waits {
    std::mutex mutex;
    FrameLoadWaits seen;
    std::set<std::string, std::less<>> warned;
};
Waits& waits() {
    static Waits* const w = new Waits;  // never destroyed: a thread may end its wait after exit() began
    return *w;
}

std::int64_t now_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

}  // namespace

FrameThread::FrameThread(std::string_view name) noexcept : outer_(t_frame_thread) { t_frame_thread = name; }
FrameThread::~FrameThread() { t_frame_thread = outer_; }

BlockingLoad::BlockingLoad(Why, bool on) noexcept : on_(on) { if (on_) ++t_allowed; }
BlockingLoad::~BlockingLoad() { if (on_) --t_allowed; }

bool on_frame_thread() noexcept { return !t_frame_thread.empty() && t_allowed == 0; }

LoadWait::LoadWait(std::string_view what, std::string_view which) {
    if (!on_frame_thread()) return;
    counts_ = t_waits++ == 0;
    if (!counts_) { --t_waits; return; }
    what_ = what;
    which_ = which;
    began_ = now_ns();
}

LoadWait::~LoadWait() {
    if (!counts_) return;
    --t_waits;
    const std::int64_t took = now_ns() - began_;
    bool first = false;
    {
        Waits& w = waits();
        const std::lock_guard lock(w.mutex);
        ++w.seen.count;
        w.seen.total_ns += took;
        if (took >= w.seen.longest_ns) { w.seen.longest_ns = took; w.seen.longest = which_.empty() ? what_ : what_ + ", " + which_; }
        if (std::string cause = which_.empty() ? what_ : what_ + ", " + which_; w.seen.causes.size() < 64 && std::find(w.seen.causes.begin(), w.seen.causes.end(), cause) == w.seen.causes.end())
            w.seen.causes.push_back(std::move(cause));
        first = w.warned.insert(what_).second;
    }
    if (!first) return;
    char ms[32];
    std::snprintf(ms, sizeof ms, "%.2f", static_cast<double>(took) / 1e6);
    emit(Severity::Warning, "core", std::string(kLoadWaitPrefix) + std::string(t_frame_thread) + " for " + ms + " ms: " + what_ + (which_.empty() ? std::string() : ", " + which_) + " (manual 05)");
}

FrameLoadWaits frame_load_waits() {
    Waits& w = waits();
    const std::lock_guard lock(w.mutex);
    return w.seen;
}

void reset_frame_load_waits() {
    Waits& w = waits();
    const std::lock_guard lock(w.mutex);
    w.seen = {};
    w.warned.clear();
}

}  // namespace jage::core
