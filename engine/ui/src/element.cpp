#include "jage/ui/element.hpp"

#include <memory>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <optional>
#include "jage/ui/document.hpp"

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ui/vocabulary.hpp"

namespace jage::ui {
namespace {
struct LifetimeWatch {
    const Element* element = nullptr;
    bool alive = true;
    LifetimeWatch* previous = nullptr;
};
constinit thread_local LifetimeWatch* g_lifetime_watch = nullptr;
struct LifetimeScope {
    explicit LifetimeScope(const Element& element) : watch{&element, true, g_lifetime_watch} { g_lifetime_watch = &watch; }
    ~LifetimeScope() { g_lifetime_watch = watch.previous; }
    [[nodiscard]] bool alive() const noexcept { return watch.alive; }
    LifetimeWatch watch;
};
constinit thread_local unsigned g_lifecycle_depth = 0;
struct LifecycleScope {
    LifecycleScope() { ++g_lifecycle_depth; }
    ~LifecycleScope() { --g_lifecycle_depth; }
};
constexpr ElementTypeInfo kTypes[] = {
    {"VisualElement", false, false, true, "A box that holds other elements."},
    {"Label", false, true, false, "A text."},
    {"Button", true, false, true, "A button with a text, a picture or both."},
    {"Image", false, true, true, "A picture."},
    {"TextField", true, true, true, "A field the player types text into."},
    {"NumberField", true, true, true, "A field for a number, with keys for the digits on the screen."},
    {"Toggle", true, false, true, "A check box with a text."},
    {"Slider", true, false, true, "A handle the player drags between two numbers."},
    {"ScrollView", false, false, true, "A view that scrolls what does not fit into it."},
    {"ListView", true, false, true, "Rows made from a list in the document's data, one of them selected."},
    {"Dropdown", true, false, true, "A button that opens a list to choose from."},
    {"ProgressBar", false, false, true, "A bar that fills up to a value."},
    {"Template", false, false, true, "A part of the page to use several times. It does not show itself; an Instance below it does."},
    {"Instance", false, false, true, "A copy of the Template it names."},
    {"Canvas", false, false, true, "An area that C# draws into."},
    {"InputGlyph", false, true, false, "The picture of a key or button of the device the player uses."},
    {"InputPrompt", false, false, true, "The picture of an action's key or button with a text beside it."},
    {"Credits", false, false, true, "The game's credits, made from its list of names."},
};
}  // namespace

std::uint64_t Element::next_id() noexcept { static std::atomic<std::uint64_t> counter{1}; return counter.fetch_add(1); }
Element::~Element() {
    for (LifetimeWatch* watch = g_lifetime_watch; watch != nullptr; watch = watch->previous) if (watch->element == this) watch->alive = false;
    if (document_ != nullptr) document_->release(this, true);
    if (destroy_hook != nullptr) destroy_hook(*this);
}

bool Element::has_class(std::string_view c) const noexcept { return std::find(classes_.begin(), classes_.end(), c) != classes_.end(); }
void Element::add_class(std::string_view c) { if (c.empty() || has_class(c)) return; classes_.emplace_back(c); if (type_ == "Toggle") mark_paint_dirty(); if (document_ != nullptr) document_->restyle_classes(*this, std::span<const std::string>(&classes_.back(), 1)); else mark_restyle(Restyle::Match); }
void Element::remove_class(std::string_view c) {
    const auto it = std::find(classes_.begin(), classes_.end(), c);
    if (it == classes_.end()) return;
    const std::string gone = std::move(*it);
    classes_.erase(it);
    if (type_ == "Toggle") mark_paint_dirty();
    if (document_ != nullptr) document_->restyle_classes(*this, std::span<const std::string>(&gone, 1)); else mark_restyle(Restyle::Match);
}
void Element::set_name(std::string_view n) {
    if (name_ == n) return;
    const std::string old = std::move(name_);
    name_ = std::string(n);
    if (document_ == nullptr) { mark_restyle(Restyle::Match); return; }
    if (!old.empty()) document_->restyle_name(*this, old);
    if (!name_.empty()) document_->restyle_name(*this, name_);
}
std::string Element::attribute(std::string_view key, std::string_view fallback) const { const auto it = attributes_.find(key); return it == attributes_.end() ? std::string(fallback) : it->second; }
std::string_view Element::attribute_view(std::string_view key) const noexcept { const auto it = attributes_.find(key); return it == attributes_.end() ? std::string_view() : std::string_view(it->second); }
void Element::set_attribute(std::string_view key, std::string_view value) {
    const auto prev = attributes_.find(key);
    const bool unchanged = prev != attributes_.end() && prev->second == value;
    if (prev != attributes_.end()) prev->second.assign(value);
    else attributes_.emplace(std::string(key), std::string(value));
    if (key == "name") set_name(value);
    else if (key == "class") {
        std::vector<std::string> old = std::move(classes_);
        classes_.clear();
        std::size_t i = 0;
        while (i < value.size()) { i = std::min(value.find_first_not_of(" \t\r\n", i), value.size()); const std::size_t j = value.find_first_of(" \t\r\n", i); const std::string_view c = value.substr(i, j == std::string_view::npos ? std::string_view::npos : j - i); if (!c.empty()) classes_.emplace_back(c); if (j == std::string_view::npos) break; i = j + 1; }
        if (document_ == nullptr) mark_restyle(Restyle::Match);
        else {
            std::vector<std::string> changed;
            for (const std::string& c : old) if (!has_class(c)) changed.push_back(c);
            for (const std::string& c : classes_) if (std::find(old.begin(), old.end(), c) == old.end()) changed.push_back(c);
            if (!changed.empty()) document_->restyle_classes(*this, changed);
        }
    }
    else if (key == "lang") mark_restyle(Restyle::Recompute);
    else if (key == "style") set_inline_style(value);
    else if (key == "text" || key == "label") set_text(value);
    else if (key == "enabled") set_enabled(value != "false");
    else if (key == "focusable") focusable_ = value == "true";
    else if (key == "picking") set_picking(word_value(picking_words(), value, 1) != 0);
    else if (key == "tooltip") tooltip_ = value;
    else if (key == "placeholder" && !unchanged && text_field()) {
        mark_paint_dirty();
        if (document_ && !attribute_view("loc").empty()) document_->mark_localization_dirty();
    }
    else if (key == "multiline") { multiline_ = type_ == "TextField" && value == "true"; mark_layout_dirty(); }
    else if (key == "select-all-on-focus") { select_all_on_focus_ = value == "true"; }
    else if (key == "password") { password_ = type_ == "TextField" && value == "true"; snap_to_clusters(); mark_layout_dirty(); if (document_ != nullptr) document_->sync_secure_input(); }
    else if (key == "reveal") { reveal_password_ = value == "true"; snap_to_clusters(); mark_layout_dirty(); }
    else if (key == "select-all-on-mouse-up") { select_all_on_mouse_up_ = value == "true"; }
    else if (key == "vertical-scrollbar") {
        const auto mode = static_cast<ScrollbarMode>(word_value(scrollbar_words(), value, static_cast<std::uint8_t>(ScrollbarMode::Hidden)));
        vertical_scrollbar_ = mode == ScrollbarMode::Always ? ScrollbarVisibility::Always : mode == ScrollbarMode::Auto ? ScrollbarVisibility::Auto : ScrollbarVisibility::Hidden;
    }
    else if (key == "value") {
        if (type_ == "NumberField") { core::json::Value parsed; core::json::ParseError error; if (core::json::parse(value, parsed, error)) set_value(parsed.as_double()); }
        else { std::size_t used = 0; if (!core::json::read_leading_number(value, value_, used)) value_ = 0; }
    }
    else if (key == "checked") set_checked(value == "true");
    else if (key == "loc" || key == "loc-choices" || key == "loc-font" || key == "loc-sprite" || key == "loc-audio" || key == "loc-video") {
        if (!unchanged && document_ != nullptr) document_->mark_localization_dirty();
    }
    else if (key == "glyph" || key == "glyph-keyboard" || key == "glyph-gamepad" || key == "glyph-touch" || key == "device-class" || key == "separator") {
        if (type_ == "InputGlyph") {
            mark_layout_dirty();
            if (document_ != nullptr) document_->dirty_glyph(*this);
        } else if (type_ == "InputPrompt") {
            for (const ElementPtr& c : children_) if (c->has_class("jage-prompt__glyph")) c->set_attribute(key, value);
        }
    }
    if (type_ == "NumberField") { const std::string unit = attribute("unit"); number_display_ = unit.empty() ? text_ : text_ + " " + unit; mark_layout_dirty(); }
}
const MaskedRun& Element::mask_run() const noexcept {
    const char32_t glyph = mask_fallback_ != 0 ? mask_fallback_ : style().password_mask;
    if (mask_revision_ != text_revision_ || mask_glyph_ != glyph) {
        mask_text(text_, glyph, mask_);
        mask_revision_ = text_revision_;
        mask_glyph_ = glyph;
    }
    return mask_;
}

void Element::snap_to_clusters() noexcept {
    if (!password_) return;
    const MaskedRun& run = mask_run();
    caret_ = run.snap(caret_);
    selection_anchor_ = run.snap(selection_anchor_);
}

bool Element::password_protected() const noexcept {
    return password_ || (field_wrapper_ && std::any_of(children_.begin(), children_.end(), [](const ElementPtr& c) { return c->password_; }));
}

void Element::set_picking(bool p) {
    picking_ = p;
    picking_explicit_ = true;
    report_deaf_handler();
}
void Element::set_pointer_listened(bool on) {
    pointer_listened_ = on;
    if (!on) return;
    if (!picking_explicit_) picking_ = true;
    report_deaf_handler();
}
void Element::report_deaf_handler() {
    if (!pointer_listened_ || picking_ || deaf_reported_) return;
    deaf_reported_ = true;
    std::string who = type_;
    if (!name_.empty()) who += " #" + name_;
    else if (!text_.empty()) who += " \"" + text_.substr(0, 24) + "\"";
    core::emit(core::Severity::Warning, "ui", who + " has a pointer handler but its picking is ignore, so the handler never hears the pointer: set picking to position");
}
void Element::take_text(std::string_view t) { text_ = std::string(t); ++text_revision_; upstream_ = false; keep_x_ = false; reveal_caret_ = true; text_edited_ = false; snap_to_clusters(); if (type_ == "NumberField") { const std::string unit = attribute("unit"); number_display_ = unit.empty() ? text_ : text_ + " " + unit; } }
void Element::set_text(std::string_view t) { if (text_ == t) return; take_text(t); mark_layout_dirty(); }
void Element::repaint_text(std::string_view t) { if (text_ == t) return; take_text(t); mark_paint_dirty(); }
ElementPtr Element::clone(std::unordered_map<const Element*, Element*>& copies) const {
    auto c = std::make_unique<Element>(type_);
    copies.emplace(this, c.get());
    c->tooltip_ = tooltip_;
    c->multiline_ = multiline_;
    c->virtual_list_ = virtual_list_;
    c->list_refresh_ = list_refresh_;
    c->list_follows_ = list_follows_;
    c->list_reveal_ = list_reveal_;
    c->select_all_on_focus_ = select_all_on_focus_;
    c->select_all_on_mouse_up_ = select_all_on_mouse_up_;
    c->vertical_scrollbar_ = vertical_scrollbar_;
    c->item_count_ = item_count_;
    c->row_index_ = row_index_;
    c->row_height_ = row_height_;
    c->reveal_caret_ = reveal_caret_;
    c->password_ = password_;
    c->reveal_password_ = reveal_password_;
    c->bind_refused_ = bind_refused_;
    c->field_wrapper_ = field_wrapper_;
    c->preferred_column_ = preferred_column_;
    c->upstream_ = upstream_;
    c->keep_x_ = keep_x_;
    c->preferred_x_ = preferred_x_;
    c->name_ = name_;
    c->text_ = text_;
    c->number_display_ = number_display_;
    c->classes_ = classes_;
    c->attributes_ = attributes_;
    c->inline_ = inline_;
    c->compile_inline_declarations();
    c->pseudo_ = pseudo_;
    c->focusable_ = focusable_;
    c->picking_ = picking_;
    c->picking_explicit_ = picking_explicit_;
    c->control_part_ = control_part_;
    c->pick_margin_ = pick_margin_;
    c->value_ = value_;
    c->selected_ = selected_;
    c->caret_ = caret_;
    c->selection_anchor_ = selection_anchor_;
    for (const ElementPtr& child : children_) {
        ElementPtr copy = child->clone(copies);
        copy->parent_ = c.get();
        c->children_.push_back(std::move(copy));
    }
    return c;
}

static void append_inline(const Declaration& d, std::vector<CompiledDeclaration>& compiled,
                          std::vector<std::string>& strings, std::vector<std::vector<Transition>>& transitions, CompiledExtras& extras) {
    if (d.property.starts_with("--")) return;
    CompiledDeclaration cd;
    const bool has_var = !d.source.empty() || d.value.find("var(") != std::string::npos;
    const std::string_view raw = d.source.empty() ? d.value : d.source;
    if (compile_declaration(d.property, raw, has_var, cd, strings, transitions, nullptr, &extras)) compiled.push_back(cd);
}

void Element::compile_inline_declarations() {
    inline_compiled_.clear();
    inline_strings_.clear();
    inline_transitions_.clear();
    inline_extras_.clear();
    for (const Declaration& d : inline_) append_inline(d, inline_compiled_, inline_strings_, inline_transitions_, inline_extras_);
}
bool Element::set_inline_value(PropertyId property, std::span<const float> value, const void* owner) {
    if (!std::ranges::all_of(value, [](float v) { return std::isfinite(v); })) return false;
    auto it = std::find_if(inline_values_.begin(), inline_values_.end(), [&](const InlineValue& current) {
        return current.owner == owner && current.setter.property == property;
    });
    CompiledDeclaration d;
    d.property = property;
    d.kind = SetterKind::Typed;
    switch (property) {
        case PropertyId::Left: case PropertyId::Right: case PropertyId::Top: case PropertyId::Bottom:
        case PropertyId::Width: case PropertyId::Height: case PropertyId::Translate:
            if (value.size() != (property == PropertyId::Translate ? 2u : 1u)) return false;
            for (std::size_t i = 0; i < value.size(); ++i) d.data.l4[i] = Length::px(value[i]);
            break;
        case PropertyId::Color: case PropertyId::Tint: case PropertyId::BackgroundColor:
            if (value.size() != 4) return false;
            d.data.c4[0] = Color::rgba(value[0], value[1], value[2], value[3]);
            break;
        case PropertyId::Scale: case PropertyId::Opacity: case PropertyId::Rotate:
            if (value.size() != (property == PropertyId::Scale ? 2u : 1u)) return false;
            std::copy(value.begin(), value.end(), d.data.f4);
            if (property == PropertyId::Opacity) d.data.f4[0] = std::clamp(value[0], 0.0f, 1.0f);
            break;
        case PropertyId::Display: case PropertyId::Visibility:
            if (value.size() != 1 || (value[0] != 0 && value[0] != 1)) return false;
            d.enum_value = value[0] == 0 ? 1 : 0;
            break;
        default: return false;
    }
    if (it == inline_values_.end()) it = inline_values_.insert(it, InlineValue{owner, d});
    else if (std::equal(value.begin(), value.end(), it->values)) return true;
    it->setter = d;
    std::copy(value.begin(), value.end(), it->values);
    mark_restyle(Restyle::Recompute);
    return true;
}

void Element::remove_inline_value(PropertyId property, const void* owner) {
    if (std::erase_if(inline_values_, [&](const InlineValue& value) {
        return value.owner == owner && value.setter.property == property;
    })) mark_restyle(Restyle::Recompute);
}

namespace {
std::string_view shorthand_of(std::string_view property) noexcept {
    if (property == "margin-top" || property == "margin-right" || property == "margin-bottom" || property == "margin-left") return "margin";
    if (property == "padding-top" || property == "padding-right" || property == "padding-bottom" || property == "padding-left") return "padding";
    if (property == "border-top-width" || property == "border-right-width" || property == "border-bottom-width" || property == "border-left-width") return "border-width";
    if (property == "border-top-color" || property == "border-right-color" || property == "border-bottom-color" || property == "border-left-color") return "border-color";
    if (property == "border-top-left-radius" || property == "border-top-right-radius" || property == "border-bottom-right-radius" || property == "border-bottom-left-radius") return "border-radius";
    if (property == "flex-grow" || property == "flex-shrink" || property == "flex-basis") return "flex";
    if (property == "row-gap" || property == "column-gap") return "gap";
    if (property == "grid-column-start" || property == "grid-column-end") return "grid-column";
    if (property == "grid-row-start" || property == "grid-row-end") return "grid-row";
    return {};
}

bool is_shorthand(std::string_view property) noexcept {
    return property == "margin" || property == "padding" || property == "border-width" ||
           property == "border-color" || property == "border-radius" || property == "flex" ||
           property == "gap" || property == "grid-column" || property == "grid-row";
}

bool conflicts_with(std::string_view a, std::string_view b) noexcept {
    if (a == b) return true;
    const std::string_view sa = shorthand_of(a), sb = shorthand_of(b);
    return (!sa.empty() && sa == b) || (!sb.empty() && sb == a);
}
}  // namespace

std::uint64_t Element::inline_hash() const noexcept {
    std::uint64_t h = 14695981039346656037ull;
    const auto mix = [&](std::string_view text) {
        for (const char c : text) { h ^= static_cast<std::uint8_t>(c); h *= 1099511628211ull; }
        h ^= 0xffu; h *= 1099511628211ull;
    };
    for (const Declaration& d : inline_) {
        mix(d.property);
        mix(d.source.empty() ? d.value : d.source);
    }
    return h;
}

void Element::mark_inline_restyle() {
    if (restyle_ == Restyle::None) inline_only_restyle_ = true;
    if (Restyle::Recompute > restyle_) restyle_ = Restyle::Recompute;
    if (document_ != nullptr) document_->restyle_pending_ = true;
}

void Element::set_inline_style(std::string_view declarations) {
    std::vector<StyleIssue> issues;
    inline_ = parse_declarations(declarations, {}, issues);
    compile_inline_declarations();
    mark_inline_restyle();
}
void Element::set_inline_property(std::string_view property, std::string_view value) {
    bool shadowed = false;
    std::size_t found = inline_.size();
    for (std::size_t i = inline_.size(); i-- > 0;) {
        if (inline_[i].property == property) { found = i; break; }
        if (conflicts_with(property, inline_[i].property)) shadowed = true;
    }
    const bool has_var = value.find("var(") != std::string_view::npos;
    const auto shorthand_valid = [&]() {
        if (!is_shorthand(property)) return false;
        if (has_var) return true;
        CompiledDeclaration probe;
        std::vector<std::string> strings;
        std::vector<std::vector<Transition>> transitions;
        return compile_declaration(property, value, false, probe, strings, transitions);
    };
    if (found < inline_.size() && !shadowed) {
        const std::string_view current = inline_[found].source.empty() ? std::string_view(inline_[found].value) : std::string_view(inline_[found].source);
        if (current == value) return;
        const bool drop_sides = shorthand_valid();
        inline_[found].value = std::string(value);
        inline_[found].source = has_var ? std::string(value) : std::string();
        for (std::size_t i = found; i-- > 0;)
            if (inline_[i].property == property || (drop_sides && shorthand_of(inline_[i].property) == property))
                inline_.erase(inline_.begin() + static_cast<std::ptrdiff_t>(i));
        compile_inline_declarations();
        mark_inline_restyle();
        return;
    }
    if (!shadowed) {
        inline_.push_back(Declaration{std::string(property), std::string(value), has_var ? std::string(value) : std::string()});
        append_inline(inline_.back(), inline_compiled_, inline_strings_, inline_transitions_, inline_extras_);
        mark_inline_restyle();
        return;
    }
    const bool valid_shorthand = shorthand_valid();
    std::erase_if(inline_, [&](const Declaration& d) {
        return d.property == property || (valid_shorthand && shorthand_of(d.property) == property);
    });
    // a shorthand and its parts stand together at the end, so the same writes in the next frame leave the same list
    if (const std::string_view family = shorthand_of(property); !family.empty())
        for (std::size_t i = 0, left = inline_.size(); left > 0; --left) {
            if (inline_[i].property != family && shorthand_of(inline_[i].property) != family) { ++i; continue; }
            const auto at = inline_.begin() + static_cast<std::ptrdiff_t>(i);
            std::rotate(at, at + 1, inline_.end());
        }
    inline_.push_back(Declaration{std::string(property), std::string(value), has_var ? std::string(value) : std::string()});
    compile_inline_declarations();
    mark_inline_restyle();
}
void Element::remove_inline_property(std::string_view property) {
    if (std::erase_if(inline_, [&](const Declaration& d) { return d.property == property; }) == 0) return;
    compile_inline_declarations();
    mark_inline_restyle();
}
void Element::set_pseudo(Pseudo p, bool on) {
    const std::uint8_t before = pseudo_;
    if (on) pseudo_ |= static_cast<std::uint8_t>(p); else pseudo_ &= static_cast<std::uint8_t>(~static_cast<std::uint8_t>(p));
    if (before == pseudo_) return;
    if (p == Pseudo::Checked) mark_paint_dirty();
    if (document_ != nullptr) document_->restyle_state(*this, static_cast<std::uint8_t>(before ^ pseudo_)); else mark_restyle(Restyle::Match);
}
void Element::set_enabled(bool on) {
    set_pseudo(Pseudo::Disabled, !on);
    if (!on && document_ != nullptr) document_->release_inactive(this);
}
void Element::set_value(double v) { if (value_ == v) return; value_ = v; mark_layout_dirty(); }

// where a child added to this element goes: a ScrollView's content element, except for its own content and scrollers
static Element& child_host(Element& view, const Element& child) {
    if (view.type() != "ScrollView" || child.has_class("jage-scroll__content") || child.has_class("jage-scroller")) return view;
    return view.content_container();
}
Element& Element::content_container() noexcept {
    if (type_ == "ScrollView") for (const ElementPtr& c : children_) if (c->has_class("jage-scroll__content")) return *c;
    return *this;
}
Element& Element::add(ElementPtr child) JAGE_LIFETIMEBOUND {
    if (Element& host = child_host(*this, *child); &host != this) return host.add(std::move(child));
    Document* panel = document_;
    child->parent_ = this;
    Element& ref = *child;
    children_.push_back(std::move(child));
    tree_changed();
    ref.mark_style_dirty();
    mark_layout_dirty();
    if (panel != nullptr) panel->restyle_pending_ = true;
    LifetimeScope receiver(*this), inserted(ref);
    ref.attach(panel);
    if (inserted.alive()) return ref;
    if (receiver.alive()) return *this;
    return panel != nullptr ? panel->root() : *this;
}
Element& Element::insert(std::size_t index, ElementPtr child) JAGE_LIFETIMEBOUND {
    if (Element& host = child_host(*this, *child); &host != this) return host.insert(index, std::move(child));
    Document* panel = document_;
    child->parent_ = this;
    Element& ref = *child;
    children_.insert(children_.begin() + static_cast<std::ptrdiff_t>(std::min(index, children_.size())), std::move(child));
    tree_changed();
    ref.mark_style_dirty();
    mark_layout_dirty();
    if (panel != nullptr) panel->restyle_pending_ = true;
    LifetimeScope receiver(*this), inserted(ref);
    ref.attach(panel);
    if (inserted.alive()) return ref;
    if (receiver.alive()) return *this;
    return panel != nullptr ? panel->root() : *this;
}
bool Element::move(std::size_t index, Element& child) {
    JAGE_PROFILE_ZONE("ui.panel_lifecycle", "ui");
    Element& host = child_host(*this, child);
    if (&host != this) return host.move(index, child);
    for (Element* ancestor = this; ancestor != nullptr; ancestor = ancestor->parent_) if (ancestor == &child) return false;
    Element* source = child.parent_;
    if (source == nullptr) return false;
    if (source->document_ != document_) {
        ElementPtr moving = source->remove(&child);
        if (!moving) return false;
        if (index >= children_.size()) add(std::move(moving)); else insert(index, std::move(moving));
        return true;
    }
    const auto found = std::find_if(source->children_.begin(), source->children_.end(), [&](const ElementPtr& candidate) { return candidate.get() == &child; });
    if (found == source->children_.end()) return false;
    const auto on_chain = [](const Element* element, const Element* leaf) {
        for (const Element* at = leaf; at != nullptr; at = at->parent_) if (at == element) return true;
        return false;
    };
    const bool moves_hover = document_ != nullptr && document_->hovered_ != nullptr && on_chain(&child, document_->hovered_);
    Element* shared_hover_ancestor = nullptr;
    if (moves_hover) for (Element* at = source; at != nullptr && shared_hover_ancestor == nullptr; at = at->parent_)
        if (on_chain(at, this)) shared_hover_ancestor = at;
    ElementPtr moving = std::move(*found);
    source->children_.erase(found);
    source->tree_changed();
    source->mark_layout_dirty();
    child.parent_ = this;
    children_.insert(children_.begin() + static_cast<std::ptrdiff_t>(std::min(index, children_.size())), std::move(moving));
    if (source->document_ == nullptr) tree_changed();
    child.mark_style_dirty();
    mark_layout_dirty();
    if (moves_hover) {
        for (Element* at = source; at != shared_hover_ancestor; at = at->parent_) at->set_pseudo(Pseudo::Hover, false);
        for (Element* at = this; at != shared_hover_ancestor; at = at->parent_) at->set_pseudo(Pseudo::Hover, true);
    }
    if (document_ != nullptr) document_->structure_changed();
    return true;
}
ElementPtr Element::remove(Element* child) {
    for (auto it = children_.begin(); it != children_.end(); ++it) if (it->get() == child) {
        ElementPtr out = std::move(*it);
        children_.erase(it);
        tree_changed();
        mark_layout_dirty();
        if (document_ != nullptr) document_->release(out.get());
        out->parent_ = nullptr;
        out->attach(nullptr);
        return out;
    }
    if (Element& host = content_container(); &host != this) return host.remove(child);
    return nullptr;
}
void Element::clear_children() {
    if (Element& host = content_container(); &host != this) { host.clear_children(); return; }
    while (!children_.empty()) (void)remove(children_.back().get());
}
std::size_t Element::index_in_parent() const noexcept { if (parent_ == nullptr) return 0; for (std::size_t i = 0; i < parent_->children_.size(); ++i) if (parent_->children_[i].get() == this) return i; return 0; }
Element* Element::find(std::string_view name) JAGE_LIFETIMEBOUND { if (name_ == name) return this; for (const ElementPtr& c : children_) if (Element* e = c->find(name)) return e; return nullptr; }
const Element* Element::find(std::string_view name) const JAGE_LIFETIMEBOUND { if (name_ == name) return this; for (const ElementPtr& c : children_) if (const Element* e = c->find(name)) return e; return nullptr; }
void Element::query(std::string_view selector, std::vector<Element*>& out) {
    Selector sel;
    std::string error;
    if (!parse_selector(selector, sel, error)) return;
    visit([&](Element& e) { if (selector_matches(sel, e)) out.push_back(&e); });
}
void Element::mark_style_dirty() {
    restyle_ = Restyle::Match;
    inline_only_restyle_ = false;
    layout_dirty_ = true;
    for (const ElementPtr& c : children_) c->mark_style_dirty();
    for (Element* p = parent_; p != nullptr && !p->layout_dirty_; p = p->parent_) p->layout_dirty_ = true;
    if (document_ != nullptr) document_->restyle_pending_ = true;
}
void Element::mark_restyle(Restyle level) {
    inline_only_restyle_ = false;
    if (level > restyle_) restyle_ = level;
    mark_layout_dirty();
    if (document_ != nullptr) document_->restyle_pending_ = true;
}
void Element::mark_paint_dirty() noexcept { if (document_ != nullptr) document_->paint_pending_ = true; }
void Element::mark_layout_dirty() { for (Element* e = this; e != nullptr; e = e->parent_) { if (e->layout_dirty_ && e != this) break; e->layout_dirty_ = true; } }
void Element::tree_changed() noexcept { Element* root = this; while (root->parent_ != nullptr) root = root->parent_; ++root->lifecycle_tree_revision_; }

void Element::attach(Document* document) {
    if (document_ == document && g_lifecycle_depth == 0) return;
    JAGE_PROFILE_ZONE("ui.panel_lifecycle", "ui");
    LifecycleScope lifecycle;
    LifetimeScope root_lifetime(*this);
    struct Identity { Element* element; std::uint64_t id; };
    std::vector<Identity> order;
    const auto collect = [&](const auto& self, Element& element) -> void {
        for (const ElementPtr& child : element.children_) self(self, *child);
        order.push_back({&element, element.id_});
    };
    collect(collect, *this);
    const auto has_loc_attr = [](const Element& element) -> bool {
        for (const std::string_view k : {"loc", "loc-choices", "loc-font", "loc-sprite", "loc-audio", "loc-video"}) {
            if (!element.attribute_view(k).empty()) return true;
        }
        return false;
    };
    const auto assign = [&](const auto& self, Element& element, Document* panel) -> void {
        if (element.type_ == "InputGlyph" && element.document_ != nullptr && element.document_ != panel) element.document_->release_glyph(element);
        if (element.document_ != panel) { element.custom_style_notified_ = false; element.custom_style_dirty_ = false; }
        element.document_ = panel;
        if (element.type_ == "InputGlyph" && panel != nullptr && element.glyph_slot_ == 0) panel->attach_glyph(element);
        if (panel != nullptr && has_loc_attr(element)) panel->mark_localization_dirty();
        for (const ElementPtr& child : element.children_) self(self, *child, panel);
    };
    assign(assign, *this, document);
    Element* destination_root = document != nullptr ? &document->root() : nullptr;
    const std::uint64_t destination_root_id = destination_root != nullptr ? destination_root->id_ : 0;
    Element* presence_root = this;
    while (presence_root->parent_ != nullptr) presence_root = presence_root->parent_;
    LifetimeScope presence_root_lifetime(*presence_root);
    struct Presence {
        std::uint64_t revision = 0;
        std::optional<std::unordered_map<const Element*, std::uint64_t>> elements;
    } presence{presence_root->lifecycle_tree_revision_, std::nullopt};
    const auto present = [&](const Identity& identity) {
        if (!root_lifetime.alive() || !presence_root_lifetime.alive()) return false;
        if (presence.revision != presence_root->lifecycle_tree_revision_) {
            presence.revision = presence_root->lifecycle_tree_revision_;
            if (!presence.elements) presence.elements.emplace();
            presence.elements->clear();
            presence_root->visit([&](Element& candidate) { presence.elements->emplace(&candidate, candidate.id_); });
        }
        if (!presence.elements) return true;
        const auto found = presence.elements->find(identity.element);
        return found != presence.elements->end() && found->second == identity.id;
    };
    for (const Identity& identity : order) {
        if (!present(identity)) continue;
        Document* origin = identity.element->notified_panel_;
        if (origin == nullptr || origin == document) continue;
        identity.element->notified_panel_ = nullptr;
        const auto callback = identity.element->on_detach_from_panel;
        if (callback) callback(*identity.element, *origin);
    }
    if (document == nullptr) return;
    for (const Identity& identity : order) {
        Element& current_root = document->root();
        if (&current_root != destination_root || current_root.id_ != destination_root_id) break;
        if (!present(identity) || identity.element->document_ != document || identity.element->notified_panel_ == document) continue;
        identity.element->notified_panel_ = document;
        const auto callback = identity.element->on_attach_to_panel;
        if (callback) callback(*identity.element, *document);
    }
}

namespace {
std::string_view trim_custom(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}
bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
        const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
        if (ca != cb) return false;
    }
    return true;
}
}  // namespace

bool CustomStyle::has(std::string_view name) const noexcept {
    std::string_view unused;
    return try_get(name, unused);
}

bool CustomStyle::try_get(std::string_view name, std::string_view& out) const noexcept {
    if (variables_ == nullptr || name.size() <= 2 || !name.starts_with("--")) return false;
    const auto it = variables_->find(name);
    if (it == variables_->end()) return false;
    out = it->second;
    return true;
}

bool CustomStyle::try_get(std::string_view name, std::string& out) const {
    std::string_view view;
    if (!try_get(name, view)) return false;
    out.assign(view.data(), view.size());
    return true;
}

bool CustomStyle::try_get(std::string_view name, float& out) const noexcept {
    std::string_view raw;
    if (!try_get(name, raw)) return false;
    raw = trim_custom(raw);
    if (raw.ends_with("px")) { raw.remove_suffix(2); if (raw.empty() || raw.back() == ' ' || raw.back() == '\t') return false; }
    if (raw.empty()) return false;
    if (raw.front() == '+') {
        raw.remove_prefix(1);
        if (raw.empty() || raw.front() == '-' || raw.front() == '+') return false;
    }
    double parsed = 0;
    if (!core::json::read_number(raw, parsed) || !std::isfinite(parsed) || std::fabs(parsed) > 3.4028234663852886e38) return false;
    out = static_cast<float>(parsed);
    return true;
}

bool CustomStyle::try_get(std::string_view name, int& out) const noexcept {
    std::string_view raw;
    if (!try_get(name, raw)) return false;
    raw = trim_custom(raw);
    if (raw.ends_with("px")) { raw.remove_suffix(2); if (raw.empty() || raw.back() == ' ' || raw.back() == '\t') return false; }
    if (raw.empty()) return false;
    if (raw.front() == '+') {
        raw.remove_prefix(1);
        if (raw.empty() || raw.front() == '-' || raw.front() == '+') return false;
    }
    int parsed = 0;
    const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), parsed);
    if (ec != std::errc{} || ptr != raw.data() + raw.size()) return false;
    out = parsed;
    return true;
}

bool CustomStyle::try_get(std::string_view name, bool& out) const noexcept {
    std::string_view raw;
    if (!try_get(name, raw)) return false;
    raw = trim_custom(raw);
    if (ascii_iequals(raw, "true")) { out = true; return true; }
    if (ascii_iequals(raw, "false")) { out = false; return true; }
    return false;
}

bool CustomStyle::try_get(std::string_view name, Color& out) const noexcept {
    std::string_view raw;
    if (!try_get(name, raw)) return false;
    return parse_color(raw, out);
}

bool CustomStyle::try_get(std::string_view name, Length& out) const noexcept {
    std::string_view raw;
    if (!try_get(name, raw)) return false;
    return parse_length(raw, out);
}

Point Element::local_to_world(Point point) const noexcept {
    point.x += box_.world.x;
    point.y += box_.world.y;
    for (const Element* e = this; e != nullptr; e = e->parent()) {
        const ComputedStyle& s = e->style();
        const Rect& r = e->box().world;
        const float cx = r.x + s.transform_origin_x.resolve(r.width), cy = r.y + s.transform_origin_y.resolve(r.height);
        const float a = s.rotate * 0.017453292f, c = std::cos(a), sn = std::sin(a);
        const float x = (point.x - cx) * s.scale_x, y = (point.y - cy) * s.scale_y;
        point = {cx + x * c - y * sn, cy + x * sn + y * c};
    }
    return point;
}

bool Element::world_to_local(Point point, Point& out) const noexcept {
    std::size_t depth = 0;
    for (const Element* e = this; e != nullptr; e = e->parent()) ++depth;
    while (depth > 0) {
        const Element* e = this;
        for (std::size_t i = 1; i < depth; ++i) e = e->parent();
        --depth;
        const ComputedStyle& s = e->style();
        if (s.scale_x == 0 || s.scale_y == 0) return false;
        const Rect& r = e->box().world;
        const float cx = r.x + s.transform_origin_x.resolve(r.width), cy = r.y + s.transform_origin_y.resolve(r.height);
        const float a = -s.rotate * 0.017453292f, c = std::cos(a), sn = std::sin(a);
        const float x = point.x - cx, y = point.y - cy;
        point = {cx + (x * c - y * sn) / s.scale_x, cy + (x * sn + y * c) / s.scale_y};
    }
    out = {point.x - box_.world.x, point.y - box_.world.y};
    return true;
}

bool Element::change_coordinates_to(const Element& other, Point point, Point& out) const noexcept {
    const Element* a = this;
    const Element* b = &other;
    while (a->parent() != nullptr) a = a->parent();
    while (b->parent() != nullptr) b = b->parent();
    return a == b && other.world_to_local(local_to_world(point), out);
}

bool Element::configure_list(std::size_t count, float row_height) {
    if (type_ != "ListView" || !std::isfinite(row_height) || row_height <= 0) return false;
    const double extent = static_cast<double>(count) * static_cast<double>(row_height);
    if (extent > kMaxListExtent) {
        char line[160];
        std::snprintf(line, sizeof line, ": list refused: %zu rows of %g units are %.17g units, a list holds at most %.0f", count, static_cast<double>(row_height), extent, kMaxListExtent);
        core::emit(core::Severity::Warning, "ui", name_ + line);
        return false;
    }
    if (!virtual_list_) clear_children();
    virtual_list_ = true;
    item_count_ = count;
    row_height_ = row_height;
    if (selected_ >= count) selected_ = count == 0 ? 0 : count - 1;
    refresh_items();
    return true;
}

void Element::scroll_to_index(std::size_t index) {
    if (!virtual_list_ || index >= item_count_) return;
    list_reveal_ = index;  // resolved by the document on the box of the next layout, by the list or by its view
    mark_layout_dirty();
}

bool Element::multiline_scrollbar(Rect& track, Rect& thumb, float& max_scroll) const noexcept {
    if (!multiline()) return false;
    const ComputedStyle& st = style();
    const Rect& r = box_.world;
    const float inner_w = std::max(0.0f, r.width - st.horizontal_padding_border());
    const float inner_h = std::max(0.0f, r.height - st.vertical_padding_border());
    if (inner_w <= 0 || inner_h <= 0) return false;
    float content_h = box_.content_height;
    if (content_h <= 0.0f) {
        const float lh = st.line_height > 0 ? st.line_height : st.font_size * 1.25f;
        std::size_t lines = 1;
        for (char c : text_) if (c == '\n') ++lines;
        content_h = static_cast<float>(lines) * lh;
    }
    const bool show = vertical_scrollbar_ == ScrollbarVisibility::Always || (vertical_scrollbar_ == ScrollbarVisibility::Auto && content_h > inner_h + 0.001f);
    if (!show) return false;
    const float bar_w = std::min(6.0f, inner_w);
    const float track_h = std::max(0.0f, r.height - st.border_width[0] - st.border_width[2] - 2.0f);
    if (track_h <= 0) return false;
    track = Rect{r.width - st.border_width[1] - bar_w - 1.0f, st.border_width[0] + 1.0f, bar_w, track_h};
    max_scroll = std::max(0.0f, content_h - inner_h);
    const float ratio = content_h > inner_h ? std::clamp(inner_h / content_h, 0.1f, 1.0f) : 1.0f;
    const float thumb_h = std::max(std::min(track_h, 12.0f), track_h * ratio);
    const float pos = max_scroll > 0 ? std::clamp(box_.scroll_y / max_scroll, 0.0f, 1.0f) : 0.0f;
    thumb = Rect{track.x, track.y + pos * (track_h - thumb_h), bar_w, thumb_h};
    return true;
}

bool simple_matches(const SimpleSelector& p, const Element& e) {
    if (!p.type.empty() && p.type != "*" && p.type != e.type()) return false;
    if (!p.name.empty() && p.name != e.name()) return false;
    for (const std::string& c : p.classes) if (!e.has_class(c)) return false;
    if (p.pseudo != 0) {
        std::uint8_t state = e.pseudo();
        if ((p.pseudo & static_cast<std::uint8_t>(Pseudo::Focus)) != 0 && e.document() != nullptr && !e.document()->focus_visible()) return false;
        if (e.parent() == nullptr) state |= static_cast<std::uint8_t>(Pseudo::Root);
        if (!e.has_pseudo(Pseudo::Disabled)) state |= static_cast<std::uint8_t>(Pseudo::Enabled);
        if ((state & p.pseudo) != p.pseudo) return false;
    }
    return true;
}

bool selector_matches(const Selector& sel, const Element& element) {
    if (sel.parts.empty()) return false;
    int part = static_cast<int>(sel.parts.size()) - 1;
    if (!simple_matches(sel.parts[static_cast<std::size_t>(part)], element)) return false;
    const Element* current = &element;
    --part;
    while (part >= 0) {
        const bool child = sel.child_combinator[static_cast<std::size_t>(part)];
        const Element* candidate = current->parent();
        if (child) {
            if (candidate == nullptr || !simple_matches(sel.parts[static_cast<std::size_t>(part)], *candidate)) return false;
            current = candidate;
        } else {
            while (candidate != nullptr && !simple_matches(sel.parts[static_cast<std::size_t>(part)], *candidate)) candidate = candidate->parent();
            if (candidate == nullptr) return false;
            current = candidate;
        }
        --part;
    }
    return true;
}

std::span<const ElementTypeInfo> element_types() noexcept { return kTypes; }
const ElementTypeInfo* element_type_info(std::string_view type) noexcept { for (const ElementTypeInfo& t : kTypes) if (t.type == type) return &t; return nullptr; }
ElementPtr make_element(std::string_view type) {
    auto e = std::make_unique<Element>(type);
    if (const ElementTypeInfo* info = element_type_info(type)) {
        e->set_focusable(info->focusable);
        e->set_default_picking(info->default_picking);
    }
    if (type == "Toggle") { e->add(make_element("VisualElement")).add_class("jage-toggle__checkmark"); Element& label = e->add(make_element("Label")); label.add_class("jage-toggle__label"); }
    if (type == "Slider") {
        for (const char* part : {"jage-slider__track", "jage-slider__fill", "jage-slider__thumb"}) { Element& made = e->add(make_element("VisualElement")); made.add_class(part); made.set_picking(false); made.set_control_part(true); }
    }
    if (type == "ProgressBar") { Element& fill = e->add(make_element("VisualElement")); fill.add_class("jage-progress__fill"); fill.set_picking(false); }
    if (type == "ScrollView") {
        ElementPtr content = make_element("VisualElement");
        content->add_class("jage-scroll__content");
        content->set_control_part(true);
        (void)e->add(std::move(content));
        // the vertical and the horizontal scroller: arrow buttons at the ends, the tracker with its dragger between
        for (const char* axis : {"jage-scroller--vertical", "jage-scroller--horizontal"}) {
            ElementPtr made = make_element("VisualElement");
            made->add_class("jage-scroller");
            made->add_class(axis);
            made->set_control_part(true);
            made->add(make_element("VisualElement")).add_class("jage-scroller__low-button");
            Element& tracker = made->add(make_element("VisualElement"));
            tracker.add_class("jage-scroller__tracker");
            tracker.add(make_element("VisualElement")).add_class("jage-scroller__dragger");
            made->add(make_element("VisualElement")).add_class("jage-scroller__high-button");
            (void)e->add(std::move(made));
        }
    }
    if (type == "Dropdown") { Element& label = e->add(make_element("Label")); label.add_class("jage-dropdown__label"); Element& arrow = e->add(make_element("VisualElement")); arrow.add_class("jage-dropdown__arrow"); arrow.set_picking(false); }
    if (type == "InputPrompt") {
        Element& glyph = e->add(make_element("InputGlyph"));
        glyph.add_class("jage-prompt__glyph");
        Element& label = e->add(make_element("Label"));
        label.add_class("jage-prompt__label");
    }
    return e;
}

}  // namespace jage::ui
