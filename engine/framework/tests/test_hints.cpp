#include <memory>

#include "jage/framework/menu_assets.hpp"
#include "jage/framework/menu_stack.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"
#include "jage/text/localization.hpp"

namespace {
namespace p = jage::platform;
namespace ui = jage::ui;
using namespace jage::framework;

JAGE_TEST(hint_bar, active_device_glyphs_and_pointer_actions) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    ui::Document doc;
    doc.set_size(720, 480);
    JAGE_CHECK(doc.load_markup(R"(<UI><Button name="play" text="Play"/></UI>)"));
    PauseRequests pause;
    MenuHost host;
    host.open = [&](const ScreenDesc&, int) { return ScreenView{&doc, 1}; };
    MenuStack stack(pause, std::move(host));
    ScreenDesc desc;
    desc.id = "main";
    desc.markup = "main.xml";
    JAGE_CHECK(stack.register_screen(desc) && stack.push("main"));
    auto* confirm = doc.find("jage-confirm");
    auto* back = doc.find("jage-back");
    JAGE_CHECK(confirm && back);
    if (!confirm || !back) return;
    JAGE_CHECK(confirm->attribute("glyph-keyboard") == "key/enter" && back->attribute("glyph-keyboard") == "key/escape");
    JAGE_CHECK(confirm->attribute("glyph-gamepad") == "pad/south" && back->attribute("glyph-gamepad") == "pad/east");
    auto* image = confirm->child(0);
    JAGE_CHECK(image && image->type() == "InputGlyph");
    if (!image) return;
    auto width = [&] { return doc.measure_input_glyph(*image, nullptr, 24.0f, true).width; };
    const float keyboard = width();
    const auto pad = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    p::GamepadState state;
    state.connected = true;
    state.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, state));
    (void)p::poll_events(events);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::GamepadLetters && width() == 24.0f && keyboard > width());
    int submits = 0, cancels = 0;
    doc.find("play")->on_click = [&](ui::Element&) { ++submits; };
    doc.root().on_navigation = [&](ui::Element&, ui::NavigationEvent& e) {
        if (e.kind == ui::NavigationEvent::Kind::Cancel) ++cancels;
    };
    p::pin_device_class(p::DeviceClass::Touch);
    (void)p::poll_events(events);
    (void)doc.update();
    JAGE_CHECK(width() == 0 && back->text() == "Back");
    for (const auto* item : {confirm, back}) {
        const auto box = item->box().world;
        ui::PointerEvent tap{box.x + 3, box.y + 3, ui::PointerButton::Left};
        tap.touch = item == back;
        if (tap.touch) tap.pointer_type = ui::PointerType::Touch;
        doc.pointer_down(tap);
        doc.pointer_up(tap);
    }
    JAGE_CHECK(submits == 1 && cancels == 1 && doc.focused() == doc.find("play"));
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    (void)p::poll_events(events);
    (void)doc.update();
    JAGE_CHECK(width() == keyboard);
}

JAGE_TEST(hint_bar, a_screen_that_read_its_terms_before_the_bar_shows_the_language) {
    auto language = std::make_shared<jage::text::LocalizationManager>();
    JAGE_CHECK(menu_terms(*language) && language->set_language("de"));
    ui::Document doc;
    doc.set_size(720, 480);
    doc.set_localization(language);
    JAGE_CHECK(doc.load_markup(R"(<UI><Button name="play" text="Play"/></UI>)"));
    doc.pull_localization();
    PauseRequests pause;
    MenuHost host;
    host.open = [&](const ScreenDesc&, int) { return ScreenView{&doc, 1}; };
    MenuStack stack(pause, std::move(host));
    ScreenDesc desc;
    desc.id = "main";
    desc.markup = "main.xml";
    JAGE_CHECK(stack.register_screen(desc) && stack.push("main"));
    (void)doc.update();
    auto* confirm = doc.find("jage-confirm");
    auto* back = doc.find("jage-back");
    JAGE_CHECK(confirm && back);
    if (!confirm || !back) return;
    JAGE_CHECK(confirm->text() == "Bestätigen" && back->text() == "Zurück");
}
}  // namespace
