#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/version.hpp"
#include "jage/editor/app.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/start_window.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "start_window.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;

namespace {

constexpr ed::StartStep kSteps[] = {ed::StartStep::Program, ed::StartStep::Graphics, ed::StartStep::Interface, ed::StartStep::Window, ed::StartStep::Project};

ed::StartStep step_of(jage::ui::HostStart part) {
    return part == jage::ui::HostStart::Device ? ed::StartStep::Graphics : part == jage::ui::HostStart::Interface ? ed::StartStep::Interface : ed::StartStep::Window;
}

// The picture for a person who looks at the run's files.
void keep_picture(const char* variable, const std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t height) {
    std::string file;
    if (!p::get_env(variable, file) || file.empty()) return;
    jage::assets::Image image;
    image.width = width;
    image.height = height;
    image.pixels = rgba;
    JAGE_CHECK(p::write_file(file, jage::assets::encode_png(image)));
}

}  // namespace

JAGE_TEST(start_window, the_steps_come_in_their_order_and_the_bar_grows_with_each) {
    JAGE_CHECK(std::size(kSteps) == ed::kStartSteps);
    double before = 0;
    for (const ed::StartStep step : kSteps) {
        JAGE_CHECK(ed::start_share(step) > before && ed::start_share(step) < 1 && !ed::start_line(step, {}).empty());
        before = ed::start_share(step);
    }
    JAGE_CHECK(ed::start_line(ed::StartStep::Project, "Orbit") == "Opening Orbit" && ed::start_line(ed::StartStep::Project, {}) == "Opening the start view");
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::vector<ed::StartStep> told;
    std::string error;
    JAGE_CHECK(app.init(error, [&told](jage::ui::HostStart part) { told.push_back(step_of(part)); }));
    JAGE_CHECK((told == std::vector<ed::StartStep>{ed::StartStep::Graphics, ed::StartStep::Interface, ed::StartStep::Window}));
}

JAGE_TEST(start_window, the_picture_has_the_line_and_the_bar_at_every_scale) {
    for (const float scale : {1.0f, 1.5f, 2.0f}) {
        const auto w = static_cast<std::uint32_t>(ed::kStartPictureWidth * scale), h = static_cast<std::uint32_t>(std::lround(ed::kStartPictureHeight * scale));
        ed::StartPicture picture(ed::editor_start_picture(), std::string(jage::core::version_name()));
        ed::StartPicture other(ed::editor_start_picture(), "9.9.9");
        std::vector<std::uint8_t> rgba, without_line, newer;
        JAGE_CHECK(picture.paint(w, h, scale, rgba) && rgba.size() == std::size_t{w} * h * 4 && other.paint(w, h, scale, newer));
        if (rgba.size() != std::size_t{w} * h * 4) return;
        without_line = rgba;
        // the version is drawn and nothing else depends on it
        std::size_t top = h, bottom = 0, left = w;
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x)
                if (!std::equal(&rgba[(std::size_t{y} * w + x) * 4], &rgba[(std::size_t{y} * w + x) * 4] + 4, &newer[(std::size_t{y} * w + x) * 4])) {
                    top = std::min<std::size_t>(top, y); bottom = std::max<std::size_t>(bottom, y); left = std::min<std::size_t>(left, x);
                }
        JAGE_CHECK(top < bottom && static_cast<float>(bottom) < 62 * scale && static_cast<float>(top) > 36 * scale && static_cast<float>(left) > 500 * scale);

        std::uint32_t first = 0, rows = 0;
        picture.paint_line("Opening Orbit", 0.5, rgba, first, rows);
        JAGE_CHECK(first > h / 2 && first + rows == h && std::equal(rgba.begin(), rgba.begin() + static_cast<std::ptrdiff_t>(std::size_t{first} * w * 4), without_line.begin()));
        const auto bar = [&](double at) { const std::uint8_t* const pixel = &rgba[(std::size_t{h - 1} * w + static_cast<std::size_t>(at * w)) * 4]; return pixel[0] == 0x7A && pixel[1] == 0xCE && pixel[2] == 0x2A; };
        JAGE_CHECK(bar(0) && bar(0.49) && !bar(0.51) && !bar(0.99));
        const std::vector<std::uint8_t> once = rgba;
        picture.paint_line("Loading the interface", 0.75, rgba, first, rows);
        JAGE_CHECK(rgba != once);
        picture.paint_line("Opening Orbit", 0.5, rgba, first, rows);
        JAGE_CHECK(rgba == once);  // nothing of an earlier line stays
        if (scale == 2.0f) keep_picture("JAGE_START_WINDOW_PICTURE", rgba, w, h);
        // a name as long as it likes ends before the maker's line, and one the font cannot spell becomes a plain line
        picture.paint_line("Opening " + std::string(400, 'W'), 0.5, rgba, first, rows);
        const auto maker_left = static_cast<std::uint32_t>(560 * scale);
        bool clear = true;
        for (std::uint32_t y = first; y < h - static_cast<std::uint32_t>(5 * scale); ++y)
            clear = clear && std::equal(&rgba[(std::size_t{y} * w + maker_left) * 4], &rgba[std::size_t{y + 1} * w * 4 - 4], &once[(std::size_t{y} * w + maker_left) * 4]);
        JAGE_CHECK(clear);
        JAGE_CHECK(picture.spelled("Opening Orbit") == "Opening Orbit" && picture.spelled("Opening \xE8\xBB\x8C\xE9\x81\x93") == "Opening the project");
    }
}

JAGE_TEST(start_window, a_headless_editor_shows_none) {
    const jage::core::Command* const editor = jage::core::find_command("editor");
    JAGE_CHECK(editor != nullptr);
    if (editor == nullptr) return;
    const std::string_view args[] = {"--headless", "--frames", "1"};
    JAGE_CHECK(editor->fn(args) == 0);
    const p::StartWindowState state = p::start_window_state();
    JAGE_CHECK(!state.open && state.shown_ns == 0);
}

JAGE_TEST(start_window, it_stands_until_the_editors_window_has_its_first_picture) {
    if (!jage::test::windows_allowed()) { std::printf("    runs without a window: no start window\n"); return; }
    ed::EditorStart start;
    start.open(nullptr);
    JAGE_CHECK(p::start_window_state().open);
    ed::Session s;
    s.autosave_enabled = false;
    s.persons_run = s.start_view = true;
    ed::EditorApp app(s, false);
    std::string error;
    const bool up = app.init(error, [&start](jage::ui::HostStart part) { start.step(step_of(part)); });
    JAGE_CHECK(up);
    if (!up) return;
    start.step(ed::StartStep::Project);
    for (const jage::test::HangDeadline wait(10); wait.open() && !p::start_window_state().shown;) p::sleep_ns(2'000'000);
    const p::StartWindowState before = p::start_window_state();
    JAGE_CHECK(before.open && before.shown && before.line == "Opening the start view" && before.share == ed::start_share(ed::StartStep::Project));
    std::vector<std::uint8_t> rgba;
    std::uint32_t width = 0, height = 0;
    JAGE_CHECK(p::start_window_pixels(rgba, width, height) && rgba.size() == std::size_t{width} * height * 4);
    keep_picture("JAGE_START_WINDOW_SHOWN", rgba, width, height);
    JAGE_CHECK(app.frame(0.016f) && app.repaints() > 0 && p::start_window_state().open);
    std::string window_line, frame_line;
    start.shown(p::wall_ns() / 1000000 - 60000, window_line, frame_line);
    JAGE_CHECK(!p::start_window_state().open && window_line.starts_with("start: window ") && frame_line.starts_with("start: first picture 60."));
}
