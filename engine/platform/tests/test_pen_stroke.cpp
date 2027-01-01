#include <array>
#include <cmath>
#include <string>
#include <vector>

#include "../src/linux/x11_pen_translate.hpp"
#include "../src/macos/macos_tablet_translate.hpp"
#include "../src/win32/win32_pointer_translate.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/pen.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
namespace x = jage::platform::x11;
using T = p::EventType;

namespace {
constexpr float kDegree = 0.0174532925f;
constexpr std::uint32_t kTablet = 4;  // what each system's part was told to call the tablet
std::int32_t degrees(float tilt) { return static_cast<std::int32_t>(std::lround(tilt * 90)); }

std::vector<p::PenSample> recorded() {
    std::string text, error;
    std::vector<p::PenSample> stroke;
    JAGE_CHECK(p::read_text(std::string(JAGE_PLATFORM_FIXTURES) + "/pen_stroke.txt", text));
    const bool read = p::read_pen_stroke(text, stroke, error);
    if (!read) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(read && stroke.size() == 90);
    return stroke;
}

// What AppKit sends for the event.
void mac(p::macos::TabletTranslator& to, const p::Event& e, std::vector<p::Event>& out) {
    namespace m = p::macos;
    if (e.type == T::PenLeave) { if (to.in_proximity()) to.proximity({.device_id = 3, .x = e.x, .y = e.y, .has_position = true, .mods = {}}, 1, out); return; }
    if (e.type == T::TouchCancelled) { to.lose(1, out); return; }
    if (!to.in_proximity()) to.proximity({.device_id = 3, .pointing_device_type = e.eraser ? m::kPointingDeviceEraser : m::kPointingDevicePen, .entering = true, .mods = {}, .tablet = kTablet}, 1, out);
    m::TabletPointSample s;
    s.action = e.type == T::TouchBegan ? m::TabletAction::Down : e.type == T::TouchEnded ? m::TabletAction::Up : e.type == T::TouchMoved ? m::TabletAction::Drag : m::TabletAction::Hover;
    s.device_id = 3;
    s.x = e.x;
    s.y = e.y;
    s.pressure = e.pressure;
    s.tilt_x = e.tilt_x;
    s.tilt_y = -e.tilt_y;
    s.turn = e.turn / kDegree;
    s.button_mask = (e.barrel ? 2u : 0u) | (e.upper ? 4u : 0u);
    to.point(s, 1, out);
}

// What Windows sends: pressure in 1024 steps, whole degrees.
void windows(p::win32::PointerTranslator& to, const p::Event& e, std::vector<p::Event>& out) {
    namespace w = p::win32;
    if (e.type == T::TouchCancelled) { JAGE_CHECK(to.capture_changed(9, 1, out)); return; }
    if (e.type == T::PenLeave && !to.tracks(9)) return;
    w::PenPacket q;
    q.pointer_id = 9;
    q.client_x = e.x * 1.5f;
    q.client_y = e.y * 1.5f;
    q.pointer_flags = w::kPointerFlagInRange | (e.type == T::TouchBegan || e.type == T::TouchMoved ? w::kPointerFlagInContact : 0u);
    q.pen_flags = (e.barrel ? w::kPenFlagBarrel : 0u) | (e.eraser ? w::kPenFlagInverted | w::kPenFlagEraser : 0u);
    q.pen_mask = w::kPenMaskPressure | w::kPenMaskTurn | w::kPenMaskTiltX | w::kPenMaskTiltY;
    q.pressure = static_cast<std::uint32_t>(std::lround(e.pressure * 1024));
    q.tilt_x = degrees(e.tilt_x);
    q.tilt_y = degrees(e.tilt_y);
    q.turn = static_cast<std::uint32_t>(std::lround(e.turn / kDegree)) % 360u;
    q.tablet = kTablet;
    to.translate_pen(e.type == T::TouchBegan ? w::PointerMessage::Down : e.type == T::TouchEnded ? w::PointerMessage::Up : e.type == T::PenLeave ? w::PointerMessage::Leave : w::PointerMessage::Update, {&q, 1}, 1.5f, 1, out);
}

std::vector<x::PenAxis> axes(bool labelled) {
    std::vector<x::PenAxis> a;
    const char* names[] = {"Abs X", "Abs Y", "Abs Pressure", "Abs Tilt X", "Abs Tilt Y", "Abs Wheel"};
    const std::array<std::array<double, 2>, 6> ranges{{{0, 262143}, {0, 262143}, {0, 65535}, {-64, 63}, {-64, 63}, {-900, 899}}};
    for (std::size_t i = 0; i < 6; ++i) a.push_back({static_cast<int>(i), labelled ? names[i] : "", ranges[i][0], ranges[i][1], 0, true});
    return a;
}

// What an X server sends: a device for each end of the pen, the buttons as events, only the axes that moved.
struct Server {
    x::PenTranslator to;
    bool barrel = false;
    std::array<double, 6> last{};
    explicit Server(bool labelled) {
        JAGE_CHECK(to.add(11, "xwayland-tablet stylus:12", axes(labelled), kTablet) && to.add(12, "xwayland-tablet eraser:12", axes(labelled), kTablet));
        JAGE_CHECK(!to.add(13, "xwayland-tablet-pad:12", axes(labelled)) && !to.add(14, "Logitech Mouse", {}) && !to.add(15, "xwayland-tablet cursor:12", axes(labelled)));
    }
    void send(const p::Event& e, std::vector<p::Event>& out) {
        if (e.type == T::TouchCancelled) { const int left[] = {11}; to.keep(left, out); return; }
        if (e.type == T::PenLeave) { to.leave(out); return; }
        const double turn = static_cast<double>(e.turn / kDegree) * 5;
        const std::array<double, 6> now{0, 0, std::round(static_cast<double>(e.pressure) * 65535), static_cast<double>(degrees(e.tilt_x)), static_cast<double>(degrees(e.tilt_y)), std::round(turn > 899 ? turn - 1800 : turn)};
        std::vector<x::PenValue> changed;
        for (int i = 2; i < 6; ++i) if (now[static_cast<std::size_t>(i)] != last[static_cast<std::size_t>(i)]) changed.push_back({i, now[static_cast<std::size_t>(i)]});
        last = now;
        x::PenPacket q{e.eraser ? 12 : 11, 0, e.x, e.y, changed, {}};
        const bool side = e.barrel != barrel;
        barrel = e.barrel;
        q.button = side ? 3 : 1;
        to.take(side ? (barrel ? x::PenMessage::Press : x::PenMessage::Release) : e.type == T::TouchBegan ? x::PenMessage::Press : e.type == T::TouchEnded ? x::PenMessage::Release : x::PenMessage::Motion, q, 1, out);
    }
};

int differences(const char* system, const std::vector<p::PenSample>& stroke, const std::vector<p::Event>& got) {
    int wrong = stroke.size() == got.size() ? 0 : 1;
    for (std::size_t i = 0; i < std::min(stroke.size(), got.size()); ++i) {
        const p::Event &a = stroke[i].event, &b = got[i];
        const bool lost = a.type == T::TouchCancelled || a.type == T::PenLeave;  // what is over has its place and no more
        const float turned = std::fabs(a.turn - b.turn);
        const bool same = a.type == b.type && b.pointer_kind == p::PointerKind::Pen && b.tablet == kTablet && (lost || (std::fabs(a.x - b.x) < 1e-3f && std::fabs(a.y - b.y) < 1e-3f)) && std::fabs(a.pressure - b.pressure) < 2e-5f &&
                          (lost || (a.eraser == b.eraser && a.barrel == b.barrel && a.upper == b.upper && std::fabs(a.tilt_x - b.tilt_x) < 1e-4f && std::fabs(a.tilt_y - b.tilt_y) < 1e-4f && std::min(turned, 6.2831853f - turned) < 1e-3f));
        if (!same && ++wrong <= 3) std::printf("    %s, point %zu: %s is no %s\n", system, i, p::pen_line({0, b}).c_str(), p::pen_line({0, a}).c_str());
    }
    std::printf("    %s: %zu of %zu points, %d differ\n", system, got.size(), stroke.size(), wrong);
    return wrong;
}
}  // namespace

// Acceptance: one recorded stroke, told in the units of AppKit, of WM_POINTER and of an X server, arrives as the same stroke from each of them.
JAGE_TEST(pen_stroke, a_recorded_stroke_is_the_same_on_macos_windows_and_linux) {
    const std::vector<p::PenSample> stroke = recorded();
    std::vector<p::Event> on_mac, on_windows, on_x, on_bare_x;
    p::macos::TabletTranslator tablet;
    p::win32::PointerTranslator pointers;
    Server named(true), bare(false);
    for (const p::PenSample& s : stroke) {
        mac(tablet, s.event, on_mac);
        windows(pointers, s.event, on_windows);
        named.send(s.event, on_x);
        bare.send(s.event, on_bare_x);
    }
    JAGE_CHECK(differences("macOS", stroke, on_mac) == 0);
    JAGE_CHECK(differences("Windows", stroke, on_windows) == 0);
    JAGE_CHECK(differences("Linux", stroke, on_x) == 0);
    JAGE_CHECK(differences("Linux, axes without names", stroke, on_bare_x) == 0);
}

// Acceptance: a tablet keeps its id and name when it is plugged in again, and both ends of its pen are one tablet.
JAGE_TEST(pen_stroke, a_tablet_is_the_same_one_after_it_is_plugged_in_again) {
    const std::uint32_t big = p::pen_tablet(p::usb_key(0x056a, 0x0357), "Intuos Pro M"), other = p::pen_tablet(p::usb_key(0x28bd, 0x0913), "");
    JAGE_CHECK(big != 0 && other != 0 && big != other && p::pen_tablet("056a:0357", "another name") == big);
    JAGE_CHECK(p::pen_tablet(big).name == "Intuos Pro M" && p::pen_tablet(big).key == "056a:0357" && p::pen_tablet(other).name == "28bd:0913");
    JAGE_CHECK(p::pen_tablet("", "nameless") == 0 && p::usb_key(0, 0).empty() && p::pen_tablet(0u).key == p::kPenWithoutTablet);
    for (const char* const end : {"Wacom Intuos Pro M Pen stylus", "Wacom Intuos Pro M Pen eraser", "Wacom Intuos Pro M Pen Pen (0x9c8a1f2)", "Wacom Intuos Pro M Pen Eraser (0x9c8a1f2)"})
        JAGE_CHECK(x::tablet_name(end) == "Wacom Intuos Pro M");
    JAGE_CHECK(x::tablet_name("xwayland-tablet stylus:12") == "xwayland-tablet" && x::tablet_name("xwayland-tablet eraser:31") == "xwayland-tablet" && x::tablet_name("stylus") == "stylus");
}

// Acceptance: a pressure curve goes through its points, never turns back between rising ones, and no points leave the pressure as it is.
JAGE_TEST(pen_stroke, a_pressure_curve_goes_through_its_points_and_never_turns_back) {
    const p::PressureCurve curve{{0.1f, 0}, {0.3f, 0.02f}, {0.5f, 0.7f}, {0.9f, 1}};
    for (const p::PressurePoint& at : curve) JAGE_CHECK(std::fabs(p::curved_pressure(curve, at.raw) - at.curved) < 1e-6f);
    JAGE_CHECK(p::curved_pressure({}, 0.37f) == 0.37f && p::curved_pressure(curve, 0.05f) == 0 && p::curved_pressure(curve, 1) == 1);
    float last = 0;
    int back = 0;
    for (int i = 0; i <= 1000; ++i) {
        const float now = p::curved_pressure(curve, static_cast<float>(i) / 1000);
        back += now < last - 1e-6f ? 1 : 0;
        last = now;
    }
    JAGE_CHECK(back == 0);
    std::string why;
    JAGE_CHECK(p::pressure_curve_fits(curve, why) && p::pressure_curve_fits({}, why));
    JAGE_CHECK(!p::pressure_curve_fits(p::PressureCurve{{0, 0}}, why) && !p::pressure_curve_fits(p::PressureCurve{{0.5f, 0}, {0.5f, 1}}, why) && !p::pressure_curve_fits(p::PressureCurve{{0, 0}, {1, 1.2f}}, why));
}

// Acceptance: where a system loses the lift, the contact ends where it was with the next thing the pen sends, or with its window.
JAGE_TEST(pen_stroke, a_lift_that_got_lost_ends_the_contact_where_it_was) {
    std::vector<p::Event> out;
    Server server(true);
    const std::vector<x::PenValue> pressed{{2, 32768}};
    const auto at = [&](x::PenMessage m, float where, bool tip) { server.to.take(m, x::PenPacket{11, 1, where, 5, pressed, {}, tip}, 1, out); };
    at(x::PenMessage::Press, 10, true);
    at(x::PenMessage::Motion, 20, true);
    at(x::PenMessage::Motion, 90, false);
    JAGE_CHECK(out.size() == 4 && out[2].type == T::TouchEnded && out[2].x == 20 && out[3].type == T::PenHover && out[3].x == 90);
    at(x::PenMessage::Press, 90, true);
    out.clear();
    server.to.unmapped(2, out);
    JAGE_CHECK(out.empty());
    server.to.unmapped(1, out);
    JAGE_CHECK(out.size() == 2 && out[0].type == T::TouchCancelled && out[0].x == 90 && out[1].type == T::PenLeave);

    namespace w = p::win32;
    p::win32::PointerTranslator pointers;
    const auto packet = [&](w::PointerMessage m, float where, std::uint32_t flags) {
        w::PenPacket q;
        q.pointer_id = 9;
        q.client_x = where;
        q.pointer_flags = flags;
        pointers.translate_pen(m, {&q, 1}, 1, 1, out);
    };
    constexpr std::uint32_t kDown = w::kPointerFlagInRange | w::kPointerFlagInContact;
    out.clear();
    packet(w::PointerMessage::Down, 10, kDown);
    pointers.blur();  // the focus goes, the contact stays
    packet(w::PointerMessage::Update, 20, kDown);
    JAGE_CHECK(out.size() == 2 && out[1].type == T::TouchMoved);
    packet(w::PointerMessage::Update, 90, w::kPointerFlagInRange);
    JAGE_CHECK(out.size() == 4 && out[2].type == T::TouchEnded && out[2].x == 20 && out[3].type == T::PenHover);
    packet(w::PointerMessage::Down, 90, kDown);
    packet(w::PointerMessage::Up, 90, w::kPointerFlagCanceled);
    JAGE_CHECK(out.size() == 6 && out[5].type == T::TouchCancelled);
    pointers.blur();
    JAGE_CHECK(!pointers.tracks(9));
}

// Acceptance: the file holds a stroke to the bit, goes through this system's own input queue unchanged, and a broken line is named.
JAGE_TEST(pen_stroke, a_stroke_file_is_written_and_played_without_a_change) {
    const std::vector<p::PenSample> stroke = recorded();
    std::string text, error;
    for (const p::PenSample& s : stroke) text += p::pen_line(s) + "\n";
    std::vector<p::PenSample> again;
    JAGE_CHECK(p::read_pen_stroke(text, again, error) && again.size() == stroke.size());
    p::reset_injected_input();
    std::vector<p::Event> events, all;
    (void)p::poll_events(events);
    for (std::size_t i = 0; i < again.size(); ++i) {
        const p::Event& e = again[i].event;
        JAGE_CHECK(p::pen_line(again[i]) == p::pen_line(stroke[i]));
        if (e.type == T::TouchCancelled || e.type == T::PenLeave) continue;
        p::inject_pen(1, {.phase = e.type == T::PenHover ? p::TouchPhase::Stationary : e.type == T::TouchBegan ? p::TouchPhase::Began : e.type == T::TouchMoved ? p::TouchPhase::Moved : p::TouchPhase::Ended,
                          .id = 5, .x = e.x, .y = e.y, .pressure = e.pressure, .tilt_x = e.tilt_x, .tilt_y = e.tilt_y, .eraser = e.eraser, .barrel = e.barrel, .upper = e.upper, .turn = e.turn});
        if (e.type != T::TouchMoved || i % 4 == 0) { (void)p::poll_events(events); all.insert(all.end(), events.begin(), events.end()); events.clear(); }
    }
    (void)p::poll_events(events);
    all.insert(all.end(), events.begin(), events.end());
    std::size_t at = 0;
    for (const p::PenSample& s : stroke) {
        if (s.event.type == T::TouchCancelled || s.event.type == T::PenLeave) continue;
        while (at < all.size() && !p::pen_event(all[at])) ++at;
        JAGE_CHECK(at < all.size() && p::pen_line({s.ms, all[at]}) == p::pen_line(s));
        ++at;
    }
    JAGE_CHECK(!p::read_pen_stroke("0 hover 1 2 0 0 0 0\n4 mve 1 2 0 0 0 0\n", again, error) && error.starts_with("line 2 "));
    p::reset_injected_input();
}
