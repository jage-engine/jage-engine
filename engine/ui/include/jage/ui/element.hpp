#pragma once
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ui/drag.hpp"
#include "jage/ui/password.hpp"
#include "jage/ui/style.hpp"
#include "jage/ui/stylesheet.hpp"

// The retained visual tree; controls are element types with behaviour in events.cpp, the tree itself is data.
namespace jage::ui {

struct Rect { float x = 0, y = 0, width = 0, height = 0; [[nodiscard]] bool contains(float px, float py) const noexcept { return px >= x && py >= y && px < x + width && py < y + height; } };
// True when (px, py) lies inside `r` with per-corner elliptical radii (TL, TR, BR, BL).
[[nodiscard]] bool point_in_rounded_rect(const Rect& r, const float rx[4], const float ry[4], float px, float py) noexcept;

class Element;
class CustomStyle;
class Document;
class DrawList;
using ElementPtr = std::unique_ptr<Element>;
enum class PointerType : std::uint8_t { Mouse, Touch, Pen };
struct PointerEventRef {
    std::string_view kind;
    float x = 0, y = 0;
    int button = 0;
    float wheel_x = 0, wheel_y = 0;
    bool shift = false, ctrl = false, alt = false;
    std::uint32_t pointer_id = 0;
    bool trickle_down = false, stopped = false, prevented = false;
    float pressure = 0.0f, radius = 0.0f, tilt_x = 0.0f, tilt_y = 0.0f;
    PointerType pointer_type = PointerType::Mouse;
    bool eraser = false;
    int clicks = 1;  // PointerEvent::clicks of the press
    bool barrel = false, upper = false;  // a pen's side buttons
    float turn = 0.0f;                   // a pen's, in radians around its own axis
    float raw_pressure = 0.0f;           // a pen's own, before its tablet's curve
};

enum class NavigationDirection : std::uint8_t { None, Left, Up, Right, Down };  // the numbers of JAGE_NAV_* (abi.h)
// A navigation move (arrow keys), submit (Enter, Space) or cancel (Escape) on its way through the tree: trickle-down from the root to the target, then bubbling back.
struct NavigationEvent {
    enum class Kind : std::uint8_t { Move, Submit, Cancel };
    Kind kind = Kind::Move;
    NavigationDirection direction = NavigationDirection::None;
    Element* target = nullptr;
    bool shift = false, ctrl = false, alt = false;
    bool trickle_down = false;  // the phase the handler runs in
    bool stopped = false;       // StopPropagation: no further handler
    bool prevented = false;     // PreventDefault: no default action (focus move, click)
    bool from_key = false;      // sent for a key press the focused control had first
};

enum class Key : std::uint16_t { None, Tab, Enter, Escape, Space, Backspace, Delete, Left, Right, Up, Down, Home, End, PageUp, PageDown, A, C, V, X, Z, Y, F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12, D0, D1, D2, D3, D4, D5, D6, D7, D8, D9, Decimal, Minus, D, F, N };
struct KeyboardEvent {
    std::uint32_t key_code = 0;
    Key key = Key::None;
    bool down = true, shift = false, ctrl = false, alt = false, super = false, repeat = false;
    bool trickle_down = false, stopped = false, prevented = false;
};

struct Point { float x = 0, y = 0; };

// The most layout units a virtual list's rows may span (2^23): every half-unit row top and scroll position is exact below it.
inline constexpr double kMaxListExtent = 8'388'608.0;

struct Placement {
    float x = 0, y = 0, opacity = 1;
    bool shown = true;
    bool operator==(const Placement&) const = default;
};

struct LayoutBox {
    Rect rect;                 // border box, relative to the parent's border box
    Rect world;                // border box in canvas coordinates (after layout)
    float content_width = 0, content_height = 0;  // the children's extent (scrolling)
    float baseline = 0;        // first line baseline from the top of the border box
    float scroll_x = 0, scroll_y = 0;
    float measured_width = 0, measured_height = 0;  // intrinsic size of leaves (text, images)
    float text_width = -1;  // a measured leaf's content width before the pixel grid moved its edges (negative: the box's own)
    float margin[4] = {0, 0, 0, 0};  // the used margins (top, right, bottom, left): percentages and auto resolved by the layout
    float padding[4] = {0, 0, 0, 0};  // the used percentage paddings, against the containing block's width; 0 on a side in pixels
};

class Element {
public:
    explicit Element(std::string_view type) : type_(type) {}
    ~Element();
    Element(const Element&) = delete;
    Element& operator=(const Element&) = delete;
    // Called for every element about to be destroyed, its subtree after it (the C# bindings drop their handles).
    static inline void (*destroy_hook)(Element&) = nullptr;
    [[nodiscard]] std::string_view type() const noexcept JAGE_LIFETIMEBOUND { return type_; }
    [[nodiscard]] const std::string& name() const noexcept JAGE_LIFETIMEBOUND { return name_; }
    void set_name(std::string_view n);
    [[nodiscard]] const std::vector<std::string>& classes() const noexcept JAGE_LIFETIMEBOUND { return classes_; }
    [[nodiscard]] bool has_class(std::string_view c) const noexcept;
    void add_class(std::string_view c);
    void remove_class(std::string_view c);
    void toggle_class(std::string_view c, bool on) { if (on) add_class(c); else remove_class(c); }
    [[nodiscard]] const std::map<std::string, std::string, std::less<>>& attributes() const noexcept JAGE_LIFETIMEBOUND { return attributes_; }
    [[nodiscard]] std::string attribute(std::string_view key, std::string_view fallback = {}) const;
    [[nodiscard]] std::string_view attribute_view(std::string_view key) const noexcept JAGE_LIFETIMEBOUND;  // empty without it; until the attribute is set again
    void set_attribute(std::string_view key, std::string_view value);
    [[nodiscard]] const std::string& text() const noexcept JAGE_LIFETIMEBOUND { return text_; }
    void set_text(std::string_view t);
    void repaint_text(std::string_view t);  // a text its box does not follow (a field its row sizes): painted, nothing laid out
    [[nodiscard]] bool text_field() const noexcept { return type_ == "TextField" || type_ == "NumberField"; }
    [[nodiscard]] const std::string& display_text() const noexcept JAGE_LIFETIMEBOUND { return type_ == "NumberField" ? number_display_ : masked() ? mask_run().display : text_; }
    // A TextField with password="true": its text is shown, dumped and measured only as its masked run
    [[nodiscard]] bool password() const noexcept { return password_; }
    [[nodiscard]] bool password_protected() const noexcept;  // a password field, or a labelled field's marked wrapper holding one
    void mark_field_wrapper() noexcept { field_wrapper_ = true; }  // set by the labelled TextField of the C# surface; nothing clears it
    [[nodiscard]] bool masked() const noexcept { return password_ && !reveal_password_; }  // reveal="true" shows the text on screen only
    [[nodiscard]] const MaskedRun& mask_run() const noexcept JAGE_LIFETIMEBOUND;
    void set_mask_fallback(char32_t glyph) const noexcept { mask_fallback_ = glyph; }  // the painter's glyph when no face has the style's
    void snap_to_clusters() noexcept;  // a password field's caret and anchor onto cluster boundaries
    [[nodiscard]] std::size_t display_unit(std::size_t real) const noexcept { return masked() ? mask_run().to_display(real) : real; }
    [[nodiscard]] std::size_t real_unit(std::size_t unit) const noexcept { return masked() ? mask_run().to_real(unit) : unit; }
    [[nodiscard]] const std::vector<Declaration>& inline_style() const noexcept JAGE_LIFETIMEBOUND { return inline_; }
    [[nodiscard]] bool set_inline_value(PropertyId property, std::span<const float> value, const void* owner = nullptr);
    void remove_inline_value(PropertyId property, const void* owner = nullptr);
    void set_inline_style(std::string_view declarations);
    void set_inline_property(std::string_view property, std::string_view value);  // an unchanged value restyles nothing
    void remove_inline_property(std::string_view property);
    // pseudo state
    [[nodiscard]] std::uint8_t pseudo() const noexcept { return pseudo_; }
    [[nodiscard]] bool has_pseudo(Pseudo p) const noexcept { return (pseudo_ & static_cast<std::uint8_t>(p)) != 0; }
    void set_pseudo(Pseudo p, bool on);
    [[nodiscard]] bool enabled() const noexcept { return !has_pseudo(Pseudo::Disabled); }
    void set_enabled(bool on);
    [[nodiscard]] bool focusable() const noexcept { return focusable_; }
    void set_focusable(bool f) { focusable_ = f; }
    [[nodiscard]] bool picking() const noexcept { return picking_; }
    [[nodiscard]] bool picking_explicit() const noexcept { return picking_explicit_; }
    void set_picking(bool p);                                    // an explicit choice: a pointer handler never overrides it
    [[nodiscard]] bool takes_wheel() const noexcept { return takes_wheel_; }
    void set_takes_wheel(bool on) noexcept { takes_wheel_ = on; }  // on_pointer owns the wheel; else a wheel over the element goes on to its scroll view
    [[nodiscard]] float pick_margin() const noexcept { return pick_margin_; }
    void set_pick_margin(float points) noexcept { pick_margin_ = points; }  // picked this far around its box too, before its siblings
    void set_default_picking(bool p) noexcept { picking_ = p; }  // the type's own default, which a pointer handler turns on
    [[nodiscard]] bool control_part() const noexcept { return control_part_; }
    void set_control_part(bool on) noexcept { control_part_ = on; }  // a control's own absolute part: placed in its parent's content box
    void set_pointer_listened(bool on);                          // picks unless explicitly off, which is reported once
    // tree
    [[nodiscard]] Element* parent() const noexcept { return parent_; }
    [[nodiscard]] const std::vector<ElementPtr>& children() const noexcept JAGE_LIFETIMEBOUND { return children_; }
    [[nodiscard]] std::size_t child_count() const noexcept { return children_.size(); }
    [[nodiscard]] Element* child(std::size_t i) const noexcept JAGE_LIFETIMEBOUND { return i < children_.size() ? children_[i].get() : nullptr; }
    // A detached deep copy: type, name, text, classes, attributes, inline declarations, state, control values and children; no style,
    // layout, document or listener. `copies` maps each element of this subtree to its copy.
    [[nodiscard]] ElementPtr clone(std::unordered_map<const Element*, Element*>& copies) const;
    // A ScrollView scrolls what is in its content element (Unity's contentContainer, class jage-scroll__content): its add, insert, remove and
    // clear_children act on that element, so no row lands beside it, where it never scrolls; children() stays the real tree (content, scrollers).
    Element& add(ElementPtr child) JAGE_LIFETIMEBOUND;
    Element& insert(std::size_t index, ElementPtr child) JAGE_LIFETIMEBOUND;
    bool move(std::size_t index, Element& child);
    ElementPtr remove(Element* child);
    void clear_children();
    [[nodiscard]] Element& content_container() noexcept JAGE_LIFETIMEBOUND;  // a ScrollView's content element, else the element itself
    [[nodiscard]] std::size_t index_in_parent() const noexcept;
    [[nodiscard]] Element* find(std::string_view name) JAGE_LIFETIMEBOUND;  // by name, depth first
    [[nodiscard]] const Element* find(std::string_view name) const JAGE_LIFETIMEBOUND;
    void query(std::string_view selector, std::vector<Element*>& out);  // simple selector list match over the subtree
    template <typename F> void visit(F&& f) { f(*this); for (const ElementPtr& c : children_) c->visit(f); }
    template <typename F> void visit(F&& f) const { f(*this); for (const ElementPtr& c : children_) c->visit(f); }
    // style and layout state
    [[nodiscard]] ComputedStyle& style() noexcept JAGE_LIFETIMEBOUND { return blended_on_ ? *blended_style_ : target_style; }
    [[nodiscard]] const ComputedStyle& style() const noexcept JAGE_LIFETIMEBOUND { return blended_on_ ? *blended_style_ : target_style; }
    [[nodiscard]] CustomStyle custom_style() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] LayoutBox& box() noexcept JAGE_LIFETIMEBOUND { return box_; }
    [[nodiscard]] const LayoutBox& box() const noexcept JAGE_LIFETIMEBOUND { return box_; }
    [[nodiscard]] bool style_dirty() const noexcept { return restyle_ != Restyle::None; }
    [[nodiscard]] bool layout_dirty() const noexcept { return layout_dirty_; }
    void mark_style_dirty();   // the subtree matches its rules again
    void mark_layout_dirty();  // propagates to the ancestors
    void set_placement(Placement value) noexcept;
    void clear_placement() noexcept;
    [[nodiscard]] const Placement* placement() const noexcept { return placed_ ? &placement_ : nullptr; }
    [[nodiscard]] bool placement_visible() const noexcept { return !placed_ || (placement_.shown && placement_.opacity > 0); }
    [[nodiscard]] std::weak_ptr<const void> lifetime() const {
        if (!lifetime_) lifetime_ = std::make_shared<int>();
        return lifetime_;
    }
    void mark_paint_dirty() noexcept;  // its picture changed, no box did: the next update reports a change and lays out nothing
    void clear_style_dirty() noexcept { restyle_ = Restyle::None; inline_only_restyle_ = false; }
    // The rules the cascade matched for this element at its last style, in its order; empty from an added sheet until the next update.
    [[nodiscard]] const std::vector<StyleMatch>& style_matches() const noexcept JAGE_LIFETIMEBOUND { return matches_; }
    void clear_layout_dirty() noexcept { layout_dirty_ = false; }
    // control state (used by the behaviours and bindings)
    [[nodiscard]] double value() const noexcept { return value_; }
    void set_value(double v);
    [[nodiscard]] bool checked() const noexcept { return has_pseudo(Pseudo::Checked); }
    void set_checked(bool on) { set_pseudo(Pseudo::Checked, on); }
    [[nodiscard]] std::size_t selected_index() const noexcept { return selected_; }
    void set_selected_index(std::size_t i) { selected_ = i; mark_layout_dirty(); }
    [[nodiscard]] std::size_t caret() const noexcept { return caret_; }
    void set_caret(std::size_t c) noexcept { caret_ = selection_anchor_ = c; reveal_caret_ = true; upstream_ = false; keep_x_ = false; }
    [[nodiscard]] std::size_t selection_anchor() const noexcept { return selection_anchor_; }
    void set_selection(std::size_t caret, std::size_t anchor) noexcept { caret_ = caret; selection_anchor_ = anchor; reveal_caret_ = true; upstream_ = false; keep_x_ = false; }
    [[nodiscard]] bool text_edited() const noexcept { return text_edited_; }  // typed into since set_text or Enter: what a rebuild of the tree has to keep
    void set_text_edited(bool on) noexcept { text_edited_ = on; }
    [[nodiscard]] bool select_all_on_focus() const noexcept { return select_all_on_focus_; }
    [[nodiscard]] bool select_all_on_mouse_up() const noexcept { return select_all_on_mouse_up_; }
    enum class ScrollbarVisibility : std::uint8_t { Hidden, Auto, Always };
    [[nodiscard]] ScrollbarVisibility vertical_scrollbar() const noexcept { return vertical_scrollbar_; }
    [[nodiscard]] bool multiline_scrollbar(Rect& track, Rect& thumb, float& max_scroll) const noexcept;
    [[nodiscard]] std::uint64_t id() const noexcept { return id_; }
    [[nodiscard]] Document* document() const noexcept { return document_; }
    [[nodiscard]] Point local_to_world(Point point) const noexcept;
    [[nodiscard]] bool world_to_local(Point point, Point& out) const noexcept;
    [[nodiscard]] bool change_coordinates_to(const Element& other, Point point, Point& out) const noexcept;
    [[nodiscard]] bool multiline() const noexcept { return multiline_ && !password_; }  // a password field is one line
    [[nodiscard]] const std::string& tooltip() const noexcept JAGE_LIFETIMEBOUND { return tooltip_; }
    // false and unchanged for another type, a row height that is not finite and positive, or an extent over kMaxListExtent (emitted)
    bool configure_list(std::size_t count, float row_height);
    void refresh_items() noexcept { list_refresh_ = true; mark_layout_dirty(); }
    void scroll_to_index(std::size_t index);
    [[nodiscard]] bool virtual_list() const noexcept { return virtual_list_; }
    [[nodiscard]] std::size_t item_count() const noexcept { return item_count_; }
    [[nodiscard]] float fixed_row_height() const noexcept { return row_height_; }
    [[nodiscard]] std::size_t row_index() const noexcept { return row_index_; }
    // a virtual list whose box holds its whole extent inside a ScrollView: the view scrolls it and windows its rows
    [[nodiscard]] bool follows_scroll_view() const noexcept { return list_follows_; }
    std::function<void(Element&, std::size_t)> on_bind_row;
    std::function<void(Element&, PointerEventRef&)> on_pointer_trickle, on_pointer_bubble;
    std::function<void(Element&, std::uint32_t)> on_pointer_capture_out;
    std::function<void(Element&, KeyboardEvent&)> on_key_trickle, on_key;
    std::function<bool(Element&, std::string_view utf8)> on_text;  // typed text while the focus is here or below and no text field has it; true takes it
    // drag and drop (manual 13, "Drag and drop"): fill the payload and start, answer one over the element, take the drop, see it go on
    std::function<bool(Element&, DragData&)> on_drag_start;
    std::function<void(Element&, DragEvent&)> on_drag_over, on_drop;
    std::function<void(Element&)> on_drag_leave;
    std::function<void(Element&, const PointerEvent&)> on_context_menu;  // the right button pressed here or on a child without one; no click follows
    // callbacks
    std::function<void(Element&)> on_click, on_change, on_focus, on_blur, on_text_changed, on_confirm;
    std::function<void(Element&, bool)> on_hover;
    std::function<void(Element&, const PointerEventRef&)> on_pointer;  // raw pointer events on this element (viewports, custom widgets): kind down, up, move, wheel
    std::function<void(Element&, class DrawList&, const Rect&)> on_paint;  // custom drawing after the element's own paint (viewport, profiler)
    std::function<void(Element&, NavigationEvent&)> on_navigation;          // navigation events in the bubble phase (the target included)
    std::function<void(Element&, NavigationEvent&)> on_navigation_trickle;  // navigation events in the trickle-down phase (the target included)
    std::function<void(Element&, const Rect& old_rect, const Rect& new_rect)> on_geometry_changed;  // a layout changed the layout rect (box().rect)
    std::function<void(Element&, const CustomStyle&)> on_custom_style_resolved;  // resolved --* custom properties arrived or changed in a cascade
    std::function<void(Element&, Document&)> on_attach_to_panel, on_detach_from_panel;
    Rect geometry;  // the layout rect the last geometry change reported (set it to box().rect when listening starts after a layout)
    // state transitions in flight
    struct Transitioning { std::string property; ComputedStyle from; double elapsed = 0; float duration = 0, delay = 0; Easing easing = Easing::Linear; };
    std::vector<Transitioning> transitions;
    ComputedStyle target_style;  // the cascade result before transitions blend it

private:
    friend class Document;
    friend class Painter;
    // what the next update does with this element: nothing, its style again from its last matches, or match its rules again
    enum class Restyle : std::uint8_t { None, Recompute, Match };
    void mark_restyle(Restyle level);
    void take_text(std::string_view t);
    void attach(Document* document);
    void tree_changed() noexcept;
    Document* document_ = nullptr;
    Document* notified_panel_ = nullptr;
    std::uint64_t lifecycle_tree_revision_ = 0;
    std::string tooltip_;
    bool multiline_ = false, virtual_list_ = false, list_refresh_ = false, list_follows_ = false;
    std::size_t list_reveal_ = static_cast<std::size_t>(-1);  // a row to reveal once a layout has seen the list's current count
    bool select_all_on_focus_ = false, select_all_on_mouse_up_ = false;
    ScrollbarVisibility vertical_scrollbar_ = ScrollbarVisibility::Hidden;
    std::size_t item_count_ = 0, row_index_ = static_cast<std::size_t>(-1);
    float row_height_ = 20;
    bool wraps_text() const noexcept { return multiline() && style().white_space == WhiteSpace::Normal; }
    bool reveal_caret_ = true, text_edited_ = false;
    bool upstream_ = false, keep_x_ = false;
    float preferred_x_ = 0;
    bool password_ = false, reveal_password_ = false;
    mutable MaskedRun mask_;
    mutable std::uint64_t mask_revision_ = 0, text_revision_ = 1;
    mutable char32_t mask_glyph_ = 0, mask_fallback_ = 0;
    bool bind_refused_ = false, field_wrapper_ = false;
    std::size_t preferred_column_ = static_cast<std::size_t>(-1);

    std::string type_, name_, text_, number_display_;
    std::vector<std::string> classes_;
    std::map<std::string, std::string, std::less<>> attributes_;
    std::vector<Declaration> inline_;
    struct InlineValue {
        const void* owner;
        CompiledDeclaration setter;
        float values[4]{};
    };
    std::vector<InlineValue> inline_values_;
    std::vector<CompiledDeclaration> inline_compiled_;
    std::vector<std::string> inline_strings_;
    std::vector<std::vector<Transition>> inline_transitions_;
    CompiledExtras inline_extras_;
    void compile_inline_declarations();
    void mark_inline_restyle();
    [[nodiscard]] std::uint64_t inline_hash() const noexcept;
    std::uint64_t styled_inline_hash_ = 0;
    bool inline_only_restyle_ = false;
    std::uint8_t pseudo_ = 0;
    std::uint16_t glyph_slot_ = 0;  // 1-based side-table slot in document_ for InputGlyph elements
    bool focusable_ = false, picking_ = true, layout_dirty_ = true, styled_ = false;
    bool control_part_ = false;
    float pick_margin_ = 0;
    bool scroll_held_ = false;  // offsets a rebuild gave it: kept until its first layout has its content's extent
    bool picking_explicit_ = false, pointer_listened_ = false, deaf_reported_ = false, takes_wheel_ = false;
    void report_deaf_handler();
    Restyle restyle_ = Restyle::Match;
    bool reads_variables_ = false, declares_variables_ = false;  // of its last style: a var() in a declaration, a --name of its own
    bool custom_style_notified_ = false, custom_style_dirty_ = false;
    std::uint64_t match_epoch_ = 0;                               // the document's sheets and @media state matches_ belong to
    std::vector<StyleMatch> matches_;
    Element* parent_ = nullptr;
    std::vector<ElementPtr> children_;
    std::unique_ptr<ComputedStyle> blended_style_;  // made by the first transition and kept: style() reads it while blended_on_
    bool blended_on_ = false;                       // transitions are active; otherwise style() aliases target_style
    std::vector<Transitioning> transitions_spare_;  // ended runs whose memory the next start reuses
    LayoutBox box_;
    mutable std::shared_ptr<const void> lifetime_;
    Placement placement_;
    bool placed_ = false;
    double value_ = 0;
    std::size_t selected_ = 0, caret_ = 0, selection_anchor_ = 0;
    std::uint64_t id_ = next_id();
    static std::uint64_t next_id() noexcept;
};

// Read-only view of an element's resolved custom stylesheet properties (--name).
class CustomStyle {
public:
    CustomStyle() = default;
    explicit CustomStyle(const Element& element) noexcept : variables_(element.target_style.variables.get()) {}
    explicit CustomStyle(const std::map<std::string, std::string, std::less<>>* variables) noexcept : variables_(variables) {}

    [[nodiscard]] bool empty() const noexcept { return variables_ == nullptr || variables_->empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return variables_ != nullptr ? variables_->size() : 0; }
    [[nodiscard]] bool has(std::string_view name) const noexcept;
    [[nodiscard]] bool try_get(std::string_view name, std::string_view& out) const noexcept;
    [[nodiscard]] bool try_get(std::string_view name, std::string& out) const;
    [[nodiscard]] bool try_get(std::string_view name, float& out) const noexcept;
    [[nodiscard]] bool try_get(std::string_view name, int& out) const noexcept;
    [[nodiscard]] bool try_get(std::string_view name, bool& out) const noexcept;
    [[nodiscard]] bool try_get(std::string_view name, Color& out) const noexcept;
    [[nodiscard]] bool try_get(std::string_view name, Length& out) const noexcept;
    [[nodiscard]] const std::map<std::string, std::string, std::less<>>* raw() const noexcept { return variables_; }

private:
    const std::map<std::string, std::string, std::less<>>* variables_ = nullptr;
};

inline CustomStyle Element::custom_style() const noexcept { return CustomStyle(*this); }

[[nodiscard]] bool selector_matches(const Selector& selector, const Element& element);
[[nodiscard]] bool simple_matches(const SimpleSelector& part, const Element& element);

// The control vocabulary: every element type, whether it is focusable, whether it is a leaf with intrinsic size, and whether it picks by default.
struct ElementTypeInfo { std::string_view type; bool focusable; bool leaf; bool default_picking = true; std::string_view description; };  // leaf: it lays out no children
[[nodiscard]] std::span<const ElementTypeInfo> element_types() noexcept;
[[nodiscard]] const ElementTypeInfo* element_type_info(std::string_view type) noexcept;
[[nodiscard]] ElementPtr make_element(std::string_view type);  // applies the type defaults

}  // namespace jage::ui
