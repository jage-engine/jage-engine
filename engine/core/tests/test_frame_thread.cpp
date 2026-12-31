#include "jage/core/frame_thread.hpp"

#include <chrono>
#include <string>
#include <thread>

#include "jage/core/diagnostics.hpp"
#include "jage/test/test.hpp"

namespace {
namespace c = jage::core;

struct Warned {
    int count = 0;
    std::string last;
    Warned() { c::set_diagnostic_sink(&take, this); c::reset_frame_load_waits(); }
    ~Warned() { c::set_diagnostic_sink(nullptr, nullptr); c::reset_frame_load_waits(); }
    static void take(const c::Diagnostic& d, void* user) {
        auto& w = *static_cast<Warned*>(user);
        if (d.severity != c::Severity::Warning) return;
        ++w.count;
        w.last.assign(d.message);
    }
};
void wait_for(std::string_view what) {
    const c::LoadWait held(what);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
}
}  // namespace

// A wait for loading on a thread that runs frames is counted every time and named once a cause; elsewhere it costs nothing.
JAGE_TEST(frame_thread, a_loading_wait_on_a_frame_is_counted_and_named_once_a_cause) {
    Warned seen;
    wait_for("a chunk");
    JAGE_CHECK(c::frame_load_waits().count == 0 && seen.count == 0);
    {
        const c::FrameThread frame("the test's frame");
        JAGE_CHECK(c::on_frame_thread());
        wait_for("a chunk");
        wait_for("a chunk");
        wait_for("a texture");
        std::thread([] { wait_for("a chunk"); }).join();
    }
    const c::FrameLoadWaits w = c::frame_load_waits();
    JAGE_CHECK(w.count == 3 && w.longest_ns >= 2'000'000 && w.total_ns >= 6'000'000 && !w.longest.empty());
    JAGE_CHECK(seen.count == 2 && seen.last.starts_with(c::kLoadWaitPrefix) && seen.last.find("the test's frame") != std::string::npos && seen.last.find("a texture") != std::string::npos);
    JAGE_CHECK(!c::on_frame_thread());
}

// A wait inside a wait is one wait, and the three named reasons allow it.
JAGE_TEST(frame_thread, a_nested_wait_counts_once_and_an_allowed_one_not_at_all) {
    Warned seen;
    const c::FrameThread frame("the test's frame");
    {
        const c::LoadWait outer("the world");
        wait_for("a chunk of it");
    }
    JAGE_CHECK(c::frame_load_waits().count == 1 && c::frame_load_waits().longest == "the world");
    {
        const c::BlockingLoad allowed(c::BlockingLoad::Why::Teardown);
        JAGE_CHECK(!c::on_frame_thread());
        wait_for("the last chunk");
    }
    {
        const c::BlockingLoad off(c::BlockingLoad::Why::FixedClockRun, false);
        wait_for("a chunk on the wall clock");
    }
    JAGE_CHECK(c::frame_load_waits().count == 2 && seen.count == 2);
}
