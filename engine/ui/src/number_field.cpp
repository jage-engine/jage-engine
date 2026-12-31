#include "jage/ui/document.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>

#include "jage/core/docs.hpp"
#include "jage/core/json.hpp"

namespace jage::ui {
namespace {
constexpr float kRefusedSeconds = 0.6f;  // how long the display shows a refused input

bool parse_number(std::string_view text, double& value) {
    core::json::Value parsed;
    core::json::ParseError error;
    if (!core::json::parse(text, parsed, error) || (parsed.type() != core::json::Type::Int && parsed.type() != core::json::Type::Double)) return false;
    value = parsed.as_double();
    return std::isfinite(value);
}

struct NumberRange {
    double low = 0, high = 100, scale = 1;
    int places = 0;
    bool valid = true;
    explicit NumberRange(const Element& e) {
        const std::string digits = e.attribute("decimal-places", "0");
        const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), places);
        valid = parsed.ec == std::errc{} && parsed.ptr == digits.data() + digits.size() && places >= 0 && places <= 6;
        valid = parse_number(e.attribute("low", "0"), low) && parse_number(e.attribute("high", "100"), high) && valid;
        if (!valid) return;
        for (int i = 0; i < places; ++i) scale *= 10;
        valid = std::abs(low) <= 1e9 && std::abs(high) <= 1e9;
        low = std::ceil(std::nextafter(low * scale, -INFINITY)) / scale;
        high = std::floor(std::nextafter(high * scale, INFINITY)) / scale;
        valid = valid && low <= high;
    }
    bool contains(double v) const { return valid && v >= low && v <= high; }
    std::string format(double v) const {
        char buffer[64];
        const auto result = std::to_chars(buffer, buffer + sizeof buffer, v == 0 ? 0.0 : v, std::chars_format::fixed, valid ? places : 0);
        return result.ec == std::errc{} ? std::string(buffer, result.ptr) : std::string();
    }
};

bool number_draft(const NumberRange& range, std::string_view text, double& value, bool& complete) {
    complete = false;
    if (!range.valid || text.size() > 32) return false;
    const bool negative = text.starts_with('-');
    if (negative && range.low >= 0) return false;
    bool point = false, digit = false;
    int fraction = 0;
    for (std::size_t i = negative ? 1u : 0u; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '.' && !point && range.places > 0) { point = true; continue; }
        if (c < '0' || c > '9') return false;
        digit = true;
        if (point && ++fraction > range.places) return false;
    }
    if (!digit) return true;
    std::string number(text);
    const std::size_t start = negative ? 1u : 0u;
    while (number.size() > start + 1 && number[start] == '0' && number[start + 1] >= '0' && number[start + 1] <= '9') number.erase(start, 1);
    if (number[start] == '.') number.insert(start, 1, '0');
    if (number.back() == '.') number.push_back('0');
    if (!parse_number(number, value)) return false;
    complete = range.contains(value);
    if (complete) return true;
    if ((!negative && value > range.high) || (negative && value < range.low)) return false;
    // A prefix toward zero can grow into the range; a fractional prefix has only its remaining decimal places.
    if (!point) return true;
    double remaining = 1;
    for (int i = 0; i < fraction; ++i) remaining /= 10;
    remaining -= 1 / range.scale;
    return negative ? value - remaining <= range.high : value + remaining >= range.low;
}

Element* number_child(Element& e, std::string_view name) {
    for (const ElementPtr& c : e.children()) if (c->has_class(name)) return c.get();
    return nullptr;
}
void number_field_docs(std::string& out) {
    out = "# UI controls\n\n| Type | Focusable | Intrinsic leaf | Default picking |\n|---|---|---|---|\n";
    for (const ElementTypeInfo& type : element_types()) out += "| " + std::string(type.type) + " | " + (type.focusable ? "yes" : "no") + " | " + (type.leaf ? "yes" : "no") + " | " + (type.default_picking ? "position" : "ignore") + " |\n";
    out += R"(
## Pointer rules

- **Default picking:** Every control defaults to `position` (`Element::picking() == true`, C# `Picking.Position`) except `Label` and `InputGlyph`, which default to `ignore` (`Picking.Ignore`) so pointer events pass through decorative text and glyphs to an enclosing row or button.
- **Handler auto-picking and explicit choice:** Registering a bubble-phase pointer handler (`OnClick`, `OnPointerEnter`, `OnPointerLeave`, `OnPointerDown`, `OnPointerUp`, `OnPointerMove`, `OnWheel`, `Button.Clicked`, `ui_element_listen` pointer kinds, C++ `Element::set_pointer_listened`) turns picking on unless picking was set explicitly (`picking` attribute, `Element::set_picking`, C# `Element.Picking`). A pointer handler on an element with picking explicitly set to `ignore` emits one warning per element.
- **Hover state vs enter/leave events:** `:hover` (`Pseudo::Hover`, C# `Element.IsHovered`) applies to the hit element and every ancestor up to the root, updating only the net difference when the hit moves. `Element::on_hover` and C# `OnPointerEnter` / `OnPointerLeave` (`JAGE_UI_ENTER`, `JAGE_UI_LEAVE`) fire on the single hit element only (leaving the previous hit element and entering the new hit element) and do not trickle down or bubble. Moving from a container onto a pickable child leaves the container and enters only the child while both keep `:hover`.
- **Click and pointer propagation:** Pointer down, up, move, wheel and cancel trickle down from root to target and bubble from target to root. A left press selects the hit element or nearest clickable or focusable ancestor (`on_click`, `Button`, `Toggle`, list item, dropdown item, or focusable control) and clicks it on release inside that target; clicking a default `Label` without its own pointer handler therefore clicks its parent row or button.
)";
    out += R"(
## NumberField

`<NumberField name="width" value="100" low="1" high="1000" decimal-places="1" unit="mm"/>`

| Attribute | Default | Contract |
|---|---|---|
| value | 0 | Numeric value, rounded to the decimal grid and clamped on update |
| low / high | 0 / 100 | Inclusive bounds within -1000000000 to 1000000000 |
| decimal-places | 0 | Integer from 0 through 6; zero removes the decimal key |
| unit | empty | Text beside the number and in the pad readout |
| bind | empty | Two-way numeric data path |

C++: `make_element("NumberField")`, `set_attribute`, `set_value`, `value`, `text`, `on_change`, `on_confirm`.
C#: `Jage.UI.NumberField`, `LowValue`, `HighValue`, `DecimalPlaces`, `Unit`, `Value`, `Text`, `SetValueWithoutNotify`, `OnValueChanged`, `OnConfirmed`, `OffConfirmed`.
The ABI delivers `JAGE_UI_CHANGE` and `JAGE_UI_CONFIRM` with `JageUiEvent.value`.
The document observer receives `change`, `confirm`, `open` and `cancel`. A confirm is explicit; cancellation restores the opening value and sends a change when that value differs.

Focus or a click opens a root overlay of buttons. Digits, decimal point, backspace, confirm and cancel use the text field's caret editing path. A negative range adds a sign key. Typed text enters digits, a point or comma and `-` (the sign); the digit, keypad, point and minus keys count only in a frame without text, as on Android. Backspace, Delete, Enter and Escape use the existing document input contract. No system keyboard is requested.
A prefix toward zero can be incomplete while entering a minimum such as 10; only an in-range draft updates the numeric value or enables confirm. Overflow, extra decimal places, exponent notation and non-numeric text are refused. Cancel, Tab, focus loss, pointer cancellation and subtree release restore the opening value. Invalid bounds or precision prevent opening.

The default skin uses `--jage-ui-touch-height`, `--jage-ui-space`, `--jage-ui-bg`, `--jage-ui-panel`, `--jage-ui-text`, `--jage-ui-border`, `--jage-ui-radius` and the button state tokens. Classes: `jage-number-pad`, `jage-number-pad__row`, `jage-number-pad__key`, `jage-number-pad__value`, and `jage-number-pad--compact` while the panel is lower than the pad, which then takes the panel's height with its rows sharing it. The pad opens with the value selected (`jage-number-field--selected`, `jage-number-pad__value--selected`): the first digit or point replaces it, Backspace edits it. A refused input marks the readout `jage-number-pad__value--refused` (`--jage-ui-error`) for 0.6 s and sends `refuse`.
`jage ui types`, `jage ui layout` and their CLI MCP twin inspect the control; the layout dump includes its numeric settings and draft.
)";
}
JAGE_DOCS_SECTION("ui.md", &number_field_docs);
}  // namespace

void Document::number_open(Element& e) {
    if (number_field_ == &e || !NumberRange(e).valid) return;
    for (const Element* p = &e; p != nullptr; p = p->parent()) if (!p->enabled() || p->style().display == Display::None || p->style().visibility == Visibility::Hidden) return;
    if (number_field_ != nullptr) {
        const std::uint64_t id = e.id(), revision = tree_revision_;
        (void)number_finish(false, false);
        if (!still_in_tree(&e, id, revision)) return;
    }
    update_number_field(e);
    number_field_ = &e;
    number_original_ = e.value();
    number_pad_height_ = 0;
    number_replace_ = !e.text().empty();
    number_refused_until_ = -1;
    e.set_caret(e.text().size());
    Element& pad = root_->add(make_element("VisualElement"));
    number_popup_ = &pad;
    pad.add_class("jage-number-pad");
    pad.set_attribute("data-owner", std::to_string(e.id()));
    pad.add(make_element("Label")).add_class("jage-number-pad__value");
    const auto key = [](Element& row, std::string_view action, std::string_view label) {
        Element& button = row.add(make_element("Button"));
        button.add_class("jage-number-pad__key");
        button.set_attribute("data-key", action);
        button.set_text(label);
        button.set_focusable(false);
    };
    for (int r = 0; r < 3; ++r) {
        Element& row = pad.add(make_element("VisualElement"));
        row.add_class("jage-number-pad__row");
        for (int c = 1; c <= 3; ++c) { const std::string digit = std::to_string(r * 3 + c); key(row, digit, digit); }
    }
    Element& row = pad.add(make_element("VisualElement"));
    row.add_class("jage-number-pad__row");
    key(row, "0", "0");
    if (NumberRange(e).places > 0) key(row, ".", ".");
    key(row, "backspace", "Backspace");
    Element& actions = pad.add(make_element("VisualElement"));
    actions.add_class("jage-number-pad__row");
    if (NumberRange(e).low < 0) key(actions, "sign", "+/-");
    key(actions, "cancel", "Cancel");
    key(actions, "confirm", "Confirm");
    update_number_field(e);
    if (on_event) on_event(e, "open");
}

bool Document::number_finish(bool confirm, bool play_sound) {
    SoundBatch sound_batch(*this);
    number_moved_ = false;
    if (number_field_ == nullptr) return false;
    Element& field = *number_field_;
    const NumberRange range(field);
    double value = 0;
    bool complete = false;
    if (confirm && (!number_draft(range, field.text(), value, complete) || !complete)) return false;
    Element* popup = number_popup_;
    number_field_ = number_popup_ = nullptr;
    if (popup != nullptr) { forget(popup); (void)root_->remove(popup); }
    const std::uint64_t id = field.id(), revision = tree_revision_;
    const double before = field.value();
    field.set_value(confirm ? value : number_original_);
    update_number_field(field);
    field.set_caret(field.text().size());
    if (play_sound) (void)trigger_sound(field, confirm ? UiSoundEvent::Confirm : UiSoundEvent::Cancel);
    if (before != field.value()) change(field);
    if (still_in_tree(&field, id, revision)) {
        if (confirm) {
            if (field.on_confirm) field.on_confirm(field);
            if (on_event && still_in_tree(&field, id, revision)) on_event(field, "confirm");
        } else if (on_event) on_event(field, "cancel");
    }
    number_moved_ = revision != tree_revision_;
    return true;
}

bool Document::number_edit(Element& field, std::string_view text, std::size_t caret) {
    const NumberRange range(field);
    const std::uint64_t id = field.id(), revision = tree_revision_;
    double value = 0;
    bool complete = false;
    if (!number_draft(range, text, value, complete)) {
        number_refused_until_ = clock_ + static_cast<double>(kRefusedSeconds);
        if (on_event) on_event(field, "refuse");
        if (still_in_tree(&field, id, revision)) update_number_field(field);
        return false;
    }
    const bool changed = complete && value != field.value();
    field.set_text(text);
    field.set_caret(caret);
    if (complete) field.set_value(value);
    if (field.on_text_changed) field.on_text_changed(field);
    if (!still_in_tree(&field, id, revision)) return true;
    if (changed) change(field);
    if (still_in_tree(&field, id, revision)) update_number_field(field);
    return true;
}

void Document::number_key(std::string_view key) {
    if (number_field_ == nullptr || !number_field_->enabled()) return;
    if (key == "confirm" || key == "cancel") { (void)number_finish(key == "confirm", true); return; }
    if (key == "backspace") { key_down(KeyEvent{Key::Backspace}); return; }
    text_input(key == "sign" ? "-" : key);
}

void Document::update_number_field(Element& e) {
    const NumberRange range(e);
    if (number_field_ != &e) {
        e.remove_class("jage-number-field--selected");
        if (!range.valid) return;
        const double value = std::isfinite(e.value()) ? std::clamp(std::round(e.value() * range.scale) / range.scale, range.low, range.high) : range.low;
        e.set_value(value);
        e.set_text(range.format(value));
        return;
    }
    e.toggle_class("jage-number-field--selected", number_replace_);
    if (number_popup_ == nullptr) return;
    if (Element* readout = number_child(*number_popup_, "jage-number-pad__value")) {
        readout->set_text(e.display_text());
        readout->toggle_class("jage-number-pad__value--selected", number_replace_);
        readout->toggle_class("jage-number-pad__value--refused", clock_ < number_refused_until_);
    }
    double value = 0;
    bool complete = false;
    (void)number_draft(range, e.text(), value, complete);
    number_popup_->visit([&](Element& child) { if (child.attribute("data-key") == "confirm") child.set_enabled(complete && e.enabled()); });
    const Rect field = e.box().world, pad = number_popup_->box().world, safe = safe_rect();
    const float right = safe.x + safe.width, bottom = safe.y + safe.height;
    // a safe area lower than the pad's own height gets the pad at its height, the rows sharing it (the compact class)
    const bool was_compact = number_popup_->has_class("jage-number-pad--compact");
    if (!was_compact && pad.height > 0) number_pad_height_ = pad.height;
    const bool compact = number_pad_height_ > safe.height;
    number_popup_->toggle_class("jage-number-pad--compact", compact);
    if (compact) number_popup_->set_inline_property("height", core::json::shortest_number(safe.height));
    else number_popup_->remove_inline_property("height");
    const float pad_height = compact ? safe.height : pad.height;
    const float below = field.y + field.height;
    // below the field, else above it, else beside it (a phone held sideways), else kept inside the safe area over it
    const bool vertical = below + pad_height <= bottom || field.y - pad_height >= safe.y;
    const bool beside = !vertical && field.x + field.width + pad.width <= right;
    const float x = std::clamp(beside ? field.x + field.width : field.x, safe.x, std::max(safe.x, right - pad.width));
    const float y = std::clamp(beside ? field.y + field.height / 2 - pad_height / 2 : below + pad_height <= bottom ? below : field.y - pad_height, safe.y, std::max(safe.y, bottom - pad_height));
    number_popup_->set_inline_property("left", core::json::shortest_number(x));
    number_popup_->set_inline_property("top", core::json::shortest_number(y));
    number_popup_->set_inline_property("max-width", core::json::shortest_number(safe.width));
}


bool Document::number_submit_text(Element& field, std::string_view text) {
    const NumberRange range(field);
    double value = 0;
    bool complete = false;
    const std::uint64_t id = field.id(), revision = tree_revision_;
    if (!number_draft(range, text, value, complete) || !complete) {
        number_refused_until_ = clock_ + static_cast<double>(kRefusedSeconds);
        if (on_event) on_event(field, "refuse");
        if (still_in_tree(&field, id, revision)) {
            if (number_field_ == &field) (void)number_finish(false);
            else update_number_field(field);
        }
        return false;
    }
    if (number_field_ == &field) {
        Element* popup = number_popup_;
        number_field_ = number_popup_ = nullptr;
        if (popup != nullptr) { forget(popup); (void)root_->remove(popup); }
    }
    (void)trigger_sound(field, UiSoundEvent::Confirm);
    const double before = field.value();
    const std::string before_text(field.text());
    field.set_value(value);
    update_number_field(field);
    field.set_caret(field.text().size());
    if (field.text() != before_text && field.on_text_changed) field.on_text_changed(field);
    if (!still_in_tree(&field, id, revision)) return true;
    if (before != field.value()) change(field);
    if (!still_in_tree(&field, id, revision)) return true;
    if (field.on_confirm) field.on_confirm(field);
    if (!still_in_tree(&field, id, revision)) return true;
    if (on_event) on_event(field, "confirm");
    return true;
}

}  // namespace jage::ui
