#include <cmath>

#include "input_contacts.hpp"
#include "jage/platform/pointer.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
namespace json = jage::core::json;

JAGE_TEST(contacts, scripted_press_pinch_release_and_cancel_have_exact_frame_states) {
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    (void)p::poll_events(events);
    (void)p::pointer_count(0);
    json::Value script;
    json::ParseError parse_error;
    JAGE_CHECK(json::parse(R"([
        {"frame":1,"multi-touch":[{"press":{"id":7,"position":[20,40]}},{"press":{"id":9,"position":[80,40]}}]},
        {"frame":2,"multi-touch":[{"drag":{"id":7,"from":[20,40],"to":[0,40],"frames":2}},{"drag":{"id":9,"from":[80,40],"to":[100,40],"duration":0.5}}]},
        {"frame":5,"release":{"id":7,"position":[0,40]}},
        {"frame":5,"cancel":{"id":9,"position":[100,40]}}
    ])", script, parse_error));
    jage::player::ContactScript contacts;
    std::string error;
    for (const json::Value& row : script.as_array()) JAGE_CHECK(contacts.append(row, 4, error));
    JAGE_CHECK(contacts.finish(error));
    const p::TouchPhase expected[] = {p::TouchPhase::Began, p::TouchPhase::Stationary, p::TouchPhase::Moved, p::TouchPhase::Moved, p::TouchPhase::Ended};
    const float left[] = {20, 20, 10, 0, 0};
    const float right[] = {80, 80, 90, 100, 100};
    for (std::uint64_t frame = 1; frame <= 6; ++frame) {
        (void)contacts.apply(frame, 0);
        p::set_input_timestamp(static_cast<std::int64_t>(frame) * 250'000'000);
        (void)p::poll_events(events);
        JAGE_CHECK(p::pointer_count(0) == (frame == 6 ? 0u : 2u));
        if (frame == 6) continue;
        p::PointerState a, b;
        JAGE_CHECK(p::pointer_at(0, 0, 100, 100, 1, a) && p::pointer_by_id(0, 9, 100, 100, 1, b));
        JAGE_CHECK(a.id == 7 && b.id == 9 && a.phase == expected[frame - 1]);
        JAGE_CHECK(b.phase == (frame == 5 ? p::TouchPhase::Cancelled : expected[frame - 1]));
        JAGE_CHECK(a.x == left[frame - 1] && b.x == right[frame - 1] && a.y == 40 && b.y == 40);
        JAGE_CHECK(a.delta_x == (frame == 3 || frame == 4 ? -10 : 0) && b.delta_x == -a.delta_x);
        JAGE_CHECK(a.timestamp_ns == static_cast<std::int64_t>(frame) * 250'000'000 && b.timestamp_ns == a.timestamp_ns);
    }
}

JAGE_TEST(contacts, named_mouse_buttons_move_while_held_and_release_at_script_end) {
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    const char* names[] = {"left", "right", "middle", "button4", "button5"};
    for (std::size_t i = 0; i < 5; ++i) {
        const auto button = static_cast<p::MouseButton>(i);
        json::Value script;
        json::ParseError parse_error;
        const std::string name = names[i];
        JAGE_CHECK(json::parse(R"([{"frame":1,"mouse-press":{"button":")" + name + R"(","position":[1,2]}},)"
                               R"({"frame":2,"mouse-move":{"button":")" + name + R"(","position":[3,4]}},)"
                               R"({"frame":3,"mouse-drag":{"button":")" + name + R"(","from":[3,4],"to":[9,10],"duration":0.5}}])", script, parse_error));
        jage::player::ContactScript contacts;
        std::string error;
        for (const auto& row : script.as_array()) JAGE_CHECK(contacts.append(row, 4, error));
        JAGE_CHECK(contacts.finish(error));
        for (std::uint64_t frame = 1; frame <= 5; ++frame) {
            (void)contacts.apply(frame, 0);
            (void)p::poll_events(events);
            JAGE_CHECK(p::mouse_down(button) && p::mouse_pressed(button) == (frame == 1));
            float x = 0, y = 0;
            if (frame == 4) JAGE_CHECK(p::pointer_position(0, x, y) && x == 6 && y == 7);
        }
        contacts.cancel(0);
        (void)p::poll_events(events);
        JAGE_CHECK(!p::mouse_down(button) && p::mouse_released(button));
    }
}

JAGE_TEST(contacts, invalid_contact_timelines_are_refused_before_injection) {
    for (const char* text : {
        R"([{"frame":1,"mouse-press":{"button":"bad","position":[1,2]}}])",
        R"([{"frame":1,"mouse-release":{"button":"left","position":[1,2]}}])",
        R"([{"frame":1,"mouse-press":{"button":"left","position":[1,2]}},{"frame":2,"mouse-press":{"button":"left","position":[1,2]}}])",
        R"([{"frame":1,"mouse-press":{"button":"left","position":[1,2]}},{"frame":2,"mouse-drag":{"button":"left","from":[0,0],"to":[10,20],"frames":2}}])",
        R"([{"frame":1,"mouse-drag":{"button":"left","from":[0,0],"to":[10,20],"frames":36001}}])",
        R"([{"frame":1,"release":{"id":3,"position":[1,2]}}])",
        R"([{"frame":1,"press":{"id":3,"position":[1,2]}},{"frame":2,"press":{"id":3,"position":[1,2]}}])",
        R"([{"frame":1,"press":{"id":3,"position":[1,2]}},{"frame":2,"drag":{"id":3,"from":[0,0],"to":[10,20],"frames":2}}])",
        R"([{"frame":1,"drag":{"id":3,"from":[0,0],"to":[10,20],"duration":1}}])",
        R"([{"frame":1,"press":{"id":-1,"position":[1,2]}}])"
    }) {
        json::Value script;
        json::ParseError parse_error;
        JAGE_CHECK(json::parse(text, script, parse_error));
        jage::player::ContactScript contacts;
        std::string error;
        bool valid = true;
        for (const json::Value& row : script.as_array()) if (!contacts.append(row, 0, error)) { valid = false; break; }
        if (valid) valid = contacts.finish(error);
        JAGE_CHECK(!valid && !error.empty());
    }
}

JAGE_TEST(contacts, scripted_pen_and_touch_pressure_radius_tilt_and_eraser_interpolate_and_validate) {
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    (void)p::poll_events(events);
    (void)p::pointer_count(0);
    json::Value script;
    json::ParseError parse_error;
    JAGE_CHECK(json::parse(R"([
        {"frame":1,"press":{"id":2,"position":[10,20],"pressure":0.2,"radius":4,"pen":true,"tilt":[0.25,-0.5],"barrel":true}},
        {"frame":2,"drag":{"id":2,"from":[10,20],"to":[50,20],"frames":2,"pressure":[0.2,0.8],"radius":[4,10],"pen":true,"tilt":[0.5,0.25],"eraser":true}},
        {"frame":5,"release":{"id":2,"position":[50,20],"pen":true,"eraser":true}}
    ])", script, parse_error));
    jage::player::ContactScript contacts;
    std::string error;
    for (const json::Value& row : script.as_array()) JAGE_CHECK(contacts.append(row, 60, error));
    JAGE_CHECK(contacts.finish(error));
    const float exp_p[] = {0.2f, 0.2f, 0.5f, 0.8f, 0.0f};
    const float exp_r[] = {4.0f, 4.0f, 7.0f, 10.0f, 0.0f};
    for (std::uint64_t frame = 1; frame <= 5; ++frame) {
        (void)contacts.apply(frame, 0);
        (void)p::poll_events(events);
        p::PointerState st;
        JAGE_CHECK(p::pointer_by_id(0, 2, 100, 100, 1, st));
        JAGE_CHECK(st.pointer_kind == p::PointerKind::Pen);
        JAGE_CHECK(std::fabs(st.pressure - exp_p[frame - 1]) < 1e-5f);
        JAGE_CHECK(std::fabs(st.radius - exp_r[frame - 1]) < 1e-5f);
        if (frame == 1) JAGE_CHECK(st.barrel && !st.eraser && std::fabs(st.tilt_x - 0.25f) < 1e-5f && std::fabs(st.tilt_y + 0.5f) < 1e-5f);
        if (frame >= 2 && frame <= 4) JAGE_CHECK(st.eraser && std::fabs(st.tilt_x - 0.5f) < 1e-5f && std::fabs(st.tilt_y - 0.25f) < 1e-5f);
    }
    for (const char* bad : {
        R"([{"frame":1,"press":{"id":1,"position":[0,0],"pressure":1.5}}])",
        R"([{"frame":1,"press":{"id":1,"position":[0,0],"radius":-1}}])",
        R"([{"frame":1,"press":{"id":1,"position":[0,0],"pen":true,"tilt":[2,0]}}])",
        R"([{"frame":1,"press":{"id":1,"position":[0,0],"eraser":true}}])"
    }) {
        json::Value s;
        JAGE_CHECK(json::parse(bad, s, parse_error));
        jage::player::ContactScript c;
        std::string e;
        bool ok = true;
        for (const json::Value& row : s.as_array()) if (!c.append(row, 60, e)) { ok = false; break; }
        JAGE_CHECK(!ok && !e.empty());
    }
    p::reset_injected_input();
    (void)p::poll_events(events);
}
