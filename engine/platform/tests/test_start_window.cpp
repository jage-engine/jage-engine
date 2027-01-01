#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/application.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/start_window.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace p = jage::platform;

namespace {

// Blue, and as many green columns in the last ten rows as the share says.
class Bands final : public p::StartWindowPainter {
public:
    bool paint(std::uint32_t width, std::uint32_t height, float, std::vector<std::uint8_t>& rgba) override {
        width_ = width;
        height_ = height;
        rgba.resize(std::size_t{width} * height * 4);
        for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) { rgba[i] = 0; rgba[i + 1] = 0; rgba[i + 2] = 255; rgba[i + 3] = 255; }
        return true;
    }
    void paint_line(std::string_view, double share, std::vector<std::uint8_t>& rgba, std::uint32_t& first, std::uint32_t& rows) override {
        rows = 10;
        first = height_ - rows;
        for (std::uint32_t y = first; y < height_; ++y)
            for (std::uint32_t x = 0; x < width_; ++x) rgba[(std::size_t{y} * width_ + x) * 4 + 1] = x < share * width_ ? 255 : 0;
    }

private:
    std::uint32_t width_ = 0, height_ = 0;
};

p::StartWindowDesc bands() {
    p::StartWindowDesc desc;
    desc.title = "jage start window";
    desc.painter = std::make_unique<Bands>();
    return desc;
}

bool comes() {
    for (const jage::test::HangDeadline wait(10); wait.open() && !p::start_window_state().shown;) p::sleep_ns(2'000'000);
    return p::start_window_state().shown;
}

}  // namespace

JAGE_TEST(window, a_start_window_stands_before_the_window_system_is_up_and_its_bar_never_goes_back) {
    if (!jage::test::windows_allowed()) { std::printf("    runs without a window: no start window\n"); return; }
    JAGE_CHECK(p::open_start_window(bands()) && !p::open_start_window(bands()));  // one at a time
    p::set_start_window_line("first", 0.5);
    JAGE_CHECK(comes());
    const p::StartWindowState first = p::start_window_state();
    JAGE_CHECK(first.scale > 0 && first.width == static_cast<std::uint32_t>(720 * first.scale + 0.5f) && first.height == static_cast<std::uint32_t>(405 * first.scale + 0.5f));
    p::set_start_window_line("second", 0.25);
    const p::StartWindowState second = p::start_window_state();
    JAGE_CHECK(second.line == "second" && second.share == 0.5);
    p::set_start_window_line("third", 0.75);

    JAGE_CHECK(p::init());
    p::WindowDesc d;
    d.title = "jage behind its start window";
    d.width = 900;
    d.height = 600;
    const p::WindowId w = p::create_window(d);
    JAGE_CHECK(w != 0);
    p::raise_start_window(p::native_surface(w));
    for (int i = 0; i < 20; ++i) { std::vector<p::Event> events; (void)p::poll_events(events); p::sleep_ns(5'000'000); }
    std::vector<std::uint8_t> rgba;
    std::uint32_t width = 0, height = 0;
    JAGE_CHECK(p::start_window_pixels(rgba, width, height) && rgba.size() == std::size_t{width} * height * 4);
    if (!rgba.empty()) {
        const auto green = [&](double at) { return rgba[(std::size_t{height - 1} * width + static_cast<std::size_t>(at * width)) * 4 + 1]; };
        JAGE_CHECK(green(0.74) == 255 && green(0.76) == 0);
    }
    p::WindowState state;
    JAGE_CHECK(p::window_state(w, state));
    p::close_start_window();
    const p::StartWindowState after = p::start_window_state();
    JAGE_CHECK(!after.open && !after.shown && after.shown_ns != 0);
    p::close_start_window();  // a second time is nothing
    JAGE_CHECK(p::open_start_window(bands()) && comes());
    p::release_start_window();
    JAGE_CHECK(!p::start_window_state().open && p::open_start_window(bands()) && comes());  // the next one comes after the last has gone
    p::close_start_window();
    p::destroy_window(w);
    p::shutdown();
}

JAGE_TEST(window, no_start_window_in_batch_mode) {
    const bool before = p::batch_mode();
    const std::int64_t earlier = p::start_window_state().shown_ns;  // of a window an earlier test closed
    p::set_batch_mode(true);
    JAGE_CHECK(!p::open_start_window(bands()));
    p::set_start_window_line("nobody reads it", 1);
    p::raise_start_window({});
    p::close_start_window();
    const p::StartWindowState state = p::start_window_state();
    JAGE_CHECK(!state.open && !state.shown && state.shown_ns == earlier && state.line != "nobody reads it");
    p::set_batch_mode(before);
}

#if defined(__APPLE__)
JAGE_TEST(fatal_alert, the_start_window_is_gone_when_a_message_opens) {
    if (!jage::test::windows_allowed()) return;
    JAGE_CHECK(p::open_start_window(bands()) && comes());
    JAGE_CHECK(p::set_env("JAGE_TEST_SHORT_FATAL_ALERT", "1"));
    JAGE_CHECK(p::fatal_message_box("JAGE", "a message over a start window"));
    JAGE_CHECK(!p::start_window_state().open && p::unset_env("JAGE_TEST_SHORT_FATAL_ALERT"));
}
#endif
