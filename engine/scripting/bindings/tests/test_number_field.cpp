#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "android_translate.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/window.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
namespace a = jage::platform::android;
namespace sc = jage::scripting;

namespace {
int confirms = 0, changes = 0;
double confirmed = 0;
void receive(void*, std::uint64_t, JageUiEvent* event) {
    if (event->kind == JAGE_UI_CHANGE) ++changes;
    if (event->kind == JAGE_UI_CONFIRM) { ++confirms; confirmed = event->value; }
}
void frame() {
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    sc::bindings::frame(1.0f / 60.0f);
}
void key(p::Key code, char32_t text = 0, bool repeat = false) {
    p::Event event;
    event.type = p::EventType::KeyDown;
    event.key = code;
    event.repeat = repeat;
    p::backend::queue_event(event);
    if (text != 0) { event.type = p::EventType::Text; event.codepoint = static_cast<std::uint32_t>(text); p::backend::queue_event(event); }
    frame();
}
std::uint64_t open_document(std::string_view markup, std::uint64_t& field) {
    const JageApi& api = sc::api();
    confirms = changes = 0;
    confirmed = 0;
    api.ui_attach(&receive);
    const std::uint64_t doc = api.ui_document_create(0, 0);
    if (api.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) == 0) return doc;
    (void)api.ui_element_query(api.ui_document_root(doc), "#n", 2, &field, 1);
    api.ui_element_set_user(field, &confirms);
    api.ui_element_listen(field, (1u << JAGE_UI_CHANGE) | (1u << JAGE_UI_CONFIRM));
    frame();
    return doc;
}
void close_document(std::uint64_t doc) {
    sc::api().ui_document_destroy(doc);
    sc::api().ui_attach(nullptr);
    sc::bindings::reset();
}
}

JAGE_TEST(number_field, platform_digits_and_keypad_enter_once_with_or_without_text_events) {
    sc::bindings::install();
    const JageApi& api = sc::api();
    sc::bindings::bind_window(0, 320, 480, 1);
    std::uint64_t field = 0;
    const std::uint64_t doc = open_document(R"(<UI><NumberField name="n" high="999"/></UI>)", field);
    JAGE_CHECK(field != 0);
    api.ui_element_focus(field);
    key(p::Key::Backspace);
    key(p::Key::D1, '1');
    key(p::Key::Kp2, '2');
    JAGE_CHECK(api.ui_element_value(field) == 12);
    key(p::Key::D3);
    JAGE_CHECK(api.ui_element_value(field) == 123);
    key(p::Key::Backspace, 0, true);
    JAGE_CHECK(api.ui_element_value(field) == 12);
    key(p::Key::KpEnter);
    JAGE_CHECK(confirms == 1 && confirmed == 12 && changes > 0);
    key(p::Key::Enter);
    key(p::Key::D4);  // the reopened pad's first digit replaces the value
    JAGE_CHECK(api.ui_element_value(field) == 4);
    key(p::Key::Escape);
    JAGE_CHECK(api.ui_element_value(field) == 12 && confirms == 1);
    close_document(doc);
}

// The layout's character counts, not the key's position: German '-' sits on the Slash key, AZERTY's unshifted 1 key types '&'.
JAGE_TEST(number_field, the_frames_text_decides_over_the_key_position) {
    sc::bindings::install();
    const JageApi& api = sc::api();
    sc::bindings::bind_window(0, 320, 480, 1);
    std::uint64_t field = 0;
    const std::uint64_t doc = open_document(R"(<UI><NumberField name="n" low="-50" high="50" value="12"/></UI>)", field);
    api.ui_element_focus(field);
    key(p::Key::Slash, '-');
    JAGE_CHECK(api.ui_element_value(field) == -12);
    key(p::Key::Minus, U'ß');
    JAGE_CHECK(api.ui_element_value(field) == -12);
    key(p::Key::D1, '&');
    JAGE_CHECK(api.ui_element_value(field) == -12);
    key(p::Key::Enter);
    JAGE_CHECK(confirms == 1 && confirmed == -12);
    close_document(doc);
}

// A Pixel 8a's screen (1080 x 2400 pixels, 2.625 pixels a point) under a points panel: 44 point keys, taps given in pixels
// and a hardware key as the Android layer translates them.
JAGE_TEST(number_field, android_touches_and_keys_enter_a_value_on_a_points_panel) {
    sc::bindings::install();
    const JageApi& api = sc::api();
    constexpr float kScale = 2.625f;
    sc::bindings::bind_window(0, 1080, 2400, kScale);
    std::uint64_t field = 0;
    const std::uint64_t doc = open_document(R"(<UI><NumberField name="n" low="1" high="1000" value="100" unit="mm" style="width: 180px; margin-top: 300px"/></UI>)", field);
    JageUiPanel panel{};
    panel.scale_with_screen = JAGE_UI_SCALE_CONSTANT_PHYSICAL_SIZE;
    panel.scale = 1;
    api.ui_document_set_panel(doc, &panel);
    frame();
    api.ui_document_panel(doc, &panel);
    JageUiLayout root{};
    api.ui_element_layout(api.ui_document_root(doc), &root);
    JAGE_CHECK(panel.scale == kScale && root.world_width > 411 && root.world_width < 412 && root.world_height > 914 && root.world_height < 915);
    const auto centre = [&](std::uint64_t element, float& x, float& y) -> float {
        JageUiLayout l{};
        api.ui_element_layout(element, &l);
        x = (l.world_x + l.world_width / 2) * kScale;  // a touch in the screen's pixels
        y = (l.world_y + l.world_height / 2) * kScale;
        return l.world_height;
    };
    const auto tap = [&](float x, float y) {
        std::vector<p::Event> events;
        const std::array<a::PointerSample, 1> finger{{{0, x, y, 0.5f}}};
        a::MotionInput m;
        m.pointers = finger;
        m.scale = kScale;
        m.action = a::kMotionDown;
        JAGE_CHECK(a::translate_motion(m, 0, events));
        for (const p::Event& e : events) p::backend::queue_event(e);
        frame();
        events.clear();
        m.action = a::kMotionUp;
        JAGE_CHECK(a::translate_motion(m, 0, events));
        for (const p::Event& e : events) p::backend::queue_event(e);
        frame();
    };
    const auto pad_key = [&](std::string_view name) {
        std::array<std::uint64_t, 20> keys{};
        const std::uint32_t n = api.ui_element_query(api.ui_document_root(doc), ".jage-number-pad__key", 21, keys.data(), static_cast<std::uint32_t>(keys.size()));
        for (std::uint32_t i = 0; i < n && i < keys.size(); ++i) {
            std::array<char, 16> value{};
            const std::uint32_t length = api.ui_element_attribute(keys[i], "data-key", 8, value.data(), static_cast<std::uint32_t>(value.size()));
            if (length > value.size() || std::string_view(value.data(), length) != name) continue;
            float x = 0, y = 0;
            JAGE_CHECK(centre(keys[i], x, y) >= 44);
            tap(x, y);
            return true;
        }
        return false;
    };
    const auto android_key = [&](std::int32_t keycode) {
        p::Event e;
        JAGE_CHECK(a::translate_key(a::KeyInput{a::kKeyActionDown, keycode, 0, 0}, 0, e));
        p::backend::queue_event(e);
        frame();
    };
    float x = 0, y = 0;
    centre(field, x, y);
    tap(x, y);
    std::uint64_t pad = 0;
    JAGE_CHECK(api.ui_element_query(api.ui_document_root(doc), ".jage-number-pad", 16, &pad, 1) == 1);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(pad_key("backspace"));
    JAGE_CHECK(pad_key("4") && pad_key("2"));
    android_key(12);  // AKEYCODE_5: no text event on Android
    JAGE_CHECK(api.ui_element_value(field) == 425);
    android_key(67);  // AKEYCODE_DEL
    JAGE_CHECK(pad_key("7") && api.ui_element_value(field) == 427 && confirms == 0);
    JAGE_CHECK(pad_key("confirm"));
    JAGE_CHECK(confirms == 1 && confirmed == 427 && api.ui_element_query(api.ui_document_root(doc), ".jage-number-pad", 16, &pad, 1) == 0);
    // the display turns after the start (rotations 0 to 3): Android's window turns with it and reports its pixels upright,
    // the swapchain's pre-rotation is the renderer's; the document follows the window and a tap lands on the same element
    for (std::uint32_t rotation = 0; rotation < 4; ++rotation) {
        const bool landscape = rotation % 2 == 1;
        sc::bindings::bind_window(0, landscape ? 2400 : 1080, landscape ? 1080 : 2400, kScale);
        frame();
        api.ui_element_layout(api.ui_document_root(doc), &root);
        JAGE_CHECK((landscape ? root.world_width > 914 && root.world_height < 412 : root.world_width < 412 && root.world_height > 914));
        centre(field, x, y);
        tap(x, y);
        JAGE_CHECK(api.ui_element_query(api.ui_document_root(doc), ".jage-number-pad", 16, &pad, 1) == 1);
        JAGE_CHECK(pad_key("1") && pad_key(std::string(1, static_cast<char>('0' + rotation))) && pad_key("confirm"));
        JAGE_CHECK(confirms == static_cast<int>(rotation) + 2 && confirmed == 10 + rotation);
    }
    close_document(doc);
}

namespace {
int cancels = 0, defaults = 0;
bool take_cancel = true;
void on_cancel(void*, std::uint64_t, JageUiEvent* event) {
    if (event->kind != JAGE_UI_CANCEL) return;
    ++cancels;
    if (take_cancel) event->stop |= JAGE_UI_PREVENT_DEFAULT;
}
void count_default() noexcept { ++defaults; }
}

// Acceptance (manual 04, "Back"): Android's Back reaches the UI as Escape and its navigation cancel; a Back the UI took runs no
// platform default, one nothing took runs it once at the next poll, and with the default off none does.
JAGE_TEST(back, android_back_is_escape_and_the_ui_cancel_and_only_an_untaken_one_runs_the_default) {
    sc::bindings::install();
    const JageApi& api = sc::api();
    sc::bindings::bind_window(0, 320, 480, 1);
    p::backend::set_back_action(&count_default);
    api.ui_attach(&on_cancel);
    const std::uint64_t doc = api.ui_document_create(0, 0);
    const std::string_view markup = R"(<UI><Button name="picker" focusable="true" text="Deutsch"/></UI>)";
    JAGE_CHECK(api.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    std::uint64_t picker = 0;
    JAGE_CHECK(api.ui_element_query(api.ui_document_root(doc), "#picker", 7, &picker, 1) == 1);
    api.ui_element_set_user(picker, &cancels);
    api.ui_element_listen(picker, 1u << JAGE_UI_CANCEL);
    frame();
    api.ui_element_focus(picker);  // the open element holds the focus, as a language picker does
    const auto back = [] {
        for (const std::int32_t action : {a::kKeyActionDown, a::kKeyActionUp}) {
            p::Event e;
            JAGE_CHECK(a::translate_key(a::KeyInput{action, a::kKeycodeBack, 0, 0}, 0, e) && e.key == p::Key::Escape && e.back && e.native_key == 4);
            p::backend::queue_event(e);
        }
        frame();  // routes the Back
        frame();  // the next poll decides its default
    };
    back();
    JAGE_CHECK(cancels == 1 && defaults == 0);
    take_cancel = false;
    back();
    JAGE_CHECK(cancels == 2 && defaults == 1);
    JAGE_CHECK(api.app_get(JAGE_APP_BACK_DEFAULT) == 1 && api.app_set(JAGE_APP_BACK_DEFAULT, 0) == 1 && api.app_get(JAGE_APP_BACK_DEFAULT) == 0);
    back();
    JAGE_CHECK(cancels == 3 && defaults == 1);
    JAGE_CHECK(api.app_set(JAGE_APP_BACK_DEFAULT, 1) == 1);
    key(p::Key::Escape);  // a desktop Escape is no Back
    frame();
    JAGE_CHECK(cancels == 4 && defaults == 1);
    p::backend::set_back_action(nullptr);
    api.ui_document_destroy(doc);
    api.ui_attach(nullptr);
    sc::bindings::reset();
}
