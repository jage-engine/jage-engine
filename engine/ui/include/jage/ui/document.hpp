#pragma once
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/localized_assets.hpp"
#include "jage/ui/binding.hpp"
#include "jage/ui/drag.hpp"
#include "jage/ui/element.hpp"
#include "jage/ui/sounds.hpp"
#include "jage/ui/input_glyphs.hpp"
#include "jage/ui/layout.hpp"
#include "jage/ui/markup.hpp"
#include "jage/ui/menu.hpp"
#include "jage/ui/stylesheet.hpp"

// A UI document: the markup tree with its stylesheets, layout, input, focus, transitions and bindings.
namespace jage::ui {

enum class PointerButton : std::uint8_t { None, Left, Right, Middle };
inline constexpr float kWheelUnitsPerNotch = 40.0f;
struct PointerEvent {
    float x = 0, y = 0;
    PointerButton button = PointerButton::None;
    float wheel_x = 0, wheel_y = 0;
    int clicks = 1;
    bool shift = false, ctrl = false, alt = false;
    bool touch = false;  // a finger or pen, which drags a scroll view's content unless captured
    std::uint32_t pointer_id = 0;
    float pressure = 0.0f, radius = 0.0f, tilt_x = 0.0f, tilt_y = 0.0f;
    PointerType pointer_type = PointerType::Mouse;
    bool eraser = false;
    bool barrel = false, upper = false;  // a pen's side buttons
    float turn = 0.0f;                   // a pen's, in radians around its own axis
    float raw_pressure = 0.0f;           // a pen's own, before its tablet's curve
};
struct KeyEvent { Key key = Key::None; bool shift = false, ctrl = false, alt = false; bool repeat = false; std::uint32_t key_code = 0; bool super = false; bool text_supplied = false; bool offered = false; bool navigation_repeat = false; bool from_gamepad = false; };  // offered: offer_key already ran its handlers

struct DocumentIssue { std::string source; int line = 0; std::string message; };

// What the cascade of the last update did; also the profiler counters ui.style_*.
struct StyleStats { std::uint64_t elements = 0, selectors = 0, rules = 0, declarations = 0, name_lookups = 0, var_resolutions = 0, style_copies = 0; };

// How a panel's layout units map to its target's pixels.
enum class PanelScaleMode : std::uint8_t { ConstantPixelSize, ScaleWithScreenSize, ConstantPhysicalSize };
enum class PanelScreenMatchMode : std::uint8_t { MatchWidthOrHeight, Shrink, Expand };
struct PanelScaling {
    PanelScaleMode mode = PanelScaleMode::ConstantPixelSize;
    PanelScreenMatchMode match_mode = PanelScreenMatchMode::MatchWidthOrHeight;
    float reference_width = 0, reference_height = 0, match = 0;  // ScaleWithScreenSize
    float scale = 1;                                              // on top of every mode
};
// Target pixels per layout unit; ConstantPhysicalSize lays out in the platform's points (pixels_per_point, a phone's density).
[[nodiscard]] float panel_scale(const PanelScaling& p, float target_width, float target_height, float pixels_per_point) noexcept;

// Resolves `<Style src>` and markup `src` references to file contents (project-relative paths).
using FileResolver = std::function<bool(std::string_view path, std::string& out)>;

class Document {
public:
    Document();
    ~Document();
    // A copy for a load-time paint: the tree (Element::clone), the stylesheets, size, pixel grid, insets, media and localisation; no
    // data source, listeners, focus, pointers or style of the live document, and nothing of this document changes.
    [[nodiscard]] std::unique_ptr<Document> copy_for_load() const;
    // loading
    [[nodiscard]] bool load_markup(std::string_view source, std::string_view name = {}, const FileResolver& resolver = nullptr);
    [[nodiscard]] std::string_view name() const noexcept JAGE_LIFETIMEBOUND { return name_; }
    void set_name(std::string_view name) { name_ = std::string(name); }
    [[nodiscard]] bool add_stylesheet(std::string_view source, std::string_view name = {});
    void add_stylesheet(Stylesheet sheet);
    // The last sheet named `name` takes `source` in its place, elements, focus and data kept; none: appended. Issues are reported; a
    // source with no usable rule or an unterminated block or comment keeps the old sheet: false. Otherwise it applies as a load does: true.
    [[nodiscard]] bool replace_stylesheet(std::string_view name, std::string_view source);
    std::size_t remove_stylesheet(std::string_view name, bool keep_last = false);  // the sheets of that name, never the default; how many went
    // The <Style src> list of the last markup load that parsed, in order
    [[nodiscard]] const std::vector<std::string>& markup_stylesheets() const noexcept JAGE_LIFETIMEBOUND { return markup_stylesheets_; }
    [[nodiscard]] const std::vector<DocumentIssue>& issues() const noexcept JAGE_LIFETIMEBOUND { return issues_; }
    // The issues already warned about: documents that share the set give one warning for a place, however many of them read the file.
    using WarnedIssues = std::shared_ptr<std::unordered_set<std::string>>;
    void share_warned_issues(WarnedIssues warned) { if (warned) warned_issues_ = std::move(warned); }
    void keep_issues_to_itself() noexcept { warns_ = false; }  // for a tool that tells them itself: issues() alone has them
    [[nodiscard]] const std::vector<Stylesheet>& stylesheets() const noexcept JAGE_LIFETIMEBOUND { return sheets_; }
    [[nodiscard]] const std::vector<std::string>& stylesheet_paths() const noexcept JAGE_LIFETIMEBOUND { return stylesheet_paths_; }
    // tree
    [[nodiscard]] Element& root() noexcept JAGE_LIFETIMEBOUND { return *root_; }
    [[nodiscard]] const Element& root() const noexcept JAGE_LIFETIMEBOUND { return *root_; }
    [[nodiscard]] Element* find(std::string_view name) JAGE_LIFETIMEBOUND { return root_->find(name); }
    [[nodiscard]] std::vector<Element*> query(std::string_view selector) JAGE_LIFETIMEBOUND { std::vector<Element*> out; root_->query(selector, out); return out; }
    // frame
    void set_size(float width, float height) { if (width_ != width || height_ != height) { width_ = width; height_ = height; root_->mark_layout_dirty(); } }
    [[nodiscard]] float width() const noexcept { return width_; }
    [[nodiscard]] float height() const noexcept { return height_; }
    void set_measure(MeasureFunction m) { measure_ = std::move(m); root_->mark_layout_dirty(); }
    // A click's caret in a text field from the painter's pens (the unit at content x on a line, -1 unknown); without one 0.6 em a character.
    using CaretLocator = std::function<int(const Element&, float x, std::size_t line)>;
    void set_caret_locator(CaretLocator locator) { caret_locator_ = std::move(locator); }
    // the target's pixels per layout point: > 0 rounds the layout to that pixel grid (0: off)
    void set_pixel_grid(float pixels_per_point) { if (pixels_per_point != pixel_grid_) { pixel_grid_ = pixels_per_point; root_->mark_style_dirty(); root_->mark_layout_dirty(); } }
    [[nodiscard]] float pixel_grid() const noexcept { return pixel_grid_; }
    // Cascade, transitions by dt, bindings, layout, geometry changes (at most kLayoutRounds rounds); true when anything changed.
    bool update(float dt = 0);
    [[nodiscard]] bool paint_dirty() const noexcept { return paint_pending_ || restyle_pending_ || root_->layout_dirty(); }
    static constexpr int kLayoutRounds = 5;
    void restyle_all() { root_->mark_style_dirty(); }
    [[nodiscard]] LayoutStats last_layout() const noexcept { return last_layout_; }
    [[nodiscard]] const LayoutScratch& layout_scratch() const noexcept JAGE_LIFETIMEBOUND { return layout_scratch_; }  // profiler counter ui.layout_scratch_bytes
    [[nodiscard]] bool has_active_transitions() const noexcept { return active_transitions_ > 0; }
    // input
    void pointer_move(const PointerEvent& e);
    void pointer_down(const PointerEvent& e);
    void pointer_up(const PointerEvent& e);
    void pointer_wheel(const PointerEvent& e);
    void pointer_leave();   // the pointer left the panel: nothing is hovered, a held press keeps its capture
    void pointer_cancel();  // a held press ends without a click and nothing is hovered: the window lost the focus
    void window_blur();  // the window lost the focus: pointer_cancel, a revealed password field is masked, secure input is left
    void window_focus();  // the window regained focus: secure input is re-entered while a password field keeps focus
    [[nodiscard]] bool window_active() const noexcept { return window_active_; }  // no window_blur since the last window_focus
    void set_window(std::uint32_t window) noexcept;  // platform window id associated with this document (0 when headless)
    [[nodiscard]] std::uint32_t window() const noexcept { return window_; }
    [[nodiscard]] bool secure_text_input() const noexcept { return secure_input_active_; }
    // True when the key found a consumer: a handler prevented it, a navigation event was taken, a pad took Escape, a text field used it.
    bool key_down(const KeyEvent& e);
    // The focused element's key handlers alone, before a window's shortcuts take the key: true when one prevented or stopped it.
    bool offer_key(const KeyEvent& e);
    // A typed character goes to the focused element or an ancestor with on_text: single keys are text there, no shortcuts.
    [[nodiscard]] bool takes_text() const noexcept;
    // What is typed belongs to this document: a text field or an on_text element has the focus, or a dropdown or a number pad is open.
    [[nodiscard]] bool captures_keyboard() const noexcept;
    // The last pointer event with its position and modifiers, which on_click does not carry.
    [[nodiscard]] const PointerEvent& last_pointer() const noexcept JAGE_LIFETIMEBOUND { return last_pointer_; }
    void key_up(const KeyEvent& e);
    [[nodiscard]] Drag& drag() noexcept JAGE_LIFETIMEBOUND { return drag_; }  // the running drag, and drags from outside (manual 13, "Drag and drop")
    [[nodiscard]] const Drag& drag() const noexcept JAGE_LIFETIMEBOUND { return drag_; }
    void pointer_cancel(std::uint32_t pointer_id);
    bool capture_pointer(Element& element, std::uint32_t pointer_id);
    void release_pointer(Element& element, std::uint32_t pointer_id);
    [[nodiscard]] Element* captured(std::uint32_t pointer_id = 0) const noexcept;
    [[nodiscard]] Element* explicit_capture(std::uint32_t pointer_id) const noexcept;  // capture_pointer only, no pressed element
    void blur(Element& element) { if (focused_ == &element) focus(nullptr); }
    [[nodiscard]] std::uint64_t tree_revision() const noexcept { return tree_revision_; }
    [[nodiscard]] const Element* tooltip_element() const noexcept { return tooltip_visible_ ? tooltip_element_ : nullptr; }
    void set_draws_tooltip(bool draws) noexcept { draws_tooltip_ = draws; }  // off for a window host's document: the host shows it
    [[nodiscard]] bool draws_tooltip() const noexcept { return draws_tooltip_; }
    [[nodiscard]] Point tooltip_position() const noexcept { return {last_pointer_.x + 12, last_pointer_.y + 18}; }
    void set_modal(bool modal) noexcept { modal_ = modal; }
    [[nodiscard]] bool modal() const noexcept { return modal_; }
    void set_focus_visible(bool visible);
    [[nodiscard]] bool focus_visible() const noexcept { return focus_visible_; }
    void set_sorting_order(std::int32_t order) noexcept { sorting_order_ = order; }
    [[nodiscard]] std::int32_t sorting_order() const noexcept { return sorting_order_; }

    void text_input(std::string_view utf8);
    // A delayed field (`is-delayed="true"`) changes only at Enter or when it loses the focus; this commits the focused one's typing now.
    bool commit_text();  // true when a change was sent
    [[nodiscard]] bool submit_text_entry(Element& field, std::string_view text);  // external text entry through change, binding and confirm
    void cancel_text_entry(Element& field);  // dismisses an open external text entry on a field
    // The focused field goes on with what was typed into the field it replaces (a panel built anew): its caret, and for a delayed field the pending commit.
    void resume_text(std::string_view text, std::size_t caret, std::size_t anchor);
    [[nodiscard]] Element* focused() const noexcept JAGE_LIFETIMEBOUND { return focused_; }
    void focus(Element* e);  // judged by the styles of this moment; a hidden element is refused and named once in the log
    [[nodiscard]] bool can_focus(Element& e);  // focus(&e) would be taken now: for a caller that has another choice
    void focus_next(bool backwards = false);
    // Trickle-down, bubble, then unless prevented the default (focus the neighbour, click a Button, Toggle, Dropdown); true when it ran.
    // A cancel has no default: an open number pad takes it first, else true when a handler stopped or prevented it.
    bool dispatch(NavigationEvent& e);
    bool navigate(Element& target, NavigationDirection direction) { NavigationEvent e; e.direction = direction; e.target = &target; return dispatch(e); }
    bool submit(Element& target) { NavigationEvent e; e.kind = NavigationEvent::Kind::Submit; e.target = &target; return dispatch(e); }
    bool cancel(Element& target) { NavigationEvent e; e.kind = NavigationEvent::Kind::Cancel; e.target = &target; return dispatch(e); }
    // The area overlays stay inside (number pad, tooltip): the panel less these insets in layout units; negative and non-finite count as 0.
    void set_safe_insets(const Insets& insets);
    [[nodiscard]] const Insets& safe_insets() const noexcept JAGE_LIFETIMEBOUND { return safe_insets_; }
    [[nodiscard]] Rect safe_rect() const noexcept;
    // How far a virtual list's rows are scrolled past the top of the viewport that shows them: its own offset, or for a list that
    // follows its ScrollView the view's offset less the list's top in the view's content, clamped to 0 .. extent - viewport.
    [[nodiscard]] float list_scroll_offset(const Element& list) const noexcept;  // 0 for another element
    bool set_list_scroll_offset(Element& list, float offset);                     // scrolls the list or its view, clamped; false for another element
    void scroll_by(Element& view, float offset) { scroll_view_by(view, offset); }  // a ScrollView's content down by `offset`, clamped
    void glide_by(Element& view, float d);                                         // the same, eased over the next updates
    // Past from's edge: cross-axis overlap first, then nearest edge, nearest cross centre, document order (manual 13); null for none.
    [[nodiscard]] Element* navigation_neighbour(const Element& from, NavigationDirection direction) JAGE_LIFETIMEBOUND;
    [[nodiscard]] Element* hovered() const noexcept JAGE_LIFETIMEBOUND { return hovered_; }
    // What a resting pointer is over now: the hovered element, or what a layout brought there since the pointer's last event.
    [[nodiscard]] Element* under_pointer() const noexcept JAGE_LIFETIMEBOUND { return rest_known_ ? rests_on_ : hovered_; }
    // The cursor shape resolved from the active captured/pressed or hovered element's computed `cursor` style.
    [[nodiscard]] platform::CursorShape cursor_shape() const noexcept;
    // Drops the hover, focus and captures in a subtree; Element removal calls this.
    void release(Element* subtree, bool destroying = false) { forget(subtree, destroying); }
    // Builds `parent`'s children again (manual 13, "Rebuilding a subtree"): focus, caret, scroll offsets and a held button go over to
    // the element at the same place, and a held button that finds none is cancelled for the element that took it.
    void rebuild(Element& parent, const std::function<void(Element&)>& build);
    // Drops focus, active press and pointer capture for a disabled subtree, or for every disabled or hidden element when null.
    bool release_inactive(Element* subtree = nullptr);
    // The document's menu, over everything else: it takes the keys and the pointer while it is open (manual 13, "Menus").
    [[nodiscard]] Menu& menu() noexcept JAGE_LIFETIMEBOUND { return menu_; }
    [[nodiscard]] const Menu& menu() const noexcept JAGE_LIFETIMEBOUND { return menu_; }
    // True while a Dropdown popup is open; keyboard and text input target the popup until it closes.
    [[nodiscard]] bool has_open_dropdown() const noexcept { return dropdown_.popup != nullptr && dropdown_.owner != nullptr; }
    [[nodiscard]] bool has_open_dropdown(const Element& of) const noexcept { return has_open_dropdown() && dropdown_.owner == &of; }
    [[nodiscard]] std::string_view dropdown_filter() const noexcept JAGE_LIFETIMEBOUND { return dropdown_.filter; }
    // localisation: elements with loc="term" take their text from the manager; re-pulled on every language change
    void set_localization(std::shared_ptr<text::LocalizationManager> manager);
    [[nodiscard]] text::LocalizationManager* localization() const noexcept { return localization_.get(); }
    void set_localized_asset_resolver(std::shared_ptr<LocalizedAssetResolver> resolver);
    [[nodiscard]] LocalizedAssetResolver* localized_asset_resolver() const noexcept JAGE_LIFETIMEBOUND { return asset_resolver_.get(); }
    [[nodiscard]] const ResolvedLocalizedAsset* localized_asset(const Element& e, LocalizedAssetKind kind) const noexcept JAGE_LIFETIMEBOUND;
    std::function<void(Element&, LocalizedAssetKind, const ResolvedLocalizedAsset*)> on_localized_asset_changed;
    void mark_localization_dirty() noexcept { localization_dirty_ = true; }
    void pull_localization();
    // bindings
    void set_data_source(std::shared_ptr<DataSource> source) { source_ = std::move(source); source_version_ = 0; }
    [[nodiscard]] DataSource* data_source() const noexcept { return source_.get(); }
    void push_bindings();  // element -> source for the input controls (called by the behaviours)
    void pull_bindings();  // source -> elements
    // @media rules apply while the context matches: the adapter's profile and platform, the language, direction and size
    [[nodiscard]] const MediaContext& media_context() const noexcept JAGE_LIFETIMEBOUND { return media_; }
    void set_ui_profile(std::string_view profile);
    void set_media_platform(std::string_view platform);
    void set_media_locale(std::string_view locale);
    // the cascade for one element: project rules over the default sheet's, each by specificity and order, then inline, then inheritance
    void compute_style(Element& e, const ComputedStyle* parent);
    // The rules that match `e` in the order compute_style applies them (manual 13, "Cascade order and the rule index").
    void match_rules(const Element& e, std::vector<StyleMatch>& out);
    [[nodiscard]] StyleStats last_style() const noexcept { return last_style_; }
    // text dump of the tree with rects (CLI `jage ui layout`)
    [[nodiscard]] std::string dump() const;
    // Side-table capacity for InputGlyph elements (tests assert slot reuse).
    [[nodiscard]] std::size_t glyph_slot_capacity() const noexcept { return glyph_slots_.size(); }
    [[nodiscard]] MeasureResult measure_input_glyph(const Element& e, const FontSet* fonts, float available_height = 0.0f, bool height_definite = false) const;
    void paint_input_glyph(const Element& e, DrawList& out, const FontSet& fonts, const Rect& content) const;
    std::function<void(const Element&, ComputedStyle&)> adjust_style;
    std::function<void(const Element&, DrawList&, const Rect&)> paint_decoration;
    // Theme sounds resolved from the element's style (inherited from :root / theme); plays on the UI bus by default.
    [[nodiscard]] std::string_view sound_for(const Element& e JAGE_LIFETIMEBOUND, UiSoundEvent event) const noexcept;
    [[nodiscard]] bool sound_declared(const Element& e, UiSoundEvent event) const noexcept;
    [[nodiscard]] std::string_view sound_bus_for(const Element& e JAGE_LIFETIMEBOUND) const noexcept;
    audio::VoiceHandle trigger_sound(const Element& e, UiSoundEvent event);
    [[nodiscard]] const UiSoundStats& sound_stats() const noexcept JAGE_LIFETIMEBOUND { return sound_stats_; }
    void reset_sound_stats() noexcept { sound_stats_ = {}; }
    void set_sounds_enabled(bool enabled) noexcept { sounds_enabled_ = enabled; }
    [[nodiscard]] bool sounds_enabled() const noexcept { return sounds_enabled_; }
    void set_sound_engine(audio::Engine* engine) noexcept { sound_engine_ = engine; }
    std::function<void(const Element&, UiSoundEvent, std::string_view clip, std::string_view bus)> on_sound;
    std::function<void(Element&, std::string_view event)> on_event;  // observation hook (tests, agents): click, change, focus, blur, hover
    // Every pointer event with the element under it (the captured one while a press lasts) before the document handles it.
    std::function<void(Element*, const PointerEventRef&)> on_pointer_event;
    // Clipboard hooks for TextField copy, cut and paste; when unset, Document uses jage::platform clipboard calls.
    std::function<bool(std::string&)> on_clipboard_read;
    std::function<void(std::string_view)> on_clipboard_write;
    // Secure text input hook (password field focus); when unset, Document drives jage::platform::set_secure_text_input.
    std::function<void(bool)> on_secure_input;
    // External text-input request hook (gamepad submit or tap on a focused text/number field); true takes the activation.
    std::function<bool(Element&)> on_text_input_request;

private:
    friend class Element;
    friend class Drag;
    Drag drag_{*this};
    friend class Menu;
    // what a child's style takes from its parent that changed: nothing, only the variables, inherited properties
    enum class Inherit : std::uint8_t { None, Variables, Fields };
    struct RootSubstitutions;
    void cascade(Element& e, const ComputedStyle* parent, Inherit from_parent, RootSubstitutions& substitutions);
    const CompiledDeclaration* prepare_style(Element& e, bool match);
    void style_for(Element& e, const ComputedStyle* parent, const CompiledDeclaration* last_transition, ComputedStyle& out, RootSubstitutions* substitutions);
    [[nodiscard]] const Element* hidden_by(Element& e);  // the topmost of `e` and its parents with display none or visibility hidden; null: shown
    [[nodiscard]] bool may_hold_focus(const Element& e) const;  // focusable, enabled with its parents, and not on its way out of the tree
    void move_focus(Element* e);  // focus() without the question whether it is hidden: a press, Tab and the arrows go by what the last pass showed
    bool style_asked_ = false;  // hidden_by computes styles: what they report is left to the next pass
    // the elements a change of a state, a class or a name on `e` can give other rules (manual 13, "What a change restyles")
    void restyle_state(Element& e, std::uint8_t changed);
    void restyle_classes(Element& e, std::span<const std::string> changed);
    void restyle_name(Element& e, std::string_view name);
    bool restyle_pending_ = true;
    bool paint_pending_ = false;  // an element asked for a paint without a layout (Element::mark_paint_dirty)
    void drop_matches();
    bool dispatch_pointer(Element* target, PointerEventRef& event);
    bool dispatch_key(const KeyEvent& event, bool down);
    void restore_focus();
    void step_focus(bool backwards, bool tabs);
    void press_key(const KeyEvent& e);
    void update_virtual_list(Element& element);
    bool update_controls();
    void hide_tooltip();
    void update_tooltip(float dt);

    void refresh_media();
    void start_transitions(Element& e, const ComputedStyle& before, const ComputedStyle& after, const std::vector<Transition>& transitions);  // before and after: targets
    bool tick_transitions(Element& e, float dt);
    void set_hovered(Element* e);
    void click(Element& e, const PointerEvent& ev);
    void change(Element& e);
    void apply_binding_to_element(Element& e, const core::json::Value& v);
    void apply_element_to_binding(Element& e);
    bool refuse_binding(Element& e);
    void update_control_visuals(Element& e);
    void update_scroller(Element& view);
    void scroll_view_by(Element& view, float d, bool horizontal = false);
    void scrolled(Element& view);
    // a touch drag of a scroll view's content: clamped, elastic or unrestricted, with inertia and spring back (manual 13)
    struct TouchScroll { float start_x = 0, start_y = 0, from_x = 0, from_y = 0, low_x = 0, low_y = 0, high_x = 0, high_y = 0; float vel_x = 0, vel_y = 0, spring_x = 0, spring_y = 0; float sample_x = 0, sample_y = 0; double last_move = 0; bool moving = false, released = false; };
    void touch_scroll_move(Element& view, TouchScroll& t, float x, float y);
    void touch_scroll_animate(Element& view, TouchScroll& t, float dt);
    bool scroller_press(Element* hit, const PointerEvent& e);
    void ensure_list_items(Element& e, const core::json::Value& items);
    void dropdown_toggle(Element& e, bool open);
    bool close_dropdown_popups(Element* subtree = nullptr);
    void dropdown_apply_filter();
    void dropdown_sync_active();
    void dropdown_key_down(const KeyEvent& e);
    void dropdown_select_index(Element& dd, std::size_t choice_index);
    void update_dropdown_popup(bool initial = false);
    struct TextHit {
        std::size_t caret, start = 0, end = 0;
        bool soft = false;
        [[nodiscard]] bool upstream() const noexcept { return soft && caret == end; }
    };
    static void text_range(const Element& field, const TextHit& hit, int clicks, std::size_t& lo, std::size_t& hi);
    [[nodiscard]] const TextBlock* wrapped_block(const Element& field) const;
    [[nodiscard]] TextHit text_caret_at(const Element& target, Point local) const;
    void number_open(Element& e);
    bool number_finish(bool confirm, bool play_sound = false);  // number_moved_ tells whether its callbacks changed the tree
    bool number_edit(Element& e, std::string_view text, std::size_t caret);
    void number_key(std::string_view key);
    bool number_submit_text(Element& e, std::string_view text);
    void update_number_field(Element& e);
    bool edit_text(Element& e, std::string_view text, std::size_t caret, bool typed = false);  // false: a number field refused the text
    bool undo_text(Element& e, bool redo);  // the focused field's own typing, step by step; false with none left
    void reset_text_history(Element* focused);
    void mark_custom_style_dirty(Element& e) noexcept;
    bool send_custom_style();  // custom property changes after a cascade; true when any element heard one
    bool send_geometry();  // geometry changes after a layout; true when any element heard one
    void forget(Element* e, bool destroying = false);  // clears hovered, focused and captured pointers into a subtree about to be removed
    void structure_changed() noexcept { ++tree_revision_; }
    void sync_secure_input();
    Menu menu_{*this};
    std::unique_ptr<Element> root_;
    std::vector<Stylesheet> sheets_;
    std::size_t find_stylesheet(std::string_view name, core::ContentHash hash) const noexcept;
    void move_stylesheet_to_end(std::size_t index);
    void sheets_changed();  // after the sheets were replaced or removed: media, matches, variables and styles again
    std::uint64_t sheets_revision_ = 1;  // counts every change of the sheets
    // Every selector by its rightmost part's name, first class or type, the rest in one list; rebuilt when the sheets' revision changes.
    struct IndexedSelector { std::uint32_t sheet = 0, list = 0, rule = 0, selector = 0, specificity = 0; };
    struct StringHash { using is_transparent = void; std::size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); } };
    using SelectorBucket = std::unordered_map<std::string, std::vector<IndexedSelector>, StringHash, std::equal_to<>>;
    // A selector part left of the rightmost that names a state, class or name: its subject and how many levels down it can be (0: any).
    struct AncestorPart { const SimpleSelector* part = nullptr; const SimpleSelector* subject = nullptr; std::uint32_t depth = 0; };
    using AncestorBucket = std::unordered_map<std::string, std::vector<AncestorPart>, StringHash, std::equal_to<>>;
    struct RuleIndex {
        std::uint64_t revision = 0;
        SelectorBucket by_name, by_class, by_type;
        std::vector<IndexedSelector> rest;
        std::uint8_t subject_pseudo = 0;  // the states, classes and names of rightmost parts
        std::unordered_set<std::string, StringHash, std::equal_to<>> subject_classes, subject_names;
        std::array<std::vector<AncestorPart>, 8> ancestor_pseudo;
        AncestorBucket ancestor_classes, ancestor_names;
    };
    void reach(Element& e, std::span<const AncestorPart> parts, std::uint8_t pseudo, std::span<const std::string> classes, bool name);
    std::uint64_t media_generation_ = 0;  // counts every change of the @media outcomes
    std::vector<AncestorPart> reach_parts_;
    RuleIndex rule_index_;
    std::vector<IndexedSelector> style_hits_;
    StyleStats style_stats_, last_style_;
    void build_rule_index();
    std::uint64_t collect_matches(const Element& e, std::vector<StyleMatch>& out);
    std::vector<std::string> stylesheet_paths_;
    std::vector<std::string> markup_stylesheets_;
    std::vector<DocumentIssue> issues_;
    bool warns_ = true;
    WarnedIssues warned_issues_ = std::make_shared<std::unordered_set<std::string>>();  // each distinct issue is one warning (manual 13)
    void add_issue(DocumentIssue issue);
    void add_restyle_issue(DocumentIssue issue);  // from a cascade, which comes again: listed once
    void forget_cured_warnings(std::string_view name, const std::vector<StyleIssue>& issues);
    MeasureFunction measure_;
    CaretLocator caret_locator_;
    float width_ = 0, height_ = 0;
    float pixel_grid_ = 0;
    Insets safe_insets_{};
    LayoutStats last_layout_;
    LayoutScratch layout_scratch_;
    Element* number_field_ = nullptr;
    Element* number_popup_ = nullptr;
    double number_original_ = 0;
    float number_pad_height_ = 0;  // the open pad's height outside the compact layout
    bool number_replace_ = false;   // the opening value is selected: the first character typed replaces it
    double number_refused_until_ = -1;  // the clock until which the display shows a refused input
    Element* hovered_ = nullptr;
    Element* focused_ = nullptr;
    // the focused text field's text when it took the focus or last committed, its typing to undo and redo, a delayed field's pending edit
    struct TextStep { std::string text; std::size_t caret = 0, anchor = 0; };
    std::string text_entry_;
    std::vector<TextStep> text_undo_, text_redo_;
    bool text_typing_ = false;  // the last step was typed characters, which the next typed one joins
    Element* text_pending_ = nullptr;
    Element* text_click_element_ = nullptr;
    float text_click_x_ = 0, text_click_y_ = 0;
    std::int64_t text_click_ns_ = 0;
    double text_click_clock_ = -1.0;
    int text_click_count_ = 0;
    struct DropdownState {
        Element* owner = nullptr;
        Element* popup = nullptr;
        Element* filter_field = nullptr;
        Element* list = nullptr;
        Element* empty_label = nullptr;
        std::vector<std::string> choices;
        std::vector<std::size_t> visible;
        std::string filter;
        std::size_t active = 0;
        bool chosen = false;  // the active row was chosen with the arrow keys
        bool flipped_up = false;
        bool side_locked = false;
        bool scroll_pending = false;
    };
    DropdownState dropdown_;
    std::uint32_t window_ = 0;
    bool window_active_ = true;
    bool secure_input_active_ = false;
    bool key_taken_ = false;  // the key press_key handles found a consumer
    bool inactive_released_ = false;
    struct PointerState {
        std::uint32_t id = 0;
        Element* captured = nullptr;
        Element* pressed = nullptr;
        unsigned buttons = 0;  // that hold `pressed`, where it takes the pointer itself
        Element* touch_view = nullptr;
        float scroll_step = 0, scroll_hold = 0, drag_from_y = 0, drag_from_scroll = 0;
        int scroll_repeats = 0;
        bool scroll_horizontal = false;
        bool focused_on_press = false;
        bool field_scrollbar = false;
        bool field_dragged = false;
        int field_click_count = 0;
        float field_down_x = 0, field_down_y = 0;
        std::size_t field_sel_lo = 0, field_sel_hi = 0;
        PointerType pointer_type = PointerType::Mouse;
        bool eraser = false;
        unsigned dispatches = 0;
    };
    std::array<PointerState, 32> pointers_{};
    std::vector<Element*> forgetting_;
    bool rebuilding_ = false;  // rebuild() carries the presses of what it removes: forget() cancels none
    // Where an element stands under a rebuilt parent: its name if it has one, else its type at its children's positions.
    struct Place { std::string name, type; std::vector<std::size_t> path; };
    struct HeldPress { PointerState state; Place pressed, captured; bool active = false; };
    // What a rebuild still has to settle: the old children (alive for a cancel), the presses and the focus they held.
    struct Rebuilt { std::vector<ElementPtr> old; std::vector<HeldPress> presses; Place focus; bool focused = false; std::size_t caret = 0, anchor = 0; std::string text; bool typed = false; };  // typed: `text` waits for its Enter
    std::vector<Rebuilt> rebuilt_;
    [[nodiscard]] static Place place_of(const Element& root, const Element& e);
    [[nodiscard]] static Element* at_place(Element& root, const Place& at);
    bool settle(Rebuilt& kept, bool last);  // true when nothing is left open; `last`: what finds no element now is cancelled
    PointerState* pointer_state(std::uint32_t id);
    std::unordered_map<Element*, TouchScroll> touch_scrolls_;
    // A page of credits: it rolls by itself, eases to `to`, or stays where the player scrolled it.
    struct Glide { enum class State : std::uint8_t { Rolls, Glides, Still } state = State::Rolls; float shown = 0, to = 0; };
    std::unordered_map<Element*, Glide> glides_;
    void glide(Element& view, Glide& g, float dt);
    std::unordered_map<Element*, core::json::Value> list_items_;
    void look_under_pointer();
    Element* rests_on_ = nullptr;  // by the last layout, while rest_known_
    bool rest_known_ = false;
    Element* tooltip_element_ = nullptr;
    double tooltip_elapsed_ = 0;
    bool tooltip_visible_ = false, tooltip_suppressed_ = false, draws_tooltip_ = true;
    std::int32_t sorting_order_ = 0;
    bool modal_ = false, focus_visible_ = true;
    std::uint64_t tree_revision_ = 0;
    bool number_moved_ = false;
    bool controls_moved_ = false;  // a control pass moved a scroll offset after the layout: lay out once more
    // after callbacks since `revision`: whether `e`, which had `id`, is still in the tree (it is never dereferenced first)
    [[nodiscard]] bool still_in_tree(const Element* e, std::uint64_t id, std::uint64_t revision) const;
    double clock_ = 0;  // seconds of update()s, the touch scrolling's time
    std::unordered_map<Element*, double> scrolled_at_;  // when a view last scrolled (its overlay scrollers show a second)
    PointerEvent last_pointer_;
    bool hover_lost_ = false;  // the hovered element was removed and the pointer has not moved since
    std::shared_ptr<DataSource> source_;
    std::shared_ptr<text::LocalizationManager> localization_;
    std::shared_ptr<LocalizedAssetResolver> asset_resolver_;
    std::uint64_t localization_version_ = 0;
    bool localization_dirty_ = false;
    bool localized_assets_pending_ = false;
    std::uint64_t localized_asset_epoch_ = 0;
    struct HeldLocalizedAsset {
        const Element* element = nullptr;
        LocalizedAssetKind kind = LocalizedAssetKind::Sprite;
        ResolvedLocalizedAsset asset;
        std::string term;
        std::string resolved_raw;
        bool applied_inline = false;
        bool pending = false;
    };
    std::vector<HeldLocalizedAsset> localized_assets_;
    std::set<std::string> localized_asset_warned_;
    void release_localized_asset(Element* e, LocalizedAssetKind kind, bool clear_target, bool clear_detached_font = false);
    void release_all_localized_assets(bool clear_targets);
    std::uint64_t source_version_ = 0;
    int active_transitions_ = 0;
    bool in_pull_ = false;
    MediaContext media_ = platform_media_context();
    bool locale_set_ = false;
    bool layout_struggled_ = false;  // the geometry rounds ran out once (warned)
    bool custom_style_struggled_ = false;  // the custom-style rounds ran out once (warned)
    bool custom_style_pending_ = false;
    std::vector<std::pair<Element*, std::uint64_t>> custom_style_queue_;
    std::vector<std::vector<std::uint8_t>> media_active_;                // per sheet: whether each @media condition holds
    std::map<std::string, std::string, std::less<>> variables_;  // every sheet's variables with the active @media overrides: the fallback outside an element's scope
    std::string name_;
    friend void collect_used_tokens(const Document& doc, const Element& e, std::vector<std::pair<std::string, std::string>>& out);
    void collect_variables();
    std::vector<std::map<std::string, std::string>> media_variables_;    // per sheet: its variables with the active @media overrides, empty without any
    std::vector<std::vector<std::uint8_t>> media_active_next_;           // refresh_media's reused buffer: an unchanged update allocates nothing
    ComputedStyle style_scratch_;                                         // reused across restyles in cascade() to avoid per-element copies
    std::string var_scratch_;                                             // reused across var() substitutions in style_for()
    std::vector<std::pair<Element*, std::uint64_t>> hover_kept_;          // set_hovered's shared ancestors; a nested call takes its own
    struct GlyphSlot {
        bool active = false;
        Element* owner = nullptr;
        GlyphId ids[3][4] = {};
        std::uint8_t count[3] = {};
        bool has_any = false;
        std::string unknown_text[3][4];
        std::string separator = "/";
        platform::DeviceClass fixed_class = platform::DeviceClass::None;
        platform::DeviceClass resolved_class = platform::DeviceClass::None;
        bool attrs_dirty = true;
        bool labels_dirty = true;
        float built_height = 0.0f;
        std::string built_family;
        std::uint64_t built_epoch = 0;
        std::uint64_t built_font_serial = 0;
        std::uint64_t built_face_revision = 0;
        TextBlock label_blocks[4];
        TextBlock sep_block;
    };
    mutable std::vector<GlyphSlot> glyph_slots_;  // index 0 unused; 1-based handles
    std::vector<std::uint16_t> glyph_free_;
    std::uint64_t glyph_epoch_ = 0;
    bool glyphs_attrs_dirty_ = false;
    void attach_glyph(Element& e);
    void release_glyph(Element& e);
    void dirty_glyph(Element& e);
    void parse_glyph_slot(GlyphSlot& slot, const Element& e) const;
    bool update_glyphs();
    struct PendingSound {
        bool active = false;
        UiSoundEvent event = UiSoundEvent::Focus;
        const Element* element = nullptr;
        std::uint64_t element_id = 0;
        std::uint64_t element_rev = 0;
        std::string clip;
        std::string bus;
    };
    struct SoundBatch {
        Document& doc;
        explicit SoundBatch(Document& d) noexcept : doc(d) { ++doc.sound_batch_depth_; }
        ~SoundBatch() { if (--doc.sound_batch_depth_ == 0) doc.flush_pending_sound(); }
        SoundBatch(const SoundBatch&) = delete;
        SoundBatch& operator=(const SoundBatch&) = delete;
    };
    audio::VoiceHandle emit_sound(const Element* e, UiSoundEvent event, std::string_view clip, std::string_view bus);
    audio::VoiceHandle queue_sound(const Element* e, std::uint64_t id, std::uint64_t rev, UiSoundEvent event, std::string_view clip, std::string_view bus);
    void flush_pending_sound();
    void prewarm_sheet_sounds(const Stylesheet& sheet);
    UiSoundStats sound_stats_{};
    bool sounds_enabled_ = true;
    bool suppress_focus_sound_ = false;
    bool suppress_sounds_ = false;
    int sound_batch_depth_ = 0;
    PendingSound pending_sound_{};
    audio::Engine* sound_engine_ = nullptr;
};

// The runtime's default stylesheet: the control skins (jage-*) and the theme variables.
[[nodiscard]] std::string_view default_stylesheet() noexcept;

// Sorted unique (--name, resolved value) pairs referenced by `e`'s matched rules, inline declarations and inherited text properties.
void collect_used_tokens(const Document& doc, const Element& e, std::vector<std::pair<std::string, std::string>>& out);

// Arithmetic expression (+ - * / and parentheses); the three-argument form applies leading + += -= * *= / /= to `base`.
[[nodiscard]] bool eval_number_expression(std::string_view expr, double& out) noexcept;
[[nodiscard]] bool eval_number_expression(std::string_view expr, double base, double& out) noexcept;

}  // namespace jage::ui
