#include "annotate_overlay.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/time.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/text/language.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/text_layout.hpp"

namespace jage::player::annotate {
namespace {

std::string_view menu_table(std::string_view language) {
#include "annotation_tables.inc"
    return {};
}

text::LanguageTable read_table(std::string_view language) {
    text::LanguageTable table;
    core::json::Value data;
    core::json::ParseError at;
    std::string why;
    if (!core::json::parse(menu_table(language), data, at) || !table.from_json(data, why))
        core::emit(core::Severity::Error, "annotate", "invalid menu language table " + std::string(language));
    return table;
}

std::string word(std::string_view name, std::string_view argument = {}) {
    static const auto english = read_table("en");
    static const auto german = read_table("de");
    const auto& manager = scripting::bindings::current_localization();
    const auto language = manager.current_language();
    const auto base = text::language_base(language);
    const auto key = "annotate." + std::string(name);
    const auto lookup = [&](std::string_view code) -> const text::TermEntry* {
        for (const auto& source : manager.sources()) {
            const auto* table = source->table(code);
            const auto* entry = table ? table->find(key) : nullptr;
            if (entry && !entry->value.empty()) return entry;
        }
        if (code == "de") return german.find(key);
        if (code == "en") return english.find(key);
        return nullptr;
    };
    const auto* entry = lookup(language);
    if (!entry && base != language) entry = lookup(base);
    if (!entry) entry = lookup("en");
    std::string value = entry ? entry->value : key;
    if (const auto at = value.find("{}"); at != std::string::npos) value.replace(at, 2, argument);
    return value;
}

constexpr std::string_view kOverlayMarkup = R"xml(
<VisualElement name="annotate-root" class="ann-root" picking="ignore">
  <VisualElement name="annotate-bar" class="ann-bar">
    <Button name="tool-pin" text="Pin" tooltip="Pin (1)" class="ann-btn ann-tool" />
    <Button name="tool-arrow" text="Arrow" tooltip="Arrow (2)" class="ann-btn ann-tool" />
    <Button name="tool-rect" text="Rectangle" tooltip="Rectangle (3)" class="ann-btn ann-tool" />
    <Button name="tool-freehand" text="Freehand" tooltip="Freehand (4)" class="ann-btn ann-tool" />
    <Button name="act-undo" text="Undo" tooltip="Takes the last step back" class="ann-btn" />
    <Button name="act-redo" text="Redo" tooltip="Does the step again" class="ann-btn" />
    <Button name="col-red" text="" class="ann-swatch ann-red" />
    <Button name="col-yellow" text="" class="ann-swatch ann-yellow" />
    <Button name="col-blue" text="" class="ann-swatch ann-blue" />
    <Button name="col-green" text="" class="ann-swatch ann-green" />
    <Button name="cat-cycle" text="look" class="ann-btn" />
    <Label name="summary-label" text="Summary" class="ann-label" />
    <TextField name="summary-field" class="ann-summary" />
    <Toggle name="clip-toggle" text="Include recording clip" class="ann-toggle" />
    <VisualElement class="ann-actions" picking="ignore">
      <Button name="act-save" text="Save to Inbox" class="ann-btn ann-primary" />
      <Button name="act-share" text="Share with Agent" class="ann-btn ann-primary" />
      <Button name="act-discard" text="Discard" tooltip="Throws the marks away; Undo brings them back" class="ann-btn" />
      <Button name="act-cancel" text="Close" tooltip="Leaves the marks as a draft for the next time" class="ann-btn" />
    </VisualElement>
  </VisualElement>
  <VisualElement name="annotate-pin-bar" class="ann-pin-bar">
    <Label name="pin-badge" text="" class="ann-badge" />
    <TextField name="pin-note-field" class="ann-note" />
    <Label name="ann-failure" text="" class="ann-failure" />
    <Label name="ann-notice" text="" class="ann-notice" />
  </VisualElement>
  <Label name="ann-told" text="" class="ann-told" picking="ignore" />
</VisualElement>
)xml";

constexpr std::string_view kOverlayStyle = R"uss(
.ann-root { width: 100%; height: 100%; flex-direction: column; justify-content: flex-start; background-color: rgba(0,0,0,0); }
.ann-bar { flex-direction: row; flex-wrap: wrap; row-gap: 2px; align-items: center; padding: 6px 8px; background-color: rgba(20,23,26,0.92); border-bottom-width: 1px; border-color: #3a4048; }
.ann-pin-bar { flex-direction: row; align-items: center; padding: 4px 8px; background-color: rgba(20,23,26,0.82); }
.ann-actions { flex-direction: row; flex-wrap: wrap; align-items: center; margin-left: auto; max-width: 100%; flex-shrink: 0; }
.ann-btn, .ann-label, .ann-toggle, .ann-swatch { flex-shrink: 0; white-space: nowrap; }
.ann-btn { margin-right: 4px; padding: 3px 6px; background-color: #2f353d; color: #f2f3f5; border-radius: 3px; transition: none; }
.ann-btn:hover { background-color: #3c444e; }
.ann-tool { padding-left: 24px; padding-right: 8px; }
.ann-active, .ann-active:hover, .ann-active:active { background-color: #2f74e0; color: #ffffff; }
.ann-primary, .ann-primary:hover { background-color: #2e7d47; }
.ann-swatch { width: 18px; height: 18px; margin-right: 4px; border-radius: 9px; border-width: 1px; border-color: #f2f3f5; }
.ann-red { background-color: #ff4d4d; }
.ann-yellow { background-color: #ffd24d; }
.ann-blue { background-color: #4d9fff; }
.ann-green { background-color: #5fbf72; }
.ann-summary { flex-basis: 96px; min-width: 96px; max-width: 220px; flex-grow: 1; margin-right: 6px; }
.ann-note { width: 420px; margin-left: 8px; }
.ann-toggle { margin-right: 6px; color: #f2f3f5; }
.ann-badge, .ann-label { color: #d6dde6; }
.ann-label { margin-left: 6px; }
.ann-failure { color: #ff8a8a; margin-left: 12px; }
.ann-notice { color: #c8d2e0; margin-left: 12px; }
.ann-told { position: absolute; left: 12px; top: 12px; padding: 6px 12px; background-color: rgba(20,23,26,0.92); color: #f2f3f5; border-radius: 3px; border-width: 1px; border-color: #5fbf72; }
)uss";

constexpr std::int64_t kToldNs = 5'000'000'000;

struct ToolButton { std::string_view id; Tool tool; };
constexpr ToolButton kToolButtons[] = {{"tool-pin", Tool::Pin}, {"tool-arrow", Tool::Arrow}, {"tool-rect", Tool::Rect}, {"tool-freehand", Tool::Freehand}};

// The tool's picture in 14 points at the left of its button.
void paint_tool(ui::DrawList& out, Tool tool, float x, float y, const ui::Color& c) {
    constexpr float w = 1.5f;
    if (tool == Tool::Pin) {
        const float side[4] = {w, w, w, w}, round[4] = {4, 4, 4, 4};
        out.border(ui::Rect{x + 3, y + 1, 8, 8}, c, side, round);
        out.line(x + 7, y + 9, x + 7, y + 13, w, c);
    } else if (tool == Tool::Arrow) {
        out.line(x + 2, y + 12, x + 12, y + 2, w, c);
        out.line(x + 6, y + 2, x + 12, y + 2, w, c);
        out.line(x + 12, y + 2, x + 12, y + 8, w, c);
    } else if (tool == Tool::Rect) {
        const float side[4] = {w, w, w, w};
        out.border(ui::Rect{x + 1, y + 3, 12, 8}, c, side);
    } else {
        const float line[] = {x + 1, y + 11, x + 3, y + 5, x + 6, y + 4, x + 7, y + 9, x + 10, y + 9, x + 13, y + 3};
        out.polyline(line, w, c);
    }
}

constexpr std::string_view kCatList[] = {"look", "ui", "physics", "audio", "performance", "gameplay"};

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

bool parse_single_key(std::string_view token, platform::Key& out) {
    const std::string k = lower_ascii(token);
    if (k == "f1") { out = platform::Key::F1; return true; }
    if (k == "f2") { out = platform::Key::F2; return true; }
    if (k == "f3") { out = platform::Key::F3; return true; }
    if (k == "f4") { out = platform::Key::F4; return true; }
    if (k == "f5") { out = platform::Key::F5; return true; }
    if (k == "f6") { out = platform::Key::F6; return true; }
    if (k == "f7") { out = platform::Key::F7; return true; }
    if (k == "f8") { out = platform::Key::F8; return true; }
    if (k == "f9") { out = platform::Key::F9; return true; }
    if (k == "f10") { out = platform::Key::F10; return true; }
    if (k == "f11") { out = platform::Key::F11; return true; }
    if (k == "f12") { out = platform::Key::F12; return true; }
    if (k.size() == 1 && k[0] >= 'a' && k[0] <= 'z') {
        out = static_cast<platform::Key>(static_cast<std::uint16_t>(platform::Key::A) + static_cast<std::uint16_t>(k[0] - 'a'));
        return true;
    }
    if (k.size() == 1 && k[0] >= '0' && k[0] <= '9') {
        out = static_cast<platform::Key>(static_cast<std::uint16_t>(platform::Key::D0) + static_cast<std::uint16_t>(k[0] - '0'));
        return true;
    }
    return false;
}

ui::Key map_ui_key(platform::Key k) noexcept {
    if (k == platform::Key::Tab) return ui::Key::Tab;
    if (k == platform::Key::Enter) return ui::Key::Enter;
    if (k == platform::Key::Escape) return ui::Key::Escape;
    if (k == platform::Key::Space) return ui::Key::Space;
    if (k == platform::Key::Backspace) return ui::Key::Backspace;
    if (k == platform::Key::Delete) return ui::Key::Delete;
    if (k == platform::Key::Left) return ui::Key::Left;
    if (k == platform::Key::Right) return ui::Key::Right;
    if (k == platform::Key::Up) return ui::Key::Up;
    if (k == platform::Key::Down) return ui::Key::Down;
    if (k == platform::Key::Home) return ui::Key::Home;
    if (k == platform::Key::End) return ui::Key::End;
    if (k == platform::Key::A) return ui::Key::A;
    if (k == platform::Key::C) return ui::Key::C;
    if (k == platform::Key::V) return ui::Key::V;
    if (k == platform::Key::X) return ui::Key::X;
    if (k == platform::Key::Z) return ui::Key::Z;
    if (k == platform::Key::Y) return ui::Key::Y;
    return ui::Key::None;
}

std::string encode_utf8_cp(std::uint32_t cp) {
    std::string s;
    if (cp == 0 || cp > 0x10FFFFu) return s;
    if (cp < 0x80u) {
        s.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        s.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        s.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        s.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        s.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        s.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        s.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        s.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        s.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        s.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    return s;
}

}  // namespace

bool parse_hotkey(std::string_view text, HotkeySpec& out, std::string& error) {
    out = {};
    if (text.empty()) return true;
    const std::string low = lower_ascii(text);
    if (low == "none" || low == "off") {
        out.disabled = true;
        return true;
    }
    std::size_t pos = 0;
    bool got_key = false;
    while (pos <= text.size()) {
        const std::size_t plus = text.find('+', pos);
        const std::string_view tok = text.substr(pos, plus == std::string_view::npos ? std::string_view::npos : plus - pos);
        const std::string ltok = lower_ascii(tok);
        if (ltok == "ctrl" || ltok == "control") out.mods.control = true;
        else if (ltok == "shift") out.mods.shift = true;
        else if (ltok == "alt" || ltok == "option") out.mods.alt = true;
        else if (ltok == "cmd" || ltok == "super" || ltok == "meta") out.mods.super = true;
        else if (!got_key && parse_single_key(tok, out.key)) got_key = true;
        else {
            error = "--annotate-hotkey takes none or a shortcut such as F9 or Ctrl+Shift+F9, not " + std::string(text);
            return false;
        }
        if (plus == std::string_view::npos) break;
        pos = plus + 1;
    }
    if (!got_key) {
        error = "--annotate-hotkey requires a key in " + std::string(text);
        return false;
    }
    return true;
}

bool hotkey_matches(const HotkeySpec& spec, const platform::Event& e) noexcept {
    if (spec.disabled || e.type != platform::EventType::KeyDown || e.repeat) return false;
    return platform::shortcut_key(e) == spec.key && e.mods.shift == spec.mods.shift && e.mods.control == spec.mods.control &&
           e.mods.alt == spec.mods.alt && e.mods.super == spec.mods.super;
}

Overlay::Overlay() = default;
Overlay::~Overlay() { release_device(); }

void Overlay::begin(bool recording_active, OverlayCallbacks callbacks) {
    open_ = true;
    recording_active_ = recording_active;
    include_clip_ = false;
    contact_.reset();
    mouse_held_ = false;
    over_bar_ = placed_ = false;
    clicked_ = {};
    failure_.clear();
    notice_.clear();
    told_until_ns_ = 0;
    pending_action_ = OverlayAction::None;
    callbacks_ = std::move(callbacks);
    ensure_ui();
    for (const ToolButton& t : kToolButtons) {
        if (ui::Element* b = doc_->find(t.id)) {
            const std::string title = word(t.id);
            b->set_text(title);
            b->set_attribute("tooltip", title + " (" + std::to_string(static_cast<unsigned>(t.tool) + 1) + ")");
        }
    }
    for (const char* id : {"act-undo", "act-redo", "act-save", "act-share", "act-discard", "act-cancel", "summary-label", "clip-toggle"})
        if (ui::Element* e = doc_->find(id)) e->set_text(word(id));
    for (const char* id : {"act-undo", "act-redo", "act-discard", "act-cancel"})
        if (ui::Element* e = doc_->find(id)) e->set_attribute("tooltip", word(std::string("tip.") + id));
    if (desk_.draft.lost_clip) notice_ = word("lost");
    doc_->focus(nullptr);
    sync_ui_state();
}

void Overlay::open_overlay(Draft fresh, bool recording_active, OverlayCallbacks callbacks) {
    fresh.marks.tool = desk_.draft.marks.tool;
    fresh.marks.color = desk_.draft.marks.color;
    fresh.marks.set_picture(fresh.info.image.width, fresh.info.image.height);
    desk_.draft = std::move(fresh);
    view_width_ = desk_.draft.info.image.width;
    view_height_ = desk_.draft.info.image.height;
    dpi_scale_ = desk_.draft.info.image.dpi_scale > 0.0f ? desk_.draft.info.image.dpi_scale : 1.0f;
    begin(recording_active, std::move(callbacks));
}

void Overlay::reopen(bool recording_active, OverlayCallbacks callbacks) { begin(recording_active, std::move(callbacks)); }

void Overlay::close_overlay() {
    open_ = false;
    if (!has_draft()) {
        desk_.draft.clip.reset();
        if (desk_.discarded) desk_.discarded->clip.reset();
    }
    if (doc_) doc_->pointer_cancel();
    (void)desk_.draft.marks.cancel_drag();
    pending_action_ = OverlayAction::None;
    sync_ui_state();
}

void Overlay::drop_draft() {
    Draft none;
    none.marks.tool = desk_.draft.marks.tool;
    none.marks.color = desk_.draft.marks.color;
    desk_ = {};
    desk_.draft = std::move(none);
}

DraftDesk Overlay::take_desk() {
    (void)desk_.draft.marks.cancel_drag();
    DraftDesk out = std::move(desk_);
    out.begun();
    desk_ = {};
    desk_.draft.marks.tool = out.draft.marks.tool;
    desk_.draft.marks.color = out.draft.marks.color;
    return out;
}

bool Overlay::discard() {
    if (!desk_.discard()) return false;
    sync_ui_state();
    return true;
}

void Overlay::restore(Draft draft) {
    draft.marks.tool = desk_.draft.marks.tool;
    draft.marks.color = desk_.draft.marks.color;
    desk_.draft = std::move(draft);
    desk_.changed();
    notice_ = word(desk_.draft.lost_clip ? "lost" : "draft");
    sync_ui_state();
}

void Overlay::show_failure(std::string_view error) {
    failure_ = word("failed", error);
    sync_ui_state();
}

void Overlay::show_saved(std::string text, bool shared) {
    text = word(shared ? "shared" : "saved", text);
    told_ = std::move(text);
    told_until_ns_ = platform::monotonic_ns() + kToldNs;
    ensure_ui();
    sync_ui_state();
}

bool Overlay::telling() const noexcept { return !open_ && told_until_ns_ != 0 && platform::monotonic_ns() < told_until_ns_; }

platform::CursorShape Overlay::cursor_shape() const noexcept {
    if (!open_ || doc_ == nullptr) return platform::CursorShape::Arrow;
    return over_bar_ ? doc_->cursor_shape() : tool_cursor(desk_.draft.marks.tool);
}

ui::Rect Overlay::shown_picture() const {
    const ui::Rect view{0, 0, static_cast<float>(ui::layout_extent(view_width_, dpi_scale_)), static_cast<float>(ui::layout_extent(view_height_, dpi_scale_))};
    return fit_picture(view, desk_.draft.info.image.width, desk_.draft.info.image.height);
}

Marks::Pick Overlay::picker() const {
    return [this](float u, float v, std::optional<Pick3D>& p3d, std::optional<PickUI>& pui) {
        if (callbacks_.pick_at) callbacks_.pick_at(u * static_cast<float>(desk_.draft.info.image.width), v * static_cast<float>(desk_.draft.info.image.height), p3d, pui);
    };
}

void Overlay::ensure_ui() {
    if (doc_) return;
    doc_ = std::make_unique<ui::Document>();
    (void)doc_->load_markup(kOverlayMarkup, "jage-annotate-overlay");
    (void)doc_->add_stylesheet(kOverlayStyle, "jage-annotate-overlay.uss");
    fonts_ = std::make_shared<ui::FontSet>();
    std::string font_error;
    if (ui::load_default_fonts(*fonts_, font_error)) ui::add_noto_sc_latin_scripts(*fonts_);
    else if (ui::add_system_font(*fonts_)) doc_->root().set_inline_property("font-family", "system");
    else core::emit(core::Severity::Warning, "annotate", font_error);
    painter_ = std::make_unique<ui::Painter>(fonts_);
    doc_->set_measure(painter_->measure());
    doc_->set_caret_locator(painter_->caret_locator());
    for (const ToolButton& t : kToolButtons)
        if (ui::Element* b = doc_->find(t.id))
            b->on_paint = [tool = t.tool](ui::Element& e, ui::DrawList& out, const ui::Rect& r) { paint_tool(out, tool, r.x - 19, r.y + r.height * 0.5f - 7, e.style().color); };
    // with every key: a draft is never behind what stands in its fields
    if (ui::Element* summary = doc_->find("summary-field")) summary->on_text_changed = [this](ui::Element& e) {
        if (desk_.draft.summary != e.text()) desk_.begun();
        desk_.draft.summary = std::string(text_within_limit(e.text()));
    };
    if (ui::Element* note = doc_->find("pin-note-field")) note->on_text_changed = [this](ui::Element& e) { (void)desk_.draft.marks.set_note(e.text()); };
    doc_->on_event = [this](ui::Element& el, std::string_view ev) {
        Draft& d = desk_.draft;
        if (ev == "click") {
            const std::string& n = el.name();
            for (const ToolButton& t : kToolButtons) if (n == t.id) d.marks.tool = t.tool;
            if (n == "act-undo") (void)desk_.undo();
            else if (n == "act-redo") (void)desk_.redo();
            else if (n == "col-red") d.marks.color = "#ff4d4d";
            else if (n == "col-yellow") d.marks.color = "#ffd24d";
            else if (n == "col-blue") d.marks.color = "#4d9fff";
            else if (n == "col-green") d.marks.color = "#5fbf72";
            else if (n == "cat-cycle") {
                for (std::size_t i = 0; i < std::size(kCatList); ++i) {
                    if (d.category == kCatList[i]) {
                        d.category = std::string(kCatList[(i + 1) % std::size(kCatList)]);
                        break;
                    }
                }
            } else if (n == "act-save") trigger_save(false);
            else if (n == "act-share") trigger_save(true);
            else if (n == "act-discard") (void)desk_.discard();
            else if (n == "act-cancel") trigger_cancel();
            sync_ui_state();
        } else if (ev == "change") {
            if (el.name() == "clip-toggle") include_clip_ = el.checked() && recording_active_;
        }
    };
}

void Overlay::sync_ui_state() {
    if (!doc_) return;
    const Draft& d = desk_.draft;
    const auto show = [&](std::string_view id, bool on) { if (ui::Element* e = doc_->find(id)) e->set_inline_property("display", on ? "flex" : "none"); };
    const auto text = [&](std::string_view id, const std::string& want) { if (ui::Element* e = doc_->find(id); e != nullptr && e->text() != want) e->set_text(want); };
    show("annotate-bar", open_);
    show("annotate-pin-bar", open_);
    show("ann-told", !open_);
    text("ann-told", told_);
    for (const ToolButton& t : kToolButtons) if (ui::Element* e = doc_->find(t.id)) e->toggle_class("ann-active", d.marks.tool == t.tool);
    text("cat-cycle", word("category." + d.category));
    text("summary-field", d.summary);
    show("clip-toggle", recording_active_);
    if (ui::Element* ct = doc_->find("clip-toggle")) ct->set_checked(include_clip_);
    text("ann-failure", failure_);
    show("ann-failure", !failure_.empty());
    text("ann-notice", notice_);
    show("ann-notice", !notice_.empty() && failure_.empty());
    const Pin* p = d.marks.selected_pin();
    std::string badge = word("hint." + std::string(tool_name(d.marks.tool)));
    if (p != nullptr) {
        badge = word("pin-note", std::to_string(p->number));
        if (p->pick_3d.has_value() && p->pick_3d->hit) {
            badge += " | " + word("pick-3d", !p->pick_3d->entity_name.empty() ? p->pick_3d->entity_name : p->pick_3d->source);
            if (!p->pick_3d->asset_path.empty()) badge += " (" + p->pick_3d->asset_path + ")";
        }
        if (p->pick_ui.has_value() && p->pick_ui->hit) badge += " | " + word("pick-ui", p->pick_ui->selector);
    }
    const std::string* selected = d.marks.selected_note();
    if (selected && !p) badge = word("stroke-note", std::to_string(d.marks.selected().index + 1));
    text("pin-badge", badge);
    show("pin-note-field", selected != nullptr);
    text("pin-note-field", selected ? *selected : std::string());
}

void Overlay::set_category(std::string_view category) {
    if (!valid_category(category)) return;
    desk_.draft.category = std::string(category);
    sync_ui_state();
}

void Overlay::set_summary(std::string_view summary) {
    desk_.draft.summary = std::string(text_within_limit(summary));
    sync_ui_state();
}

void Overlay::trigger_save(bool share) {
    failure_.clear();
    pending_action_ = share ? OverlayAction::Share : OverlayAction::Save;
}

void Overlay::trigger_cancel() {
    pending_action_ = OverlayAction::Cancel;
}

void Overlay::handle_event(const platform::Event& input) {
    if (!open_) return;
    ensure_ui();
    using Type = platform::EventType;
    platform::Event e = input;
    if (e.type == Type::WindowBlur || e.type == Type::TouchCancelled) {
        if (e.type == Type::TouchCancelled && (contact_ != e.touch || contact_kind_ != e.pointer_kind)) return;
        contact_.reset();
        mouse_held_ = placed_ = false;
        clicked_ = {};
        (void)desk_.draft.marks.cancel_drag();
        doc_->pointer_cancel();
        return;
    }
    if (e.type == Type::TouchBegan || e.type == Type::TouchMoved || e.type == Type::TouchEnded) {
        if (e.indirect || mouse_held_) return;
        if (e.type == Type::TouchBegan) {
            if (contact_) return;
            contact_ = e.touch;
            contact_kind_ = e.pointer_kind;
        } else if (contact_ != e.touch || contact_kind_ != e.pointer_kind) return;
        if (e.type == Type::TouchEnded) contact_.reset();
        e.type = e.type == Type::TouchBegan ? Type::MouseDown : e.type == Type::TouchMoved ? Type::MouseMove : Type::MouseUp;
        e.button = platform::MouseButton::Left;
    } else if (e.type == Type::MouseDown || e.type == Type::MouseUp || e.type == Type::MouseMove) {
        if (contact_) return;
        if (e.type != Type::MouseMove && e.button == platform::MouseButton::Left) mouse_held_ = e.type == Type::MouseDown;
    }
    Marks& marks = desk_.draft.marks;
    const float lw = static_cast<float>(ui::layout_extent(view_width_, dpi_scale_));
    const float lh = static_cast<float>(ui::layout_extent(view_height_, dpi_scale_));
    doc_->set_pixel_grid(dpi_scale_);
    doc_->set_size(lw, lh);
    (void)doc_->update(0.0f);

    if (e.type == platform::EventType::KeyDown) {
        clicked_ = {};
        const bool accel = e.mods.control || e.mods.super;
        if (e.key == platform::Key::Escape) {
            if (!marks.cancel_drag()) trigger_cancel();
            return;
        }
        if (accel && e.key == platform::Key::Enter) {
            trigger_save(e.mods.shift);
            return;
        }
        if (!accel && !e.mods.alt && !typing()) {
            if ((e.key == platform::Key::Enter || e.key == platform::Key::KpEnter) && marks.selected_note()) {
                if (ui::Element* note = doc_->find("pin-note-field")) doc_->focus(note);
                return;
            }
            if (const std::optional<Tool> tool = tool_of_key(e.key)) {
                marks.tool = *tool;
                sync_ui_state();
                return;
            }
            if (e.key == platform::Key::Backspace || e.key == platform::Key::Delete) {
                (void)marks.erase_selected();
                sync_ui_state();
                return;
            }
        }
        if (e.mods.alt && platform::shortcut_key(e) == platform::Key::R && recording_active_) {
            include_clip_ = !include_clip_;
            sync_ui_state();
            return;
        }
        ui::KeyEvent ke;
        ke.key = map_ui_key(platform::shortcut_key(e));
        ke.shift = e.mods.shift;
        ke.ctrl = e.mods.control;
        ke.alt = e.mods.alt;
        ke.super = e.mods.super;
        ke.repeat = e.repeat;
        // the field's own typing first, then the marks
        const bool taken = doc_->key_down(ke);
        if (accel && ke.key == ui::Key::Z && !taken) (void)(e.mods.shift ? desk_.redo() : desk_.undo());
        if (typing() && (e.key == platform::Key::Enter || e.key == platform::Key::KpEnter)) doc_->focus(nullptr);
        sync_ui_state();
        return;
    }
    if (e.type == platform::EventType::KeyUp) {
        ui::KeyEvent ke;
        ke.key = map_ui_key(platform::shortcut_key(e));
        ke.shift = e.mods.shift;
        ke.ctrl = e.mods.control;
        ke.alt = e.mods.alt;
        ke.super = e.mods.super;
        doc_->key_up(ke);
        return;
    }
    if (e.type == platform::EventType::Text) {
        const std::string utf8 = encode_utf8_cp(e.codepoint);
        if (!utf8.empty()) doc_->text_input(utf8);
        return;
    }
    auto make_ptr = [&](ui::PointerButton btn) {
        ui::PointerEvent pe;
        pe.x = e.x;
        pe.y = e.y;
        pe.button = btn;
        pe.shift = e.mods.shift;
        pe.ctrl = e.mods.control;
        pe.alt = e.mods.alt;
        return pe;
    };
    const ui::Rect r = shown_picture();
    const float u = (e.x - r.x) / std::max(1.0f, r.width), v = (e.y - r.y) / std::max(1.0f, r.height);
    if (e.type == platform::EventType::MouseDown && e.button == platform::MouseButton::Left) {
        const Mark previous = std::exchange(clicked_, Mark{});
        const ui::Element* hit = ui::pick(doc_->root(), e.x, e.y);
        if (hit != nullptr && hit != &doc_->root()) {
            doc_->pointer_down(make_ptr(ui::PointerButton::Left));
            return;
        }
        doc_->focus(nullptr);
        if (!r.contains(e.x, e.y)) return;
        const auto press = marks.press(u, v, r.width, r.height, picker());
        if (press == Marks::Pressed::Placed) desk_.begun();
        if (press == Marks::Pressed::Selected) clicked_ = marks.selected();
        placed_ = press == Marks::Pressed::Placed || (clicked_ && clicked_ == previous);
        sync_ui_state();
        return;
    }
    if (e.type == platform::EventType::MouseMove) {
        const ui::Element* hit = ui::pick(doc_->root(), e.x, e.y);
        over_bar_ = !marks.dragging() && hit != nullptr && hit != &doc_->root();
        doc_->pointer_move(make_ptr(ui::PointerButton::None));
        if (marks.drag(u, v, r.width, r.height)) { placed_ = false; clicked_ = {}; }
        return;
    }
    if (e.type == platform::EventType::MouseUp && e.button == platform::MouseButton::Left) {
        doc_->pointer_up(make_ptr(ui::PointerButton::Left));
        const std::size_t before = marks.count();
        (void)marks.release(u, v, r.width, r.height, picker());
        if (marks.count() != before) desk_.begun();
        sync_ui_state();
        if (std::exchange(placed_, false)) if (ui::Element* note = doc_->find("pin-note-field")) doc_->focus(note);
    }
}

OverlayAction Overlay::take_action(OverlaySaveRequest& out) {
    const OverlayAction act = pending_action_;
    pending_action_ = OverlayAction::None;
    if (act == OverlayAction::Save || act == OverlayAction::Share) {
        out.share = (act == OverlayAction::Share);
        out.include_clip = include_clip_;
    }
    return act;
}

bool Overlay::prepare(rhi::Device& device, rhi::Format target_format, std::uint32_t width, std::uint32_t height, float dpi_scale) {
    if (!open_ && !telling()) return false;
    ensure_ui();
    view_width_ = width;
    view_height_ = height;
    dpi_scale_ = dpi_scale > 0.0f ? dpi_scale : 1.0f;
    if (!canvas_ || canvas_device_ != &device || canvas_format_ != target_format) {
        canvas_ = std::make_unique<ui::CanvasRenderer>(device, target_format);
        canvas_device_ = &device;
        canvas_format_ = target_format;
        if (fonts_) canvas_->register_fonts(*fonts_);
        uploaded_.reset();
    }
    if (!canvas_->valid()) return false;
    const ImageInfo& image = desk_.draft.info.image;
    const std::shared_ptr<const std::vector<std::uint8_t>>& picture = desk_.draft.picture;
    if (open_ && picture != uploaded_ && picture != nullptr && image.width > 0 && image.height > 0) {
        canvas_->update_image(kFrameImageKey, image.width, image.height, *picture);
        uploaded_ = picture;
    }
    const std::uint32_t lw = ui::layout_extent(width, dpi_scale_);
    const std::uint32_t lh = ui::layout_extent(height, dpi_scale_);
    doc_->set_pixel_grid(dpi_scale_);
    doc_->set_size(static_cast<float>(lw), static_cast<float>(lh));
    (void)doc_->update(0.0f);
    fonts_->settle();
    backdrop_list_.clear();
    backdrop_list_.set_pixels_per_unit(dpi_scale_);
    if (open_) {
        const ui::Rect shown = shown_picture();
        if (picture != nullptr) backdrop_list_.image(shown, ui::TextureRef{kFrameImageKey, image.width, image.height}, ui::Color{1, 1, 1, 1});
        paint_marks(backdrop_list_, shown, desk_.draft.marks);
        const float edge[4] = {2, 2, 2, 2};
        backdrop_list_.border(ui::Rect{0, 0, static_cast<float>(lw), static_cast<float>(lh)}, ui::Color::rgba(0.30f, 0.62f, 1.0f), edge);
    }
    painter_->paint(*doc_, draw_list_);
    canvas_->sync_fonts();
    return true;
}

void Overlay::record_uploads(rhi::CommandList& cl) {
    if (canvas_ && canvas_->valid()) (void)canvas_->textures().record(cl, rhi::FrameUploads::Mode::Unbounded);
}

void Overlay::draw(rhi::CommandList& cl, std::uint32_t width, std::uint32_t height) {
    if (!canvas_ || !canvas_->valid()) return;
    const std::uint32_t lw = ui::layout_extent(width, dpi_scale_);
    const std::uint32_t lh = ui::layout_extent(height, dpi_scale_);
    canvas_->begin_frame();
    canvas_->render(backdrop_list_, cl, lw, lh, width, height);
    canvas_->render(draw_list_, cl, lw, lh, width, height);
}

void Overlay::release_device() {
    canvas_.reset();
    canvas_device_ = nullptr;
    canvas_format_ = rhi::Format::Unknown;
    uploaded_.reset();
}

}  // namespace jage::player::annotate
