#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "macos_tablet_translate.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/pen.hpp"
#include "jage/platform/pointer.hpp"
#include "jage/test/test.hpp"
#include "win32_pointer_translate.hpp"

namespace p = jage::platform;

namespace {
void poll_at(std::int64_t timestamp) {
    p::set_input_timestamp(timestamp);
    std::vector<p::Event> events;
    (void)p::poll_events(events);
}
void clear_input() {
    p::reset_injected_input();
    poll_at(0);
    poll_at(0);
}
}

JAGE_TEST(pointers, ten_contacts_keep_their_ids_and_a_cancel_is_visible_for_one_frame) {
    clear_input();
    (void)p::pointer_count(0);
    for (std::uint32_t id = 10; id < 20; ++id) p::inject_touch(0, p::TouchPhase::Began, id, static_cast<float>(id), 40);
    poll_at(100);
    JAGE_CHECK(p::pointer_count(0) == 10);
    p::PointerState point;
    for (std::uint32_t i = 0; i < 10; ++i) {
        JAGE_CHECK(p::pointer_at(0, i, 200, 100, 2, point));
        JAGE_CHECK(point.id == i + 10 && point.phase == p::TouchPhase::Began && point.timestamp_ns == 100);
    }
    p::inject_touch(0, p::TouchPhase::Cancelled, 13, 13, 40);
    p::inject_touch(0, p::TouchPhase::Moved, 19, 25, 30);
    poll_at(200);
    JAGE_CHECK(p::pointer_by_id(0, 13, 200, 100, 2, point) && point.phase == p::TouchPhase::Cancelled);
    JAGE_CHECK(p::pointer_by_id(0, 19, 200, 100, 2, point));
    JAGE_CHECK(point.id == 19 && point.phase == p::TouchPhase::Moved && point.x == 50 && point.y == 60);
    JAGE_CHECK(point.normalized_x == 0.25f && point.normalized_y == 0.6f && point.delta_x == 12 && point.delta_y == -20);
    poll_at(300);
    JAGE_CHECK(p::pointer_count(0) == 9 && !p::pointer_by_id(0, 13, 200, 100, 2, point));
    JAGE_CHECK(p::pointer_by_id(0, 19, 200, 100, 2, point) && point.phase == p::TouchPhase::Stationary && point.delta_x == 0 && point.timestamp_ns == 300);
    JAGE_CHECK(!p::pointer_at(0, 9, 200, 100, 2, point) && p::pointer_count(1) == 0);
    clear_input();
}

// A finger lifts and the next one lands under the freed id before the poll: the end and the press are both read, and the press goes on.
JAGE_TEST(pointers, an_id_pressed_again_in_the_frame_it_ended_gives_an_end_and_a_press) {
    clear_input();
    (void)p::pointer_count(0);
    p::PointerState point;
    for (const p::TouchPhase end : {p::TouchPhase::Ended, p::TouchPhase::Cancelled}) {
        p::inject_touch(0, p::TouchPhase::Began, 5, 10, 20);
        poll_at(100);
        JAGE_CHECK(p::pointer_count(0) == 1 && p::pointer_by_id(0, 5, 200, 100, 1, point) && point.phase == p::TouchPhase::Began);
        p::inject_touch(0, end, 5, 12, 20);
        p::inject_touch(0, p::TouchPhase::Began, 5, 90, 80);
        p::inject_touch(0, p::TouchPhase::Moved, 5, 94, 80);
        poll_at(200);
        JAGE_CHECK(p::pointer_count(0) == 2);
        JAGE_CHECK(p::pointer_at(0, 0, 200, 100, 1, point) && point.id == 5 && point.phase == end && point.x < 20);
        JAGE_CHECK(p::pointer_at(0, 1, 200, 100, 1, point) && point.id == 5 && point.phase == p::TouchPhase::Began && point.x == 94 && point.delta_x == 4);
        JAGE_CHECK(p::pointer_by_id(0, 5, 200, 100, 1, point) && point.phase == end);
        poll_at(300);
        JAGE_CHECK(p::pointer_count(0) == 1 && p::pointer_by_id(0, 5, 200, 100, 1, point) && point.phase == p::TouchPhase::Stationary && point.x == 94);
        // both contacts over in one frame: two ends, none stays
        p::inject_touch(0, p::TouchPhase::Ended, 5, 94, 80);
        p::inject_touch(0, p::TouchPhase::Began, 5, 30, 30);
        p::inject_touch(0, p::TouchPhase::Ended, 5, 30, 30);
        poll_at(400);
        JAGE_CHECK(p::pointer_count(0) == 2 && p::pointer_at(0, 0, 200, 100, 1, point) && point.phase == p::TouchPhase::Ended && point.x == 94);
        JAGE_CHECK(p::pointer_at(0, 1, 200, 100, 1, point) && point.phase == p::TouchPhase::Ended && point.x == 30);
        poll_at(500);
        JAGE_CHECK(p::pointer_count(0) == 0);
    }
    clear_input();
}

JAGE_TEST(pointers, the_left_mouse_button_is_one_contact_and_focus_loss_cancels_it) {
    clear_input();
    (void)p::pointer_count(0);
    p::inject_mouse_move(0, 10, 20);
    poll_at(10);
    JAGE_CHECK(p::pointer_count(0) == 0);
    p::inject_mouse_button(0, p::MouseButton::Left, true);
    poll_at(20);
    p::PointerState point;
    JAGE_CHECK(p::pointer_by_id(0, p::kMousePointer, 100, 100, 2, point));
    JAGE_CHECK(point.phase == p::TouchPhase::Began && point.x == 20 && point.y == 40);
    p::inject_mouse_move(0, 30, 40);
    poll_at(30);
    JAGE_CHECK(p::pointer_at(0, 0, 100, 100, 2, point) && point.phase == p::TouchPhase::Moved && point.delta_x == 40 && point.delta_y == 40);
    p::inject_mouse_button(0, p::MouseButton::Left, false);
    poll_at(40);
    JAGE_CHECK(p::pointer_at(0, 0, 100, 100, 2, point) && point.phase == p::TouchPhase::Ended);
    poll_at(50);
    JAGE_CHECK(p::pointer_count(0) == 0);
    p::inject_mouse_button(0, p::MouseButton::Left, true);
    poll_at(60);
    p::Event blur;
    blur.type = p::EventType::WindowBlur;
    p::backend::queue_event(blur);
    poll_at(70);
    JAGE_CHECK(p::pointer_at(0, 0, 100, 100, 2, point) && point.phase == p::TouchPhase::Cancelled);
    p::Event focus;
    focus.type = p::EventType::WindowFocus;
    p::backend::queue_event(focus);
    clear_input();
}

// Acceptance: a pen the window system goes on telling of is not ended by the focus, also where a game window's input waits for the focus; a pen in the air is gone.
JAGE_TEST(pointers, a_pen_that_is_down_outlives_the_focus_of_its_window) {
    clear_input();
    constexpr p::WindowId kWindow = 41;
    p::set_input_needs_focus(kWindow, true);
    std::vector<p::Event> out;
    const auto sent = [&](p::EventType type, float x) {
        p::Event e;
        e.type = type;
        e.window = kWindow;
        if (type == p::EventType::WindowBlur) e.pen_stays = true;
        else { e.touch = 700; e.x = x; e.pointer_kind = p::PointerKind::Pen; e.tablet = 3; }
        p::backend::queue_event(e);
        (void)p::poll_events(out);
        return std::count_if(out.begin(), out.end(), [](const p::Event& got) { return p::pen_event(got); });
    };
    const auto focus = [&] {
        p::Event e;
        e.type = p::EventType::WindowFocus;
        e.window = kWindow;
        p::backend::queue_event(e);
        (void)p::poll_events(out);
    };
    focus();
    JAGE_CHECK(sent(p::EventType::TouchBegan, 10) == 1 && p::pen_snapshot().contact && p::pen_snapshot().tablet == 3);
    JAGE_CHECK(sent(p::EventType::WindowBlur, 0) == 0 && p::pen_snapshot().contact && p::touches().size() == 1);
    JAGE_CHECK(sent(p::EventType::TouchMoved, 20) == 1 && p::pen_snapshot().x == 20);
    JAGE_CHECK(sent(p::EventType::TouchEnded, 30) == 1 && !p::pen_snapshot().contact && p::touches().empty());
    JAGE_CHECK(sent(p::EventType::PenHover, 40) == 0 && sent(p::EventType::PenLeave, 40) == 1 && !p::pen_snapshot().in_range);
    focus();
    JAGE_CHECK(sent(p::EventType::PenHover, 50) == 1 && p::pen_snapshot().in_range && sent(p::EventType::WindowBlur, 0) == 0 && !p::pen_snapshot().in_range);
    p::set_input_needs_focus(kWindow, false);
    clear_input();
}

JAGE_TEST(pointers, win32_pen_and_touch_packets_translate_pressure_tilt_radius_eraser_history_and_capture) {
    namespace w = p::win32;
    w::PointerTranslator tr;
    std::vector<p::Event> evs;
    const w::PenPacket hover{7u, 100.0f, 80.0f, w::kPointerFlagInRange, 0u, w::kPenMaskTiltX | w::kPenMaskTiltY, 0u, 45, -90, {}};
    tr.translate_pen(w::PointerMessage::Enter, {&hover, 1}, 2.0f, 1, evs);
    JAGE_CHECK(evs.size() == 1 && evs[0].type == p::EventType::PenHover && evs[0].pointer_kind == p::PointerKind::Pen);
    JAGE_CHECK(evs[0].x == 50.0f && evs[0].y == 40.0f && evs[0].pressure == 0.0f && evs[0].radius == 0.0f);
    JAGE_CHECK(std::fabs(evs[0].tilt_x - 0.5f) < 1e-5f && std::fabs(evs[0].tilt_y + 1.0f) < 1e-5f && !evs[0].eraser);

    evs.clear();
    const w::PenPacket down{7u, 120.0f, 100.0f, w::kPointerFlagInRange | w::kPointerFlagInContact, w::kPenFlagBarrel,
                            w::kPenMaskPressure | w::kPenMaskTiltX | w::kPenMaskTiltY, 512u, -45, 45, {}};
    tr.translate_pen(w::PointerMessage::Down, {&down, 1}, 2.0f, 1, evs);
    JAGE_CHECK(evs.size() == 1 && evs[0].type == p::EventType::TouchBegan && evs[0].pointer_kind == p::PointerKind::Pen);
    JAGE_CHECK(std::fabs(evs[0].pressure - 0.5f) < 1e-5f && evs[0].barrel && !evs[0].eraser);
    JAGE_CHECK(std::fabs(evs[0].tilt_x + 0.5f) < 1e-5f && std::fabs(evs[0].tilt_y - 0.5f) < 1e-5f);

    evs.clear();
    const w::PenPacket history[2] = {
        {7u, 140.0f, 100.0f, w::kPointerFlagInRange | w::kPointerFlagInContact, w::kPenFlagEraser | w::kPenFlagInverted,
         w::kPenMaskPressure, 256u, 0, 0, {}},
        {7u, 160.0f, 100.0f, w::kPointerFlagInRange | w::kPointerFlagInContact, w::kPenFlagEraser | w::kPenFlagInverted,
         w::kPenMaskPressure, 768u, 0, 0, {}},
    };
    tr.translate_pen(w::PointerMessage::Update, history, 2.0f, 1, evs);
    JAGE_CHECK(evs.size() == 2 && evs[0].type == p::EventType::TouchMoved && evs[1].type == p::EventType::TouchMoved);
    JAGE_CHECK(evs[0].x == 70.0f && std::fabs(evs[0].pressure - 0.25f) < 1e-5f && evs[0].eraser);
    JAGE_CHECK(evs[1].x == 80.0f && std::fabs(evs[1].pressure - 0.75f) < 1e-5f && evs[1].eraser);

    evs.clear();
    const w::PenPacket up{7u, 160.0f, 100.0f, w::kPointerFlagInRange, w::kPenFlagInverted, w::kPenMaskPressure, 512u, 0, 0, {}};
    tr.translate_pen(w::PointerMessage::Up, {&up, 1}, 2.0f, 1, evs);
    JAGE_CHECK(evs.size() == 1 && evs[0].type == p::EventType::TouchEnded && evs[0].pressure == 0.0f && evs[0].radius == 0.0f && evs[0].eraser);

    evs.clear();
    const w::PenPacket leave{7u, 160.0f, 100.0f, 0u, 0u, 0u, 0u, 0, 0, {}};
    tr.translate_pen(w::PointerMessage::Leave, {&leave, 1}, 2.0f, 1, evs);
    JAGE_CHECK(evs.size() == 1 && evs[0].type == p::EventType::PenLeave && !tr.tracks(7u));

    evs.clear();
    const w::TouchPacket tdown{11u, 200.0f, 120.0f, w::kTouchMaskPressure | w::kTouchMaskContactArea, 512u, 190, 100, 210, 140, {}};
    tr.translate_touch(w::PointerMessage::Down, {&tdown, 1}, 2.0f, 1, evs);
    JAGE_CHECK(evs.size() == 1 && evs[0].type == p::EventType::TouchBegan && evs[0].pointer_kind == p::PointerKind::Touch);
    JAGE_CHECK(evs[0].x == 100.0f && evs[0].y == 60.0f && std::fabs(evs[0].pressure - 0.5f) < 1e-5f && std::fabs(evs[0].radius - 10.0f) < 1e-5f);

    evs.clear();
    JAGE_CHECK(tr.capture_changed(11u, 1, evs) && evs.size() == 1 && evs[0].type == p::EventType::TouchCancelled && evs[0].pressure == 0.0f && evs[0].radius == 0.0f);
    JAGE_CHECK(!tr.tracks(11u));
    JAGE_CHECK(w::is_pen_or_touch_extra_info(0xFF515700u) && w::is_pen_or_touch_extra_info(0xFF515780u) &&
               !w::is_pen_or_touch_extra_info(0u) && !w::is_pen_or_touch_extra_info(0x12345678u));
}

JAGE_TEST(pointers, macos_tablet_events_translate_pressure_negated_tilt_y_eraser_barrel_and_id_separation) {
    namespace m = p::macos;
    m::TabletTranslator tr;
    std::vector<p::Event> evs;
    m::TabletProximitySample enter;
    enter.device_id = 3u;
    enter.pointing_device_type = m::kPointingDevicePen;
    enter.entering = true;
    enter.x = 40.0f;
    enter.y = 60.0f;
    enter.has_position = true;
    tr.proximity(enter, 1, evs);
    JAGE_CHECK(evs.size() == 1 && evs[0].type == p::EventType::PenHover && evs[0].pointer_kind == p::PointerKind::Pen);
    JAGE_CHECK(evs[0].touch >= m::kPenContactIdBase && !evs[0].eraser && tr.in_proximity() && !tr.in_contact());

    evs.clear();
    m::TabletPointSample hover;
    hover.action = m::TabletAction::Hover;
    hover.device_id = 3u;
    hover.x = 50.0f;
    hover.y = 70.0f;
    hover.tilt_x = 0.25f;
    hover.tilt_y = 0.5f;  // AppKit bottom-up (+top) must negate to screen +y down (-0.5)
    tr.point(hover, 1, evs);
    JAGE_CHECK(evs.size() == 1 && evs[0].type == p::EventType::PenHover && evs[0].pressure == 0.0f);
    JAGE_CHECK(std::fabs(evs[0].tilt_x - 0.25f) < 1e-5f && std::fabs(evs[0].tilt_y + 0.5f) < 1e-5f);

    evs.clear();
    m::TabletPointSample down = hover;
    down.action = m::TabletAction::Down;
    down.has_pressure = false;  // proximity-subtyped mouseDown defaults to full pressure
    down.tilt_y = -0.75f;
    tr.point(down, 1, evs);
    JAGE_CHECK(evs.size() == 1 && evs[0].type == p::EventType::TouchBegan && evs[0].pressure == 1.0f && std::fabs(evs[0].tilt_y - 0.75f) < 1e-5f);

    evs.clear();
    m::TabletPointSample drag = down;
    drag.action = m::TabletAction::Drag;
    drag.has_pressure = true;
    drag.pressure = 0.6f;
    drag.button_mask = 2u;  // barrel button bit
    tr.point(drag, 1, evs);
    JAGE_CHECK(evs.size() == 1 && evs[0].type == p::EventType::TouchMoved && std::fabs(evs[0].pressure - 0.6f) < 1e-5f && evs[0].barrel);

    evs.clear();
    m::TabletPointSample up = drag;
    up.action = m::TabletAction::Up;
    tr.point(up, 1, evs);
    JAGE_CHECK(evs.size() == 1 && evs[0].type == p::EventType::TouchEnded && evs[0].pressure == 0.0f && evs[0].radius == 0.0f);

    evs.clear();
    enter.pointing_device_type = m::kPointingDeviceEraser;
    tr.proximity(enter, 1, evs);
    JAGE_CHECK(tr.is_eraser() && evs.size() == 1 && evs[0].eraser);

    evs.clear();
    enter.entering = false;
    tr.proximity(enter, 1, evs);
    JAGE_CHECK(!tr.in_proximity() && evs.size() == 1 && evs[0].type == p::EventType::PenLeave);
}

JAGE_TEST(pointers, pen_state_edges_sanitization_and_uncoalesced_pointer_events_preserve_per_event_samples) {
    clear_input();
    p::pin_device_class(p::DeviceClass::None);
    p::inject_key(0, p::Key::A, true);
    poll_at(5);
    p::inject_key(0, p::Key::A, false);
    poll_at(6);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::KeyboardMouse);

    (void)p::pointer_count(0);
    // Multi-event same-frame touch stroke with distinct pressure and radius at DPI scale 2.
    p::inject_touch(0, p::TouchPhase::Began, 5, 10.0f, 20.0f, 0.25f, 3.0f);
    p::inject_touch(0, p::TouchPhase::Moved, 5, 14.0f, 22.0f, 0.65f, 5.5f);
    p::inject_touch(0, p::TouchPhase::Moved, 5, 18.0f, 26.0f, 0.90f, 7.0f);
    p::inject_touch(0, p::TouchPhase::Ended, 5, 18.0f, 26.0f, 0.90f, 7.0f);
    poll_at(100);
    JAGE_CHECK(p::pointer_event_count(0) == 4);
    p::PointerState ev;
    JAGE_CHECK(p::pointer_event_at(0, 0, 200, 200, 2.0f, ev) && ev.phase == p::TouchPhase::Began && std::fabs(ev.pressure - 0.25f) < 1e-5f && std::fabs(ev.radius - 6.0f) < 1e-5f);
    JAGE_CHECK(p::pointer_event_at(0, 1, 200, 200, 2.0f, ev) && ev.phase == p::TouchPhase::Moved && std::fabs(ev.pressure - 0.65f) < 1e-5f && std::fabs(ev.radius - 11.0f) < 1e-5f);
    JAGE_CHECK(p::pointer_event_at(0, 2, 200, 200, 2.0f, ev) && ev.phase == p::TouchPhase::Moved && std::fabs(ev.pressure - 0.90f) < 1e-5f && std::fabs(ev.radius - 14.0f) < 1e-5f);
    JAGE_CHECK(p::pointer_event_at(0, 3, 200, 200, 2.0f, ev) && ev.phase == p::TouchPhase::Ended && ev.pressure == 0.0f && ev.radius == 0.0f);

    // Uncaptured left mouse drag appears in the uncoalesced event stream as PointerKind::Mouse.
    p::inject_mouse_move(0, 5.0f, 5.0f);
    p::inject_mouse_button(0, p::MouseButton::Left, true);
    p::inject_mouse_move(0, 15.0f, 10.0f);
    p::inject_mouse_button(0, p::MouseButton::Left, false);
    poll_at(200);
    JAGE_CHECK(p::pointer_event_count(0) == 3);
    JAGE_CHECK(p::pointer_event_at(0, 0, 200, 200, 1.0f, ev) && ev.id == p::kMousePointer && ev.pointer_kind == p::PointerKind::Mouse && ev.pressure == 1.0f);
    JAGE_CHECK(p::pointer_event_at(0, 1, 200, 200, 1.0f, ev) && ev.phase == p::TouchPhase::Moved && ev.pressure == 1.0f);
    JAGE_CHECK(p::pointer_event_at(0, 2, 200, 200, 1.0f, ev) && ev.phase == p::TouchPhase::Ended && ev.pressure == 0.0f);

    // Pen hover, tip, barrel, eraser, NaN sanitization, desktop device-class stability and blur cleanup.
    p::PenInput pen;
    pen.id = 42u;
    pen.phase = p::TouchPhase::Stationary;
    pen.x = 30.0f;
    pen.y = 40.0f;
    pen.tilt_x = std::numeric_limits<float>::quiet_NaN();
    pen.tilt_y = 2.5f;
    pen.in_range = true;
    p::inject_pen(0, pen);
    poll_at(300);
    p::PenState ps = p::pen_snapshot();
    JAGE_CHECK(ps.in_range && !ps.contact && ps.id == 42u && ps.tilt_x == 0.0f && ps.tilt_y == 1.0f && p::pen_in_range_pressed());

    pen.phase = p::TouchPhase::Began;
    pen.pressure = 0.7f;
    pen.radius = -4.0f;
    pen.tilt_x = -0.4f;
    pen.tilt_y = 0.3f;
    pen.barrel = pen.upper = true;
    p::inject_pen(0, pen);
    poll_at(400);
    ps = p::pen_snapshot();
    JAGE_CHECK(ps.contact && ps.tip && !ps.eraser && ps.barrel && std::fabs(ps.pressure - 0.7f) < 1e-5f && ps.radius == 0.0f);
    JAGE_CHECK(p::pen_tip_pressed() && p::pen_barrel_pressed() && p::pen_upper_pressed() && !p::pen_eraser_pressed());
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::KeyboardMouse);

    pen.phase = p::TouchPhase::Ended;
    pen.barrel = pen.upper = false;
    p::inject_pen(0, pen);
    poll_at(500);
    JAGE_CHECK(!p::pen_snapshot().contact && p::pen_tip_released() && p::pen_barrel_released() && p::pen_upper_released());

    pen.phase = p::TouchPhase::Began;
    pen.eraser = true;
    pen.pressure = 0.8f;
    p::inject_pen(0, pen);
    poll_at(600);
    JAGE_CHECK(p::pen_snapshot().contact && p::pen_snapshot().eraser && !p::pen_snapshot().tip && p::pen_eraser_pressed());

    // A stale PenLeave while contact is held does not clear active pen state.
    p::Event stale_leave;
    stale_leave.type = p::EventType::PenLeave;
    stale_leave.window = 0;
    stale_leave.pointer_kind = p::PointerKind::Pen;
    stale_leave.pressure = 0.0f;
    p::backend::queue_event(stale_leave);
    poll_at(650);
    JAGE_CHECK(p::pen_snapshot().in_range && p::pen_snapshot().contact && p::pen_snapshot().eraser);

    p::Event blur;
    blur.type = p::EventType::WindowBlur;
    blur.window = 0;
    p::backend::queue_event(blur);
    poll_at(700);
    JAGE_CHECK(!p::pen_snapshot().in_range && !p::pen_snapshot().contact && p::pen_eraser_released() && p::pen_in_range_released());
    p::Event focus;
    focus.type = p::EventType::WindowFocus;
    focus.window = 0;
    p::backend::queue_event(focus);
    poll_at(750);

    // Cursor lock emits a Cancelled record into pointer_event_at; pre-poll reset preserves queued pen coords and flags.
    p::inject_mouse_move(0, 24.0f, 36.0f);
    p::inject_mouse_button(0, p::MouseButton::Left, true);
    poll_at(800);
    p::set_cursor_mode(0, p::CursorMode::Locked, false);
    poll_at(850);
    p::PointerState lock_ev{};
    JAGE_CHECK(p::pointer_event_count(0) == 1 && p::pointer_event_at(0, 0, 200, 200, 1.0f, lock_ev));
    JAGE_CHECK(lock_ev.id == p::kMousePointer && lock_ev.phase == p::TouchPhase::Cancelled && lock_ev.pressure == 0.0f && lock_ev.radius == 0.0f);
    p::set_cursor_mode(0, p::CursorMode::None, true);

    p::PenInput queued_pen;
    queued_pen.id = 88u;
    queued_pen.phase = p::TouchPhase::Began;
    queued_pen.x = 42.0f;
    queued_pen.y = 54.0f;
    queued_pen.pressure = 0.7f;
    queued_pen.eraser = true;
    queued_pen.barrel = true;
    queued_pen.in_range = true;
    p::inject_pen(0, queued_pen);
    p::reset_injected_input();
    p::set_input_timestamp(900);
    std::vector<p::Event> reset_evs;
    (void)p::poll_events(reset_evs);
    const auto cancel_it = std::find_if(reset_evs.begin(), reset_evs.end(), [](const p::Event& e) {
        return e.type == p::EventType::TouchCancelled && e.pointer_kind == p::PointerKind::Pen && e.touch == 88u;
    });
    JAGE_CHECK(cancel_it != reset_evs.end() && cancel_it->x == 42.0f && cancel_it->y == 54.0f && cancel_it->eraser && cancel_it->barrel);
    clear_input();
}

// The pen in the mouse's place: every point goes through with its values, the mouse and a second pen stay out of a stroke, a side button
// over the tablet is a mouse button of its own, and a tablet pulled out ends the contact where it was.
JAGE_TEST(pointers, a_pen_stands_in_the_mouses_place_and_nothing_else_ends_its_stroke) {
    p::PenPointer pen;
    std::vector<p::Event> out;
    const auto send = [&](p::EventType type, float x, std::uint32_t id = 1, bool barrel = false, p::PointerKind kind = p::PointerKind::Pen) {
        p::Event e;
        e.type = type;
        e.pointer_kind = kind;
        e.touch = id;
        e.x = x;
        e.pressure = 0.5f;
        e.turn = 2;
        e.barrel = barrel;
        out.clear();
        pen.take(e, false, out);
    };
    using T = p::EventType;
    send(T::PenHover, 1);
    JAGE_CHECK(out.size() == 1 && out[0].type == T::MouseMove);
    send(T::PenHover, 1, 1, true);
    JAGE_CHECK(out.size() == 2 && out[1].type == T::MouseDown && out[1].button == p::MouseButton::Right);
    send(T::PenHover, 2);
    JAGE_CHECK(out.size() == 2 && out[1].type == T::MouseUp && out[1].button == p::MouseButton::Right);
    send(T::TouchBegan, 3);
    JAGE_CHECK(out.size() == 1 && out[0].type == T::MouseDown && out[0].button == p::MouseButton::Left && out[0].pressure == 0.5f && out[0].turn == 2);
    send(T::MouseMove, 90, 0, false, p::PointerKind::Mouse);
    JAGE_CHECK(out.empty());
    send(T::MouseUp, 90, 0, false, p::PointerKind::Mouse);
    JAGE_CHECK(out.empty());
    send(T::TouchMoved, 80, 2);
    JAGE_CHECK(out.empty());
    send(T::TouchMoved, 4, 1, true);
    JAGE_CHECK(out.size() == 1 && out[0].type == T::MouseMove && out[0].barrel && pen.presses());
    send(T::TouchCancelled, 4);
    JAGE_CHECK(out.size() == 1 && out[0].type == T::TouchCancelled && !pen.presses());

    namespace m = jage::platform::macos;
    m::TabletTranslator tablet;
    m::TabletPointSample s;
    s.action = m::TabletAction::Down;
    s.x = 5;
    s.pressure = 0.5f;
    s.turn = 450;
    s.button_mask = 5;
    out.clear();
    tablet.point(s, 1, out);
    JAGE_CHECK(out.size() == 1 && std::fabs(out[0].turn - 1.5707963f) < 1e-5f && out[0].upper && !out[0].barrel);
    out.clear();
    tablet.lose(1, out);
    JAGE_CHECK(out.size() == 2 && out[0].type == T::TouchCancelled && out[0].x == 5 && out[1].type == T::PenLeave && !tablet.in_contact());
}
