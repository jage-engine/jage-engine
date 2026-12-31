#include <string>
#include <vector>

#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/layout.hpp"

namespace ui = jage::ui;

JAGE_TEST(events, a_number_field_is_registered_and_round_trips_its_settings) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><NumberField name="width" value="12.5" low="1" high="999.5" decimal-places="1" unit="mm"/></UI>)"));
    JAGE_CHECK(doc.issues().empty());
    const ui::Element* field = doc.find("width");
    JAGE_CHECK(field != nullptr && field->type() == "NumberField" && field->focusable());
    doc.set_size(320, 480);
    doc.update();
    JAGE_CHECK(field->value() == 12.5 && field->text() == "12.5");
    const std::string markup = ui::serialize_markup(doc.root());
    ui::Document copy;
    JAGE_CHECK(copy.load_markup(markup));
    JAGE_CHECK(copy.find("width")->attribute("unit") == "mm" && copy.find("width")->attribute("decimal-places") == "1");
}

namespace {
void tap(ui::Document& doc, ui::Element& element, bool touch = true) {
    doc.update();
    const ui::Rect r = element.box().world;
    ui::PointerEvent event;
    event.x = r.x + r.width - 4;
    event.y = r.y + r.height / 2;
    event.button = ui::PointerButton::Left;
    event.touch = touch;
    doc.pointer_move(event);
    doc.pointer_down(event);
    doc.pointer_up(event);
    doc.update();
}
bool pad_key(ui::Document& doc, std::string_view key, bool touch = true) {
    for (ui::Element* button : doc.query(".jage-number-pad__key")) {
        if (button->attribute("data-key") != key) continue;
        tap(doc, *button, touch);
        return true;
    }
    return false;
}
void erase(ui::Document& doc, ui::Element& field) {
    doc.key_down({ui::Key::End});
    const std::size_t size = field.text().size();
    for (std::size_t i = 0; i < size; ++i) doc.key_down({ui::Key::Backspace});
}
}

JAGE_TEST(events, the_number_pad_accepts_touch_digits_decimals_backspace_and_confirm) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><NumberField name="width" low="1" high="250" decimal-places="1" value="10" unit="mm" style="width: 180px"/></UI>)"));
    doc.set_size(320, 480);
    doc.update();
    ui::Element& field = *doc.find("width");
    int changes = 0, confirms = 0;
    double confirmed = 0;
    field.on_change = [&](ui::Element&) { ++changes; };
    field.on_confirm = [&](ui::Element& e) { ++confirms; confirmed = e.value(); };
    tap(doc, field);
    JAGE_CHECK(!doc.query(".jage-number-pad").empty() && doc.focused() == &field);
    erase(doc, field);
    JAGE_CHECK(pad_key(doc, "1") && pad_key(doc, "2") && pad_key(doc, ".") && pad_key(doc, "5"));
    JAGE_CHECK(field.text() == "12.5" && field.value() == 12.5 && field.display_text() == "12.5 mm");
    JAGE_CHECK(doc.query(".jage-number-pad__value").front()->text() == "12.5 mm");
    JAGE_CHECK(pad_key(doc, "6") && field.text() == "12.5");
    JAGE_CHECK(pad_key(doc, "backspace") && field.text() == "12.");
    JAGE_CHECK(pad_key(doc, "3") && pad_key(doc, "confirm"));
    JAGE_CHECK(confirms == 1 && confirmed == 12.3 && changes > 0 && doc.query(".jage-number-pad").empty());
}

JAGE_TEST(events, number_field_limits_filter_typing_and_only_complete_values_confirm) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><NumberField name="n" low="10" high="25" value="10"/></UI>)"));
    doc.set_size(320, 480);
    doc.update();
    ui::Element& field = *doc.find("n");
    int confirms = 0;
    field.on_confirm = [&](ui::Element&) { ++confirms; };
    doc.focus(&field);
    erase(doc, field);
    doc.key_down({ui::Key::D2});
    doc.key_down({ui::Key::Enter});
    JAGE_CHECK(field.text() == "2" && field.value() == 10 && confirms == 0);
    doc.key_down({ui::Key::D6});
    JAGE_CHECK(field.text() == "2");
    doc.key_down({ui::Key::D5});
    doc.key_down({ui::Key::Decimal});
    doc.text_input("x");
    doc.text_input("e3");
    JAGE_CHECK(field.text() == "25" && field.value() == 25 && !pad_key(doc, "."));
    doc.key_down({ui::Key::Enter});
    JAGE_CHECK(confirms == 1 && doc.query(".jage-number-pad").empty());
    doc.key_down({ui::Key::Enter});
    erase(doc, field);
    doc.text_input("10");
    doc.key_down({ui::Key::Enter});
    JAGE_CHECK(confirms == 2 && field.value() == 10);
}

JAGE_TEST(events, cancel_focus_loss_and_release_restore_the_number_and_its_binding) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><NumberField name="n" bind="width" high="999" value="10"/><Button name="other" text="Other"/></UI>)"));
    auto data = std::make_shared<ui::JsonSource>();
    (void)data->set("width", jage::core::json::Value(10.0));
    doc.set_data_source(data);
    doc.set_size(320, 480);
    doc.update();
    ui::Element& field = *doc.find("n");
    int confirms = 0;
    field.on_confirm = [&](ui::Element&) { ++confirms; };
    for (int mode = 0; mode < 6; ++mode) {
        tap(doc, field, false);
        erase(doc, field);
        doc.text_input("25");
        doc.update();
        JAGE_CHECK(field.value() == 25);
        if (mode == 0) JAGE_CHECK(pad_key(doc, "cancel", false));
        else if (mode == 1) doc.key_down({ui::Key::Escape});
        else if (mode == 2) doc.key_down({ui::Key::Tab});
        else if (mode == 3) doc.focus(doc.find("other"));
        else if (mode == 4) doc.pointer_cancel();
        else doc.release(&field);
        JAGE_CHECK(field.value() == 10 && doc.query(".jage-number-pad").empty());
        jage::core::json::Value value;
        JAGE_CHECK(data->get("width", value) && value.as_double() == 10);
    }
    JAGE_CHECK(confirms == 0);
}

JAGE_TEST(events, a_number_pad_is_an_overlay_clamped_to_the_panel_and_keeps_field_focus) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement style="height: 70px; overflow: hidden; position: absolute; right: 0; bottom: 0"><NumberField name="n" value="12" style="width: 100px"/></VisualElement><Button name="behind" text="Behind" style="position: absolute; width: 320px; height: 300px"/></UI>)"));
    doc.set_size(320, 480);
    doc.update();
    ui::Element& field = *doc.find("n");
    doc.focus(&field);
    doc.update();
    const auto pads = doc.query(".jage-number-pad");
    JAGE_CHECK(pads.size() == 1 && pads[0]->parent() == &doc.root());
    const ui::Rect r = pads[0]->box().world;
    JAGE_CHECK(r.x >= 0 && r.y >= 0 && r.x + r.width <= 320 && r.y + r.height <= 480);
    erase(doc, field);
    for (const char digit : std::string("0123456789")) {
        erase(doc, field);
        JAGE_CHECK(pad_key(doc, std::string(1, digit), false));
        JAGE_CHECK(field.value() == digit - '0' && doc.focused() == &field);
    }
    JAGE_CHECK(pad_key(doc, "confirm", false));
    JAGE_CHECK(field.value() == 9 && doc.query(".jage-number-pad").empty());
}

JAGE_TEST(events, number_fields_share_caret_edits_and_reject_invalid_ranges) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><NumberField name="n" low="-20" high="20" decimal-places="2" value="12.5"/><NumberField name="bad" low="5" high="1"/></UI>)"));
    doc.set_size(320, 480);
    doc.update();
    ui::Element& field = *doc.find("n");
    doc.focus(&field);
    erase(doc, field);
    doc.text_input("12,5");
    doc.key_down({ui::Key::Home});
    doc.key_down({ui::Key::Delete});
    JAGE_CHECK(field.text() == "2.5" && field.value() == 2.5);
    doc.key_down({ui::Key::Minus});
    JAGE_CHECK(field.text() == "-2.5" && field.value() == -2.5);
    doc.key_down({ui::Key::Enter});
    JAGE_CHECK(field.text() == "-2.50");
    doc.focus(doc.find("bad"));
    doc.text_input("4");
    JAGE_CHECK(doc.query(".jage-number-pad").empty());
    field.set_enabled(false);
    doc.focus(&field);
    doc.key_down({ui::Key::D1});
    JAGE_CHECK(doc.query(".jage-number-pad").empty() && field.value() == -2.5);
}

JAGE_TEST(events, a_tap_on_the_pad_between_its_keys_keeps_the_entry) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><NumberField name="n" high="999" value="5" style="width: 180px"/></UI>)"));
    doc.set_size(320, 480);
    doc.update();
    ui::Element& field = *doc.find("n");
    tap(doc, field);
    erase(doc, field);
    JAGE_CHECK(pad_key(doc, "4") && pad_key(doc, "2"));
    ui::Element& readout = *doc.query(".jage-number-pad__value").front();
    tap(doc, readout);
    const auto pads = doc.query(".jage-number-pad");
    JAGE_CHECK(pads.size() == 1 && field.value() == 42);
    if (pads.empty()) return;
    const ui::Rect pad = pads.front()->box().world;
    ui::PointerEvent corner;
    corner.x = pad.x + 1;
    corner.y = pad.y + pad.height - 1;
    corner.button = ui::PointerButton::Left;
    corner.touch = true;
    doc.pointer_down(corner);
    doc.pointer_up(corner);
    doc.update();
    JAGE_CHECK(doc.focused() == &field && !doc.query(".jage-number-pad").empty() && field.text() == "42" && field.value() == 42);
    JAGE_CHECK(pad_key(doc, "confirm") && field.value() == 42);
}

JAGE_TEST(events, a_panel_lower_than_the_pad_holds_the_whole_pad) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><NumberField name="n" high="999" value="5" style="width: 180px"/></UI>)"));
    doc.set_size(480, 200);
    doc.update();
    ui::Element& field = *doc.find("n");
    tap(doc, field);
    const auto pads = doc.query(".jage-number-pad");
    JAGE_CHECK(pads.size() == 1);
    if (pads.empty()) return;
    const ui::Rect pad = pads.front()->box().world;
    JAGE_CHECK(pad.y >= 0 && pad.y + pad.height <= 200.5f);
    for (ui::Element* key : doc.query(".jage-number-pad__key")) {
        const ui::Rect r = key->box().world;
        JAGE_CHECK(r.height > 0 && r.y >= pad.y && r.y + r.height <= pad.y + pad.height + 0.5f);
    }
    erase(doc, field);
    JAGE_CHECK(pad_key(doc, "7") && pad_key(doc, "confirm") && field.value() == 7);
    doc.set_size(480, 600);
    tap(doc, field);
    const auto tall = doc.query(".jage-number-pad");
    JAGE_CHECK(tall.size() == 1 && doc.query(".jage-number-pad--compact").empty() && tall.front()->box().world.height > 200);
}

JAGE_TEST(events, the_first_digit_replaces_the_selected_value_and_backspace_edits_it) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><NumberField name="n" low="1" high="1000" decimal-places="1" value="100" style="width: 180px"/></UI>)"));
    doc.set_size(320, 480);
    doc.update();
    ui::Element& field = *doc.find("n");
    tap(doc, field);
    JAGE_CHECK(field.has_class("jage-number-field--selected") && doc.query(".jage-number-pad__value--selected").size() == 1);
    JAGE_CHECK(pad_key(doc, "5") && field.text() == "5" && field.value() == 5 && !field.has_class("jage-number-field--selected"));
    JAGE_CHECK(pad_key(doc, "cancel") && field.value() == 100);
    tap(doc, field);
    JAGE_CHECK(field.has_class("jage-number-field--selected"));
    JAGE_CHECK(pad_key(doc, "backspace") && field.text() == "100." && !field.has_class("jage-number-field--selected"));
    JAGE_CHECK(pad_key(doc, "5") && field.text() == "100.5" && pad_key(doc, "confirm") && field.value() == 100.5);
}

JAGE_TEST(events, a_refused_input_shows_on_the_pads_display_for_a_moment) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><NumberField name="n" low="1" high="1000" value="5" style="width: 180px"/></UI>)"));
    doc.set_size(320, 480);
    doc.update();
    int refused = 0;
    doc.on_event = [&](ui::Element&, std::string_view name) { if (name == "refuse") ++refused; };
    ui::Element& field = *doc.find("n");
    tap(doc, field);
    JAGE_CHECK(pad_key(doc, "5") && pad_key(doc, "0") && pad_key(doc, "0") && field.text() == "500" && refused == 0);
    JAGE_CHECK(pad_key(doc, "0") && field.text() == "500" && refused == 1);
    JAGE_CHECK(doc.query(".jage-number-pad__value--refused").size() == 1);
    doc.update(1.0f);
    JAGE_CHECK(doc.query(".jage-number-pad__value--refused").empty() && field.text() == "500");
}

// A finger holds a key over several frames and rolls a little, off its edge too: inside the touch dead zone (8 points) it still types.
JAGE_TEST(events, a_finger_press_that_spans_frames_and_moves_a_little_still_types) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><NumberField name="n" high="999" value="0" style="width: 180px"/></UI>)"));
    doc.set_size(320, 480);
    doc.update();
    ui::Element& field = *doc.find("n");
    tap(doc, field);
    const auto press = [&](std::string_view key, float dx, float dy) {
        ui::Element* button = nullptr;
        for (ui::Element* b : doc.query(".jage-number-pad__key")) if (b->attribute("data-key") == key) button = b;
        if (button == nullptr) return;
        const ui::Rect r = button->box().world;
        ui::PointerEvent e;
        e.button = ui::PointerButton::Left;
        e.touch = true;
        e.x = r.x + r.width / 2;
        e.y = r.y + r.height / 2;
        doc.pointer_down(e);
        for (int frame = 0; frame < 6; ++frame) {
            doc.update(1.0f / 60);
            e.x += dx / 6;
            e.y += dy / 6;
            doc.pointer_move(e);
        }
        doc.pointer_up(e);
        doc.update(1.0f / 60);
    };
    const float half = doc.query(".jage-number-pad__key").front()->box().world.width / 2;
    press("4", 3, 2);
    press("2", half + 6, 0);
    JAGE_CHECK(field.text() == "42");
    press("7", half + 20, 0);
    JAGE_CHECK(field.text() == "42");
}

namespace {
void press(ui::Document& doc, ui::Element& element) { tap(doc, element, false); }
constexpr const char* kReloaded = R"(<UI><Label name="fresh" text="reloaded"/></UI>)";
}  // namespace

// A press on another control while the pad is open closes the pad and goes on: the control clicks and takes the focus at once.
JAGE_TEST(events, a_press_outside_an_open_pad_reaches_the_control_under_it) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Button name="go" style="position: absolute; left: 0px; top: 0px; width: 80px; height: 30px"/><NumberField name="n" value="5" low="0" high="99" style="position: absolute; left: 0px; top: 40px; width: 120px"/></UI>)"));
    doc.set_size(320, 480);
    doc.update();
    ui::Element& field = *doc.find("n");
    ui::Element& go = *doc.find("go");
    int clicks = 0;
    go.set_focusable(true);
    go.on_click = [&](ui::Element&) { ++clicks; };
    press(doc, field);
    JAGE_CHECK(!doc.query(".jage-number-pad").empty() && doc.focused() == &field);
    const ui::Rect r = go.box().world;
    JAGE_CHECK(ui::pick(doc.root(), r.x + r.width - 4, r.y + r.height / 2) == &go);
    press(doc, go);
    JAGE_CHECK(clicks == 1 && doc.focused() == &go && doc.query(".jage-number-pad").empty());
}

// A text handler that refills a list elsewhere keeps the change event and the binding write of the edit.
JAGE_TEST(events, a_text_handler_that_edits_the_tree_keeps_the_change) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><TextField name="search"/><VisualElement name="results"><Label text="a"/></VisualElement></UI>)"));
    doc.set_size(320, 480);
    doc.update();
    ui::Element& search = *doc.find("search");
    ui::Element& results = *doc.find("results");
    int changes = 0;
    search.on_text_changed = [&](ui::Element&) { results.clear_children(); results.add(ui::make_element("Label")); };
    search.on_change = [&](ui::Element&) { ++changes; };
    doc.focus(&search);
    doc.text_input("x");
    JAGE_CHECK(changes == 1 && search.text() == "x");
}

// Enter in a text field whose change handler loads another document submits nothing on the freed field.
JAGE_TEST(events, enter_after_a_change_handler_reloads_touches_no_freed_field) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement><VisualElement><TextField name="t"/></VisualElement></VisualElement></UI>)"));
    doc.set_size(320, 480);
    doc.update();
    ui::Element& t = *doc.find("t");
    t.on_change = [&](ui::Element&) { (void)doc.load_markup(kReloaded); };
    doc.focus(&t);
    doc.key_down({ui::Key::Enter});
    JAGE_CHECK(doc.find("fresh") != nullptr && doc.focused() == nullptr);
}

// A dropdown whose change handler loads another document reads nothing of the freed dropdown after the item's click.
JAGE_TEST(events, a_dropdown_item_whose_change_reloads_touches_no_freed_dropdown) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Dropdown name="dd" choices="One,Two" style="width: 100px; height: 22px"/></UI>)"));
    doc.set_size(320, 480);
    doc.update();
    ui::Element& dd = *doc.find("dd");
    int clicks = 0;
    dd.on_change = [&](ui::Element&) { (void)doc.load_markup(kReloaded); };
    dd.on_click = [&](ui::Element&) { ++clicks; };
    press(doc, dd);
    JAGE_CHECK(clicks == 1);
    const std::vector<ui::Element*> items = doc.query(".jage-dropdown__item");
    JAGE_CHECK(items.size() == 2);
    if (items.size() == 2) press(doc, *items[1]);
    JAGE_CHECK(doc.find("fresh") != nullptr && clicks == 1);
}

// A number field whose handlers load another document: neither the typed digit nor a focus move touches the freed field.
JAGE_TEST(events, a_number_field_whose_handlers_reload_touches_no_freed_field) {
    constexpr const char* kMarkup = R"(<UI><NumberField name="n" value="5" low="0" high="99"/><TextField name="other"/></UI>)";
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(kMarkup));
    doc.set_size(320, 480);
    doc.update();
    doc.find("n")->on_text_changed = [&](ui::Element&) { (void)doc.load_markup(kReloaded); };
    doc.focus(doc.find("n"));
    doc.text_input("7");
    JAGE_CHECK(doc.find("fresh") != nullptr && doc.focused() == nullptr);
    JAGE_CHECK(doc.load_markup(kMarkup));
    doc.update();
    doc.focus(doc.find("n"));
    doc.text_input("7");
    doc.find("n")->on_change = [&](ui::Element&) { (void)doc.load_markup(kReloaded); };
    doc.focus(doc.find("other"));
    JAGE_CHECK(doc.find("fresh") != nullptr && doc.focused() == nullptr);
}
