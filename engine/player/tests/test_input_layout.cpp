#include "input_devices.hpp"
#include "jage/platform/backend.hpp"
#include "jage/test/test.hpp"

namespace {
namespace p = jage::platform;
namespace json = jage::core::json;
using jage::player::KeyScript;

std::string german_label(p::Key key) {
    if (key == p::Key::Y) return "Z";
    if (key == p::Key::Z) return "Y";
    if (key == p::Key::Semicolon) return "Ö";
    return p::backend::english_key_label(key);
}

std::string trace(std::string_view text, KeyScript::Label label) {
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    json::Value script;
    json::ParseError parse;
    JAGE_CHECK(json::parse(text, script, parse));
    KeyScript keys;
    std::string error;
    for (const auto& row : script.as_array()) JAGE_CHECK(keys.append(row, error, label));
    keys.finish();
    std::string result;
    constexpr p::Key observed[] = {p::Key::Z, p::Key::Y, p::Key::Semicolon};
    for (std::uint64_t frame = 1; frame <= 5; ++frame) {
        (void)keys.apply(frame, 0);
        (void)p::poll_events(events);
        for (const p::Key key : observed) {
            const int bits = (p::key_down(key) ? 4 : 0) | (p::key_pressed(key) ? 2 : 0) | (p::key_released(key) ? 1 : 0);
            result += static_cast<char>('0' + bits);
        }
        result += ':';
        for (const auto& event : events) {
            if (event.type != p::EventType::KeyDown && event.type != p::EventType::KeyUp) continue;
            result += event.type == p::EventType::KeyDown ? '+' : '-';
            result += p::backend::english_key_label(event.key);
        }
        result += '\n';
    }
    keys.cancel(0);
    (void)p::poll_events(events);
    return result;
}
}  // namespace

JAGE_TEST(input_layout, physical_script_has_the_same_trace_on_us_and_german_layouts) {
    constexpr std::string_view script = R"([
        {"frame":1,"key":"Z"}, {"frame":1,"down":";"},
        {"frame":2,"key":"Z"}, {"frame":3,"key":"Y"}, {"frame":4,"up":";"}
    ])";
    const auto us = trace(script, p::backend::english_key_label);
    const auto german = trace(script, german_label);
    JAGE_CHECK(us == "606:+Z+;\n704:-Z+Z\n164:-Z+Y\n011:-Y-;\n000:\n");
    JAGE_CHECK(german == us);
    JAGE_CHECK(trace(R"([{"frame":1,"key":"layout:Z"},{"frame":1,"key":"layout:Ö"}])", german_label)
        == "066:+Y+;\n011:-Y-;\n000:\n000:\n000:\n");
}

JAGE_TEST(input_layout, managed_names_and_nearest_spellings_beside_physical_labels) {
    KeyScript keys;
    jage::player::GamepadScript pads;
    p::MouseButton mouse{};
    json::Value row;
    json::ParseError pe;
    std::string error;
    const auto read = [&](std::string_view text) { return json::parse(text, row, pe); };
    JAGE_CHECK(read(R"({"frame":1,"key":"Down"})") && keys.append(row, error));
    JAGE_CHECK(read(R"({"frame":2,"key":"Down Arrow"})") && keys.append(row, error));
    JAGE_CHECK(read(R"({"frame":3,"key":"Dwon"})") && !keys.append(row, error) && error.find("Down") != std::string::npos);
    JAGE_CHECK(read(R"({"frame":1,"click":[0,0],"button":"Middel"})") && !jage::player::script_mouse_button(row, mouse, error) && error.find("Middle") != std::string::npos);
    JAGE_CHECK(read(R"({"frame":1,"gamepad":{"id":0,"frames":1,"buttons":["DpadU"]}})") && !pads.append(row, error) && error.find("DpadUp") != std::string::npos);
}

JAGE_TEST(input_layout, gamepad_script_accepts_device_class_and_rejects_mismatches) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);

    json::Value ok_doc;
    json::ParseError pe;
    JAGE_CHECK(json::parse(R"([
        {"frame":1,"gamepad":{"id":0,"frames":2,"class":"gamepad-shapes","buttons":["South"]}},
        {"frame":4,"gamepad":{"id":0,"frames":1,"class":"gamepad-shapes","buttons":["East"]}}
    ])", ok_doc, pe));
    jage::player::GamepadScript gp;
    std::string error;
    for (const auto& row : ok_doc.as_array()) JAGE_CHECK(gp.append(row, error));
    JAGE_CHECK(gp.finish(error) && gp.start(error));
    (void)gp.apply(1);
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::GamepadShapes);
    gp.cancel();
    (void)p::poll_events(events);

    // unknown class refused
    json::Value bad_cls;
    JAGE_CHECK(json::parse(R"({"frame":1,"gamepad":{"id":0,"frames":1,"class":"keyboard-mouse"}})", bad_cls, pe));
    jage::player::GamepadScript gp_bad;
    JAGE_CHECK(!gp_bad.append(bad_cls, error) && error.find("unknown gamepad class") != std::string::npos);

    // conflicting classes on one id refused
    json::Value conflict;
    JAGE_CHECK(json::parse(R"([
        {"frame":1,"gamepad":{"id":0,"frames":1,"class":"gamepad-letters"}},
        {"frame":3,"gamepad":{"id":0,"frames":1,"class":"gamepad-shapes"}}
    ])", conflict, pe));
    jage::player::GamepadScript gp_conf;
    JAGE_CHECK(gp_conf.append(conflict.as_array()[0], error));
    JAGE_CHECK(!gp_conf.append(conflict.as_array()[1], error) && error.find("more than one class") != std::string::npos);
}
