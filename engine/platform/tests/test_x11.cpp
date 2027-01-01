// The X11 window on a virtual X server: what its server sends as a keyboard and a mouse would, through the XTEST extension.
#include <signal.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "jage/platform/app_icon.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"
#include "window_system.hpp"
#include "x11_api.hpp"
#include "x11_keys.hpp"

namespace p = jage::platform;
namespace x = jage::platform::x11;

namespace {

// A second client of the same server, which presses keys and buttons.
struct Hand {
    const x::Api& api = x::api();
    p::Library library;
    x::XDisplay* display = nullptr;
    int (*key)(x::XDisplay*, unsigned, int, unsigned long) = nullptr;
    int (*button)(x::XDisplay*, unsigned, int, unsigned long) = nullptr;
    int (*motion)(x::XDisplay*, int, int, int, unsigned long) = nullptr;
    int (*relative)(x::XDisplay*, int, int, unsigned long) = nullptr;
    Hand() {
        std::string error;
        if (!library.open("libXtst.so.6", error)) return;
        key = reinterpret_cast<decltype(key)>(library.symbol("XTestFakeKeyEvent"));
        button = reinterpret_cast<decltype(button)>(library.symbol("XTestFakeButtonEvent"));
        motion = reinterpret_cast<decltype(motion)>(library.symbol("XTestFakeMotionEvent"));
        relative = reinterpret_cast<decltype(relative)>(library.symbol("XTestFakeRelativeMotionEvent"));
        display = api.XOpenDisplay(nullptr);
    }
    ~Hand() { if (display != nullptr) (void)api.XCloseDisplay(display); }
    [[nodiscard]] bool ready() const { return display != nullptr && key != nullptr && button != nullptr && motion != nullptr && relative != nullptr; }
    void sync() const { (void)api.XSync(display, 0); }
    void tap(unsigned code) const { (void)key(display, code, 1, 0); (void)key(display, code, 0, 0); sync(); }
    void hold(unsigned code, bool down) const { (void)key(display, code, down ? 1 : 0, 0); sync(); }
    void click(unsigned b) const { (void)button(display, b, 1, 0); (void)button(display, b, 0, 0); sync(); }
    void move(int dx, int dy) const { (void)relative(display, dx, dy, 0); sync(); }
    void at(int px, int py) const { (void)motion(display, -1, px, py, 0); sync(); }
};

// evdev's key codes plus 8: the codes of the server's keymap
constexpr unsigned kCodeY = 29, kCodeZ = 52, kCodeE = 26, kCodeGrave = 49, kCodeLeftControl = 37, kCodeUp = 111, kCodeIso = 94;

std::vector<p::Event> pump(double seconds = 0.15) {
    std::vector<p::Event> all, some;
    const std::int64_t start = p::monotonic_ns();
    while (static_cast<double>(p::monotonic_ns() - start) / 1e9 < seconds) {
        p::wait_events(0.02);
        (void)p::poll_events(some);
        all.insert(all.end(), some.begin(), some.end());
    }
    return all;
}
std::vector<p::Event> of(const std::vector<p::Event>& events, p::EventType type) {
    std::vector<p::Event> out;
    for (const p::Event& e : events) if (e.type == type) out.push_back(e);
    return out;
}
std::u32string text_of(const std::vector<p::Event>& events) {
    std::u32string out;
    for (const p::Event& e : of(events, p::EventType::Text)) out += static_cast<char32_t>(e.codepoint);
    return out;
}
bool keyboard(const char* layout) {
    p::ProcessResult r;
    const std::string_view args[] = {"-layout", layout};
    return p::run_process(p::ProgramClass::Toolchain, "setxkbmap", args, r) && r.exit_code == 0;
}

struct Shown {
    p::WindowId id = 0;
    explicit Shown(const char* title, bool resizable = true) {
        if (!jage::test::windows_allowed() || !p::init()) return;
        p::WindowDesc d;
        d.title = title;
        d.width = 400;
        d.height = 300;
        d.resizable = resizable;
        id = p::create_window(d);
        const std::int64_t start = p::monotonic_ns();
        while (!p::window_focused(id) && p::monotonic_ns() - start < 3'000'000'000LL) (void)pump(0.02);
    }
    ~Shown() { p::destroy_window(id); p::shutdown(); }
    [[nodiscard]] x::XWindow handle() const { return reinterpret_cast<x::XWindow>(p::native_surface(id).layer_or_hwnd); }
};

}  // namespace

JAGE_TEST(x11_tables, a_key_is_its_position_and_the_icon_is_its_pixels) {
    JAGE_CHECK(x::key_from_xkb_name("AD06") == p::Key::Y && x::key_from_xkb_name("ESC") == p::Key::Escape && x::key_from_xkb_name("LSGT") == p::Key::Unknown);
    int named = 0;
    for (const auto& image : p::app_icon_images()) {
        std::uint32_t w = 0, h = 0;
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(p::linux_desktop::decode_icon_png(image.png, w, h, rgba) && w == image.size && h == image.size && rgba.size() == std::size_t{w} * h * 4);
        // the dark plate fills the corner and the mark the middle, both opaque
        const std::size_t middle = (std::size_t{h} / 2 * w + w / 2) * 4;
        if (!rgba.empty()) JAGE_CHECK(rgba[3] == 255 && rgba[middle + 3] == 255 && rgba[0] + rgba[1] + rgba[2] < rgba[middle] + rgba[middle + 1] + rgba[middle + 2]);
        ++named;
        std::vector<std::uint8_t> cut(image.png.begin(), image.png.begin() + static_cast<std::ptrdiff_t>(image.png.size() / 2));
        JAGE_CHECK(!p::linux_desktop::decode_icon_png(cut, w, h, rgba));
    }
    JAGE_CHECK(named == 8);
}

// A built game's window takes the icon its build lays beside the program; a folder without one gives the engine's.
JAGE_TEST(x11_tables, a_built_games_window_takes_the_icon_beside_its_program) {
    const jage::test::TempDir dir("x11-icon", false);
    JAGE_CHECK(p::linux_desktop::window_icon_pngs(dir.path(), 256).size() == 6);
    for (const char* size : {"48x48", "512x512"}) {
        const std::string apps = p::join(dir.path(), std::string("icons/hicolor/") + size + "/apps");
        JAGE_CHECK(p::create_directories(apps) && p::write_text(p::join(apps, "com.example.tide.png"), size) && p::write_text(p::join(apps, "readme.txt"), "text"));
    }
    const auto own = p::linux_desktop::window_icon_pngs(dir.path(), 256);
    JAGE_CHECK(own.size() == 1 && std::string(own[0].begin(), own[0].end()) == "48x48");
}

// Keys are positions, text is what the layout types there, a dead key composes, and the layout's change is announced.
JAGE_TEST(x11, keys_are_positions_and_text_follows_the_layout) {
    if (!jage::test::windows_allowed()) return;
    Hand hand;
    JAGE_CHECK(hand.ready() && keyboard("us"));
    Shown w("jage x11 keys");
    JAGE_CHECK(w.id != 0 && p::window_focused(w.id));
    (void)pump();
    JAGE_CHECK(p::key_label(p::Key::Y) == "Y" && p::keyboard_layout().find("English") == 0);
    JAGE_CHECK(keyboard("de"));
    JAGE_CHECK(!of(pump(0.4), p::EventType::KeyboardLayoutChanged).empty());
    std::printf("    layout %s, Y prints %s, the key left of 1 prints %s\n", p::keyboard_layout().c_str(), p::key_label(p::Key::Y).c_str(), p::key_label(p::Key::GraveAccent).c_str());
    JAGE_CHECK(p::keyboard_layout() == "German" && p::key_label(p::Key::Y) == "Z" && p::key_label(p::Key::GraveAccent) == "^" && p::key_label(p::Key::LeftBracket) == "Ü");
    hand.tap(kCodeY);
    std::vector<p::Event> events = pump();
    std::vector<p::Event> downs = of(events, p::EventType::KeyDown);
    JAGE_CHECK(downs.size() == 1 && downs[0].key == p::Key::Y && downs[0].printed == p::Key::Z && !downs[0].repeat && of(events, p::EventType::KeyUp).size() == 1 && text_of(events) == U"z");
    hand.tap(kCodeGrave);
    hand.tap(kCodeE);
    events = pump();
    downs = of(events, p::EventType::KeyDown);
    std::printf("    the dead key and E: %zu presses, %zu characters, the first U+%04X\n", downs.size(), text_of(events).size(), text_of(events).empty() ? 0u : static_cast<unsigned>(text_of(events)[0]));
    JAGE_CHECK(downs.size() == 2 && downs[0].key == p::Key::GraveAccent && downs[1].key == p::Key::E && text_of(events) == U"ê");
    // a shortcut carries its modifier and types nothing; a held key repeats as one press
    hand.hold(kCodeLeftControl, true);
    hand.tap(kCodeZ);
    hand.hold(kCodeLeftControl, false);
    events = pump();
    downs = of(events, p::EventType::KeyDown);
    JAGE_CHECK(downs.size() == 2 && downs[0].key == p::Key::LeftControl && downs[1].key == p::Key::Z && downs[1].mods.control && text_of(events).empty());
    hand.hold(kCodeUp, true);
    (void)pump(0.9);
    events = pump(0.1);
    JAGE_CHECK(p::key_down(p::Key::Up) && of(events, p::EventType::KeyUp).empty() && !of(events, p::EventType::KeyDown).empty() && of(events, p::EventType::KeyDown)[0].repeat);
    hand.hold(kCodeUp, false);
    (void)pump();
    JAGE_CHECK(!p::key_down(p::Key::Up));
    hand.tap(kCodeIso);
    events = pump();
    downs = of(events, p::EventType::KeyDown);
    JAGE_CHECK(downs.size() == 1 && downs[0].key == p::Key::Unknown && downs[0].native_key == kCodeIso && text_of(events) == U"<");
    JAGE_CHECK(keyboard("us"));
    (void)pump();
}

// The mouse: its place in points, its buttons, its wheel, and the captured cursor whose motion goes on past the window's edge.
JAGE_TEST(x11, the_mouse_moves_clicks_scrolls_and_is_captured) {
    if (!jage::test::windows_allowed()) return;
    Hand hand;
    Shown w("jage x11 mouse");
    JAGE_CHECK(hand.ready() && p::window_focused(w.id));
    float x0 = 0, y0 = 0;
    int left = 0, top = 0;
    x::XWindow child = 0;
    (void)hand.api.XTranslateCoordinates(hand.display, w.handle(), hand.api.XDefaultRootWindow(hand.display), 0, 0, &left, &top, &child);
    hand.at(left + 120, top + 90);
    std::vector<p::Event> events = pump();
    p::mouse_position(w.id, x0, y0);
    JAGE_CHECK(!of(events, p::EventType::MouseMove).empty() && x0 == 120.0f && y0 == 90.0f);
    hand.click(1);
    hand.click(3);
    hand.click(8);
    events = pump();
    std::vector<p::Event> downs = of(events, p::EventType::MouseDown);
    JAGE_CHECK(downs.size() == 3 && downs[0].button == p::MouseButton::Left && downs[1].button == p::MouseButton::Right && downs[2].button == p::MouseButton::Button4);
    if (!downs.empty()) JAGE_CHECK(downs[0].x == x0 && downs[0].y == y0);
    hand.click(4);
    hand.click(5);
    hand.click(5);
    hand.click(7);
    float sx = 0, sy = 0;
    for (const p::Event& e : of(pump(), p::EventType::MouseScroll)) { sx += e.x; sy += e.y; }
    JAGE_CHECK(sx == 1.0f && sy == -1.0f);
    // what one step of the mouse moves the free cursor by, the user's acceleration in it, is what it moves a captured one by
    hand.at(left + 120, top + 190);
    hand.move(50, -10);
    (void)pump();
    float step_x = 0, step_y = 0;
    p::mouse_position(w.id, step_x, step_y);
    step_x -= 120;
    step_y -= 190;
    hand.at(left + 120, top + 90);
    (void)pump();
    p::set_cursor_mode(w.id, p::CursorMode::Locked);
    (void)pump();
    float dx = 0, dy = 0;
    for (int i = 0; i < 40; ++i) hand.move(50, -10);
    for (const p::Event& e : of(pump(), p::EventType::MouseMove)) { dx += e.x; dy += e.y; }
    std::printf("    captured: %g %g of 40 steps of %g %g\n", static_cast<double>(dx), static_cast<double>(dy), static_cast<double>(step_x), static_cast<double>(step_y));
    JAGE_CHECK(step_x >= 50.0f && step_y <= -10.0f && dx == 40 * step_x && dy == 40 * step_y && p::cursor_captured(w.id));
    p::set_cursor_mode(w.id, p::CursorMode::None);
    (void)pump();
    float x1 = 0, y1 = 0;
    p::mouse_position(w.id, x1, y1);
    JAGE_CHECK(x1 == x0 && y1 == y0);
    // a confined cursor stays in the window and keeps its position
    p::set_cursor_mode(w.id, p::CursorMode::Confined);
    hand.move(3000, 3000);
    (void)pump();
    p::mouse_position(w.id, x1, y1);
    JAGE_CHECK(x1 <= 400.0f && y1 <= 300.0f && x1 > x0 && y1 > y0);
    p::set_cursor_mode(w.id, p::CursorMode::None);
}

// Another process reads what this one copied and the other way round, a text longer than one answer among them.
JAGE_TEST(x11, the_clipboard_is_shared_with_other_programs) {
    if (!jage::test::windows_allowed()) return;
    Shown w("jage x11 clipboard");
    const jage::test::TempDir dir("clip");
    const std::string file = p::join(dir.path(), "text");
    std::string large;
    for (int i = 0; i < 60000; ++i) large += "Zeile " + std::to_string(i) + " ü\n";
    JAGE_CHECK(p::write_text(file, large));
    p::ProcessResult r;
    // xclip stays behind to serve the text: it must not keep this process's pipe
    const std::string put_command = "xclip -selection clipboard -in '" + file + "' >/dev/null 2>&1";
    const std::string_view put[] = {"-c", put_command};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/bin/sh", put, r) && r.exit_code == 0);
    // it goes into the background before the server has made it the owner
    std::string got;
    const std::int64_t asked = p::monotonic_ns();
    while (!(p::clipboard_text(got) && !got.empty()) && p::monotonic_ns() - asked < 5'000'000'000LL) (void)pump(0.02);
    JAGE_CHECK(got == large);
    p::set_clipboard_text("from the game ê");
    p::Process reader;
    const std::string_view take[] = {"-selection", "clipboard", "-out"};
    JAGE_CHECK(reader.start(p::ProgramClass::Toolchain, "xclip", take));
    std::string out;
    const std::int64_t start = p::monotonic_ns();
    while (reader.running() && p::monotonic_ns() - start < 5'000'000'000LL) (void)pump(0.02);
    while (reader.read(out, 200)) {}
    JAGE_CHECK(out == "from the game ê");
}

// A picture reaches another program whole, a large one in pieces; text copied after it takes its place.
JAGE_TEST(x11, a_copied_picture_reaches_other_programs) {
    if (!jage::test::windows_allowed()) return;
    Shown w("jage x11 picture");
    const auto read = [&](const char* target) {
        p::Process reader;
        const std::string_view take[] = {"-selection", "clipboard", "-target", target, "-out"};
        JAGE_CHECK(reader.start(p::ProgramClass::Toolchain, "xclip", take));
        std::string out;
        const std::int64_t start = p::monotonic_ns();
        while (reader.running() && p::monotonic_ns() - start < 5'000'000'000LL) { (void)pump(0.002); (void)reader.read(out, 0); }
        while (reader.read(out, 200)) {}
        return out;
    };
    for (const std::size_t size : {std::size_t{1000}, std::size_t{3'000'000}}) {
        std::vector<std::uint8_t> png(size);
        for (std::size_t i = 0; i < size; ++i) png[i] = static_cast<std::uint8_t>(i * 31 + i / 251);
        std::string error;
        JAGE_CHECK(p::set_clipboard_picture({png, {}, 0, 0}, error));
        const std::string got = read("image/png");
        std::printf("    %zu bytes copied, %zu read\n", size, got.size());
        JAGE_CHECK(got.size() == size && std::equal(png.begin(), png.end(), got.begin(), [](std::uint8_t a, char b) { return a == static_cast<std::uint8_t>(b); }));
    }
    p::set_clipboard_text("text again");
    JAGE_CHECK(read("UTF8_STRING") == "text again");
}

// Full screen covers the display and comes back, the modes hold with and without a window manager; a resize reports the new framebuffer.
JAGE_TEST(x11, the_modes_cover_the_display_and_come_back) {
    if (!jage::test::windows_allowed()) return;
    Shown w("jage x11 modes");
    JAGE_CHECK(p::window_focused(w.id));
    const std::vector<p::DisplayResolution> modes = p::display_resolutions(w.id);
    JAGE_CHECK(!modes.empty());
    if (modes.empty()) return;
    const p::DisplayResolution screen = modes.back();
    std::uint32_t fw = 0, fh = 0;
    const auto size_is = [&](std::uint32_t width, std::uint32_t height) { p::framebuffer_size(w.id, fw, fh); return fw == width && fh == height; };
    JAGE_CHECK(size_is(400, 300));
    p::set_window_mode(w.id, p::WindowMode::FullScreenWindow);
    std::vector<p::Event> events = pump(0.4);
    JAGE_CHECK(size_is(screen.width, screen.height) && p::window_mode(w.id) == p::WindowMode::FullScreenWindow);
    const std::vector<p::Event> resized = of(events, p::EventType::WindowResize);
    JAGE_CHECK(!resized.empty() && resized.back().width == screen.width && resized.back().height == screen.height);
    p::set_window_mode(w.id, p::WindowMode::Windowed);
    (void)pump(0.4);
    JAGE_CHECK(size_is(400, 300) && p::window_mode(w.id) == p::WindowMode::Windowed);
    p::set_window_mode(w.id, p::WindowMode::Maximized);
    (void)pump(0.4);
    p::framebuffer_size(w.id, fw, fh);
    std::printf("    display %ux%u, maximised %ux%u\n", screen.width, screen.height, fw, fh);
    JAGE_CHECK(fw >= screen.width * 9 / 10 && fh >= screen.height * 9 / 10 && p::window_mode(w.id) == p::WindowMode::Maximized);
    p::set_window_mode(w.id, p::WindowMode::Windowed, 500, 320);
    (void)pump(0.4);
    JAGE_CHECK(size_is(500, 320));
    p::set_window_size(w.id, 360, 240);
    (void)pump(0.4);
    JAGE_CHECK(size_is(360, 240));
}

// A window opens where it was asked and moves there, the displays list the screen, and the cursor takes each shape while it shows.
JAGE_TEST(x11, a_window_opens_where_asked_and_its_cursor_takes_each_shape) {
    if (!jage::test::windows_allowed() || !p::init()) return;
    const std::vector<p::DisplayInfo> shown = p::displays();
    JAGE_CHECK(!shown.empty() && shown.front().primary && shown.front().width > 0 && shown.front().height > 0);
    p::WindowDesc d;
    d.title = "jage x11 place";
    d.width = 240;
    d.height = 160;
    d.positioned = true;
    d.x = 120;
    d.y = 80;
    const p::WindowId id = p::create_window(d);
    JAGE_CHECK(id != 0);
    const std::int64_t start = p::monotonic_ns();
    while (!p::window_focused(id) && p::monotonic_ns() - start < 3'000'000'000LL) (void)pump(0.02);
    (void)pump(0.3);
    p::WindowState st;
    JAGE_CHECK(p::window_state(id, st));
    std::printf("    %zu displays, the first %ux%u; asked 120,80, at %d,%d\n", shown.size(), shown.empty() ? 0u : shown.front().width, shown.empty() ? 0u : shown.front().height, st.x, st.y);
    // a window manager places its frame there, the window inside it
    JAGE_CHECK(st.x >= 120 && st.x < 184 && st.y >= 80 && st.y < 144);
    const std::int32_t was_x = st.x, was_y = st.y;
    p::set_window_position(id, 300, 200);
    (void)pump(0.3);
    JAGE_CHECK(p::window_state(id, st) && st.x - was_x == 180 && st.y - was_y == 120);
    constexpr p::CursorShape kAll[] = {p::CursorShape::Text, p::CursorShape::Hand, p::CursorShape::ResizeHorizontal, p::CursorShape::ResizeVertical,
                                       p::CursorShape::ResizeDiagNWSE, p::CursorShape::ResizeDiagNESW, p::CursorShape::Move, p::CursorShape::NotAllowed, p::CursorShape::Crosshair, p::CursorShape::Pen,
                                       p::CursorShape::Pin, p::CursorShape::Arrow};
    for (const p::CursorShape shape : kAll) {
        p::set_cursor_shape(id, shape);
        JAGE_CHECK(p::cursor_shape(id) == shape && p::backend::native_cursor_matches_shape(id) && !p::backend::native_cursor_hidden());
    }
    p::set_cursor_mode(id, p::CursorMode::None, false);
    JAGE_CHECK(p::backend::native_cursor_hidden());
    p::set_cursor_mode(id, p::CursorMode::None, true);
    JAGE_CHECK(!p::backend::native_cursor_hidden());
    p::destroy_window(id);
    p::shutdown();
}

// A window that asks for more than the panels leave gets what there is, its title bar and borders included.
JAGE_TEST(x11, a_window_larger_than_the_work_area_is_fitted_into_it) {
    if (!jage::test::windows_allowed() || !p::init()) return;
    const x::Api& api = x::api();
    x::XDisplay* other = api.XOpenDisplay(nullptr);
    JAGE_CHECK(other != nullptr);
    if (other == nullptr) return;
    // as a desktop with a panel of 30 above and one of 40 below says it, for each of its virtual desktops
    const x::XWindow root = api.XDefaultRootWindow(other);
    const x::XAtom property = api.XInternAtom(other, "_NET_WORKAREA", 0);
    std::vector<unsigned long> areas;
    for (int i = 0; i < 8; ++i) areas.insert(areas.end(), {0, 30, 1280, 730});
    (void)api.XChangeProperty(other, root, property, x::kAtomCardinal, 32, x::kPropModeReplace, reinterpret_cast<const unsigned char*>(areas.data()), static_cast<int>(areas.size()));
    (void)api.XSync(other, 0);
    const std::vector<p::DisplayInfo> shown = p::displays();
    JAGE_CHECK(!shown.empty());
    if (shown.empty()) return;
    const p::DisplayInfo& d = shown.front();
    std::printf("    the work area is %ux%u at %d,%d\n", d.width, d.height, d.x, d.y);
    JAGE_CHECK(d.x == 0 && d.y == 30 && d.width == 1280 && d.height == 730);
    p::WindowDesc desc;
    desc.title = "jage x11 fitted";
    desc.width = 1440;
    desc.height = 900;
    const p::WindowId id = p::create_window(desc);
    const std::int64_t start = p::monotonic_ns();
    bool framed = p::fit_to_work_area(id, 1440, 900);
    while (!framed && p::monotonic_ns() - start < 3'000'000'000LL) { (void)pump(0.02); framed = p::fit_to_work_area(id, 1440, 900); }
    JAGE_CHECK(framed);
    (void)pump(0.4);
    p::WindowPlace w;
    JAGE_CHECK(p::window_place(id, w));
    std::printf("    %ux%u at %d,%d, around it %d %d %d %d\n", w.width, w.height, w.x, w.y, w.left, w.top, w.right, w.bottom);
    JAGE_CHECK(w.x >= 0 && w.y >= 30 && w.x + w.left + static_cast<int>(w.width) + w.right <= 1280 && w.y + w.top + static_cast<int>(w.height) + w.bottom <= 760);
    JAGE_CHECK(w.width > 1200 && w.height > 660);
    // a size there is room for stays as it is asked
    JAGE_CHECK(p::fit_to_work_area(id, 640, 480));
    (void)pump(0.4);
    JAGE_CHECK(p::window_place(id, w) && w.width == 640 && w.height == 480);
    p::destroy_window(id);
    (void)api.XDeleteProperty(other, root, property);
    (void)api.XSync(other, 0);
    (void)api.XCloseDisplay(other);
    p::shutdown();
}

// The window manager's close button asks, minimising and coming back are events; only with a window manager.
JAGE_TEST(x11_managed, the_window_manager_closes_and_minimises) {
    if (!jage::test::windows_allowed()) return;
    Shown w("jage x11 managed");
    JAGE_CHECK(p::window_focused(w.id));
    const std::string window = std::to_string(w.handle());
    p::ProcessResult r;
    const std::string_view minimise[] = {"windowminimize", window};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "xdotool", minimise, r) && r.exit_code == 0);
    JAGE_CHECK(of(pump(0.4), p::EventType::WindowMinimize).size() == 1);
    const std::string_view back[] = {"windowactivate", window};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "xdotool", back, r) && r.exit_code == 0);
    JAGE_CHECK(of(pump(0.4), p::EventType::WindowRestore).size() == 1 && p::window_focused(w.id));
    const x::Api& api = x::api();
    x::XDisplay* other = api.XOpenDisplay(nullptr);
    x::XEvent e{};
    e.xclient.type = x::kClientMessage;
    e.xclient.window = w.handle();
    e.xclient.message_type = api.XInternAtom(other, "WM_PROTOCOLS", 0);
    e.xclient.format = 32;
    e.xclient.data.l[0] = static_cast<long>(api.XInternAtom(other, "WM_DELETE_WINDOW", 0));
    (void)api.XSendEvent(other, w.handle(), 0, 0, &e);
    (void)api.XCloseDisplay(other);
    JAGE_CHECK(of(pump(0.3), p::EventType::WindowClose).size() == 1);
}

// The desktop's scale: points stay, pixels follow it, also when it changes while the window is open.
JAGE_TEST(x11, the_desktops_scale_is_the_windows) {
    if (!jage::test::windows_allowed()) return;
    const auto merge = [](std::string_view dpi) {
        const jage::test::TempDir dir("xrdb");
        const std::string file = p::join(dir.path(), "resources");
        p::ProcessResult r;
        const std::string_view args[] = {"-nocpp", "-load", file};
        return p::write_text(file, "Xft.dpi:\t" + std::string(dpi) + "\n") && p::run_process(p::ProgramClass::Toolchain, "xrdb", args, r) && r.exit_code == 0;
    };
    JAGE_CHECK(merge("144"));
    {
        Shown w("jage x11 scale");
        std::uint32_t fw = 0, fh = 0;
        p::framebuffer_size(w.id, fw, fh);
        JAGE_CHECK(p::dpi_scale(w.id) == 1.5f && fw == 600 && fh == 450);
        JAGE_CHECK(merge("192"));
        const std::vector<p::Event> events = pump(0.4);
        p::framebuffer_size(w.id, fw, fh);
        JAGE_CHECK(of(events, p::EventType::WindowDpiChanged).size() == 1 && p::dpi_scale(w.id) == 2.0f && fw == 800 && fh == 600);
    }
    JAGE_CHECK(merge("96"));
}

// The box a player opens when it cannot start: no window and no init() before it; the Return key answers with its first button or, where the box asks for it, with the safe one, Escape always with the safe one.
JAGE_TEST(x11_managed, a_message_box_opens_without_a_window_and_takes_the_keys) {
    if (!jage::test::windows_allowed()) return;
    const auto answered = [](unsigned code, p::MessageButtons buttons, bool safe_default = false) {
        jage::test::Thread person([code] {
            const std::string_view find[] = {"search", "--sync", "--onlyvisible", "--name", "jage x11 box"};
            p::ProcessResult r;
            (void)p::run_process(p::ProgramClass::Toolchain, "xdotool", find, r);
            p::sleep_ns(300'000'000);
            const Hand hand;
            hand.tap(code);
        });
        const p::MessageResult result = p::message_box(p::MessageBoxDesc{"jage x11 box", "Der Spieler läuft nicht: no Vulkan driver was found.\n\nA second paragraph.", p::MessageKind::Error, buttons, 0, safe_default});
        person.join();
        return result;
    };
    constexpr unsigned kCodeReturn = 36, kCodeEscape = 9, kCodeSpace = 65;
    JAGE_CHECK(answered(kCodeReturn, p::MessageButtons::RetryCancel) == p::MessageResult::Retry && p::last_dialog().shown);
    JAGE_CHECK(answered(kCodeEscape, p::MessageButtons::YesNo) == p::MessageResult::No);
    JAGE_CHECK(answered(kCodeReturn, p::MessageButtons::YesNo, true) == p::MessageResult::No && answered(kCodeSpace, p::MessageButtons::YesNo, true) == p::MessageResult::No);
    // a request to end closes it with the safe answer
    jage::test::Thread system([] { p::sleep_ns(500'000'000); p::request_termination(); });
    JAGE_CHECK(p::message_box(p::MessageBoxDesc{"jage x11 box", "The session ends.", p::MessageKind::Info, p::MessageButtons::SaveChanges, 0}) == p::MessageResult::Cancel);
    system.join();
}

// The server goes, as at the end of a session: the game hears a quit it cannot refuse and its window calls do nothing. The last case: it ends the server.
JAGE_TEST(x11_session, a_server_that_goes_is_the_end_of_the_session) {
    if (!jage::test::windows_allowed()) return;
    std::string server;
    JAGE_CHECK(p::get_env("JAGE_X_SERVER_PID", server));
    Shown w("jage x11 session");
    (void)pump();
    JAGE_CHECK(::kill(static_cast<pid_t>(std::strtol(server.c_str(), nullptr, 10)), SIGTERM) == 0);
    const std::vector<p::Event> quits = of(pump(0.5), p::EventType::Quit);
    JAGE_CHECK(quits.size() == 1 && quits[0].session_end && !p::has_display());
    JAGE_CHECK(p::native_surface(w.id).layer_or_hwnd == nullptr && !p::window_focused(w.id));
}
