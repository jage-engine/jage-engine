#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/window.hpp"

// Style model: the cascade resolves a ComputedStyle; lengths are pixels, percent of the parent's box, or auto.
namespace jage::ui {

enum class LengthUnit : std::uint8_t { Auto, Px, Percent };
struct Length {
    LengthUnit unit = LengthUnit::Auto;
    float value = 0;
    [[nodiscard]] static Length px(float v) noexcept { return Length{LengthUnit::Px, v}; }
    [[nodiscard]] static Length percent(float v) noexcept { return Length{LengthUnit::Percent, v}; }
    [[nodiscard]] bool is_auto() const noexcept { return unit == LengthUnit::Auto; }
    [[nodiscard]] float resolve(float reference, float fallback = 0) const noexcept { return unit == LengthUnit::Px ? value : unit == LengthUnit::Percent ? reference * value / 100.0f : fallback; }
    bool operator==(const Length& o) const noexcept { return unit == o.unit && value == o.value; }
};

struct Color {
    float r = 0, g = 0, b = 0, a = 1;
    [[nodiscard]] static Color rgba(float r, float g, float b, float a = 1) noexcept { return Color{r, g, b, a}; }
    [[nodiscard]] static Color transparent() noexcept { return Color{0, 0, 0, 0}; }
    [[nodiscard]] std::uint32_t packed() const noexcept;  // RGBA8, R in the low byte
    bool operator==(const Color& o) const noexcept { return r == o.r && g == o.g && b == o.b && a == o.a; }
};
[[nodiscard]] bool parse_color(std::string_view text, Color& out);  // #rgb, #rrggbb, #rrggbbaa, rgb(), rgba(), named
[[nodiscard]] std::string color_text(const Color& c);

enum class Display : std::uint8_t { Flex, None, Grid };
enum class FlexDirection : std::uint8_t { Row, RowReverse, Column, ColumnReverse };
enum class FlexWrap : std::uint8_t { NoWrap, Wrap, WrapReverse };
enum class Justify : std::uint8_t { FlexStart, FlexEnd, Center, SpaceBetween, SpaceAround, SpaceEvenly };
enum class Align : std::uint8_t { Auto, FlexStart, FlexEnd, Center, Stretch, Baseline };
enum class AlignContent : std::uint8_t { FlexStart, FlexEnd, Center, Stretch, SpaceBetween, SpaceAround, SpaceEvenly };
enum class GridTrackUnit : std::uint8_t { Px, Percent, Fr, Auto, MinContent, MaxContent };
enum class GridRepeatMode : std::uint8_t { None, AutoFill, AutoFit };
enum class GridAutoFlow : std::uint8_t { Row, Column, RowDense, ColumnDense };
enum class GridLineKind : std::uint8_t { Auto, Line, Span };
enum class GradientKind : std::uint8_t { None, Linear, Radial };
enum class RadialShape : std::uint8_t { Ellipse, Circle };
enum class RadialExtent : std::uint8_t { ClosestSide, FarthestSide, ClosestCorner, FarthestCorner };

struct GridBreadth {
    GridTrackUnit unit = GridTrackUnit::Auto;
    float value = 0;
    bool operator==(const GridBreadth&) const = default;
};

struct GridTrack {
    GridBreadth min_breadth{GridTrackUnit::Auto, 0};
    GridBreadth max_breadth{GridTrackUnit::Auto, 0};
    bool is_minmax = false;
    bool operator==(const GridTrack&) const = default;
};

struct GridTrackList {
    std::vector<GridTrack> before;
    GridRepeatMode auto_repeat = GridRepeatMode::None;
    std::vector<GridTrack> repeat_tracks;
    std::vector<GridTrack> after;
    [[nodiscard]] bool empty() const noexcept { return before.empty() && auto_repeat == GridRepeatMode::None && after.empty(); }
    bool operator==(const GridTrackList&) const = default;
};

struct GridLine {
    GridLineKind kind = GridLineKind::Auto;
    std::int32_t value = 0;
    bool operator==(const GridLine&) const = default;
};

struct BoxShadow {
    float offset_x = 0, offset_y = 0, blur = 0, spread = 0;
    Color color{0, 0, 0, 0.5f};
    bool has_color = false;
    bool inset = false;
    bool operator==(const BoxShadow&) const = default;
};

struct GradientStop {
    Color color;
    float position = -1.0f;
    bool has_position = false;
    bool is_px = false;
    bool operator==(const GradientStop&) const = default;
};

struct BackgroundGradient {
    GradientKind kind = GradientKind::None;
    float angle_deg = 180.0f;
    std::int8_t to_x = 0;
    std::int8_t to_y = 0;
    RadialShape radial_shape = RadialShape::Ellipse;
    RadialExtent radial_extent = RadialExtent::FarthestCorner;
    Length center_x = Length::percent(50.0f);
    Length center_y = Length::percent(50.0f);
    bool repeating = false;
    std::vector<GradientStop> stops;
    [[nodiscard]] bool valid() const noexcept { return kind != GradientKind::None && stops.size() >= 2; }
    bool operator==(const BackgroundGradient&) const = default;
};
enum class Position : std::uint8_t { Relative, Absolute };
enum class Overflow : std::uint8_t { Visible, Hidden, Scroll };
enum class Visibility : std::uint8_t { Visible, Hidden };
enum class TextAlign : std::uint8_t { Left, Center, Right, Justify };
enum class VerticalAlign : std::uint8_t { Top, Middle, Bottom };
enum class WhiteSpace : std::uint8_t { Normal, NoWrap, Pre };
enum class TextOverflow : std::uint8_t { Clip, Ellipsis };
enum class OverflowWrap : std::uint8_t { Normal, Anywhere };  // CSS overflow-wrap: normal keeps words whole (they overflow), anywhere splits them
enum class LineBreakMode : std::uint8_t { Strict, Normal, Loose, Anywhere };  // CSS line-break: kinsoku strictness for Chinese and Japanese, anywhere breaks after every character
enum class FontStyle : std::uint8_t { Normal, Italic };
enum class TextDirection : std::uint8_t { Auto, Ltr, Rtl };
enum class ScaleMode : std::uint8_t { StretchToFill, ScaleToFit, ScaleAndCrop };
enum class SliceRepeat : std::uint8_t { Stretch = 0, Repeat = 1, Round = 2 };
enum class Easing : std::uint8_t { Linear, EaseIn, EaseOut, EaseInOut };

struct Transition { std::string property; float duration = 0; float delay = 0; Easing easing = Easing::EaseInOut; bool operator==(const Transition&) const = default; };

struct UiStyleSounds {
    std::string focus;
    std::string press;
    std::string confirm;
    std::string cancel;
    std::string bus;
    std::uint8_t declared = 0;  // bitmask: 1 focus, 2 press, 4 confirm, 8 cancel, 16 bus
    [[nodiscard]] bool empty() const noexcept { return declared == 0 && focus.empty() && press.empty() && confirm.empty() && cancel.empty() && bus.empty(); }
    bool operator==(const UiStyleSounds&) const = default;
};

struct SharedUiSounds {
    std::shared_ptr<const UiStyleSounds> ptr;
    [[nodiscard]] const UiStyleSounds* get() const noexcept { return ptr.get(); }
    [[nodiscard]] const UiStyleSounds* operator->() const noexcept { return ptr.get(); }
    [[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(ptr); }
    void reset() noexcept { ptr.reset(); }
    bool operator==(const SharedUiSounds& o) const noexcept {
        if (ptr == o.ptr) return true;
        const bool ae = !ptr || ptr->empty(), be = !o.ptr || o.ptr->empty();
        if (ae && be) return true;
        return ptr && o.ptr && *ptr == *o.ptr;
    }
};

struct ComputedStyle {
    // box
    Display display = Display::Flex;
    Position position = Position::Relative;
    Length width, height, min_width, min_height, max_width, max_height;
    Length left, top, right, bottom;
    Length margin[4] = {Length::px(0), Length::px(0), Length::px(0), Length::px(0)};  // top, right, bottom, left; auto only when declared
    float padding[4] = {0, 0, 0, 0};  // pixels; a percentage side holds what the last layout resolved
    Length padding_declared[4] = {Length::px(0), Length::px(0), Length::px(0), Length::px(0)};  // a percentage of the containing block's width
    float border_width[4] = {0, 0, 0, 0};
    float border_radius[4] = {0, 0, 0, 0};  // top-left, top-right, bottom-right, bottom-left
    // flex
    FlexDirection flex_direction = FlexDirection::Column;  // a panel's parts stand one below the other; CSS's initial value is row
    FlexWrap flex_wrap = FlexWrap::NoWrap;
    Justify justify_content = Justify::FlexStart;
    Align align_items = Align::Stretch;
    Align align_self = Align::Auto;
    AlignContent align_content = AlignContent::Stretch;
    float flex_grow = 0, flex_shrink = 1;
    Length flex_basis;
    float aspect_ratio = 0;  // 0: auto, > 0: width / height
    Length row_gap = Length::px(0), column_gap = Length::px(0);
    // grid
    GridTrackList grid_template_columns, grid_template_rows;
    std::vector<GridTrack> grid_auto_columns, grid_auto_rows;
    GridAutoFlow grid_auto_flow = GridAutoFlow::Row;
    GridLine grid_column_start, grid_column_end, grid_row_start, grid_row_end;
    Align justify_items = Align::Stretch;
    Align justify_self = Align::Auto;
    // stacking
    std::int32_t z_index = 0;
    bool z_index_auto = true;
    // paint
    Color background_color = Color::transparent();
    Color border_color[4] = {Color::transparent(), Color::transparent(), Color::transparent(), Color::transparent()};  // top, right, bottom, left
    std::string background_image;   // asset path or atlas key, resolved by the canvas
    BackgroundGradient background_gradient;
    std::vector<BoxShadow> box_shadows;
    float background_slice[4] = {0, 0, 0, 0};  // nine-slice insets: top, right, bottom, left (pixels of the image)
    bool background_slice_set = false;         // a style set the insets, zeros too: they replace a sprite's border
    SliceRepeat background_slice_repeat[2] = {SliceRepeat::Stretch, SliceRepeat::Stretch};  // horizontal, vertical tiling of edges and middle
    float background_slice_scale = 1;          // the insets drawn at this many layout pixels per image pixel (Unity's -unity-slice-scale)
    float background_size[2] = {0, 0};         // a tile's width and height in pixels (0: auto, the box)
    bool background_repeat[2] = {false, false};  // tiles repeat along x and y from the box's top left
    ScaleMode background_scale = ScaleMode::StretchToFill;
    Color tint = Color::rgba(1, 1, 1, 1);
    float opacity = 1;
    float rotate = 0;                  // degrees clockwise about transform-origin (CSS rotate); paint and picking follow
    Length translate_x = Length::px(0), translate_y = Length::px(0);  // CSS translate: percentages of the element's own size
    float scale_x = 1, scale_y = 1;    // CSS scale about transform-origin, applied before rotate; paint and picking follow
    Length transform_origin_x = Length::percent(50), transform_origin_y = Length::percent(50);
    float tooltip_delay = 0.5f;
    Overflow overflow = Overflow::Visible;
    Visibility visibility = Visibility::Visible;
    // text (inherited)
    Color color = Color::rgba(0, 0, 0, 1);
    float font_size = 14;
    std::string font_family;
    FontStyle font_style = FontStyle::Normal;
    int font_weight = 400;
    float line_height = 0;          // 0: 1.25 em, negative: the face's line spacing (font-metrics)
    float letter_spacing = 0;
    TextAlign text_align = TextAlign::Left;
    VerticalAlign vertical_align = VerticalAlign::Top;
    WhiteSpace white_space = WhiteSpace::Normal;
    TextOverflow text_overflow = TextOverflow::Clip;  // ellipsis: a line that does not fit ends in "..." (overflow hidden, no wrap)
    OverflowWrap overflow_wrap = OverflowWrap::Normal;
    LineBreakMode line_break = LineBreakMode::Strict;
    std::string language;           // BCP 47, from the lang attribute; inherited
    TextDirection direction = TextDirection::Auto;
    bool text_shadow = false;
    Color text_shadow_color = Color::rgba(0, 0, 0, 0.5f);
    float text_shadow_offset[2] = {1, 1};
    float text_outline = 0;
    Color text_outline_color = Color::rgba(0, 0, 0, 1);
    char32_t password_mask = U'\u2022';  // the glyph a password field shows per grapheme cluster
    // behaviour
    std::vector<Transition> transitions;
    // the custom properties in scope (inherited, CSS Custom Properties 1): declared on the element or an ancestor
    std::shared_ptr<const std::map<std::string, std::string, std::less<>>> variables;
    std::string cursor;
    // theme sound items (inherited, copy-on-write): clip path, asset id, sound group id, or empty for silence
    SharedUiSounds sounds;

    [[nodiscard]] float horizontal_padding_border() const noexcept { return padding[1] + padding[3] + border_width[1] + border_width[3]; }
    [[nodiscard]] float vertical_padding_border() const noexcept { return padding[0] + padding[2] + border_width[0] + border_width[2]; }
    bool operator==(const ComputedStyle&) const = default;  // variables compare as pointers
};

// Where a text says something: the line and the character in it, from 1.
struct TextPlace { int line = 1, column = 1; };
[[nodiscard]] TextPlace text_place(std::string_view text, std::size_t at) noexcept;
// What an issue of a markup file or a stylesheet is about.
enum class IssueKind : std::uint8_t { Syntax, Element, Attribute, Value, Property, Selector, Class, Term, File };
[[nodiscard]] std::string_view issue_kind_name(IssueKind kind) noexcept;

// One declaration as parsed: property name and the raw value text (variables already substituted).
struct Declaration { std::string property, value, source; };  // source: the text before var() substitution, kept when it had a var()

// Typed property identifier parsed once per declaration at sheet load or inline write (no string lookup during update).
enum class PropertyId : std::uint8_t {
    Unknown = 0,
    Display, Position, Width, Height, MinWidth, MinHeight, MaxWidth, MaxHeight,
    Left, Top, Right, Bottom,
    Margin, MarginTop, MarginRight, MarginBottom, MarginLeft,
    Padding, PaddingTop, PaddingRight, PaddingBottom, PaddingLeft,
    BorderWidth, BorderTopWidth, BorderRightWidth, BorderBottomWidth, BorderLeftWidth,
    BorderRadius, BorderTopLeftRadius, BorderTopRightRadius, BorderBottomRightRadius, BorderBottomLeftRadius,
    FlexDirection, FlexWrap, JustifyContent, AlignItems, AlignSelf, AlignContent, FlexGrow, FlexShrink, FlexBasis, Flex,
    BackgroundColor, BorderColor, BorderTopColor, BorderRightColor, BorderBottomColor, BorderLeftColor,
    BackgroundImage, BackgroundSlice, BackgroundSliceScale, BackgroundSliceRepeat, BackgroundSize, BackgroundRepeat, BackgroundScale,
    Tint, Opacity, Rotate, Translate, Scale, TransformOrigin, TooltipDelay, Overflow, Visibility,
    Color, FontSize, FontFamily, FontStyle, FontWeight, LineHeight, LetterSpacing,
    TextAlign, VerticalAlign, WhiteSpace, TextOverflow, OverflowWrap, LineBreak, Lang, Direction,
    TextShadow, TextOutline, TextOutlineColor, PasswordMask, Transition, Cursor,
    SoundFocus, SoundPress, SoundConfirm, SoundCancel, SoundBus,
    AspectRatio, Gap, RowGap, ColumnGap, ZIndex, BoxShadow,
    GridTemplateColumns, GridTemplateRows, GridAutoColumns, GridAutoRows, GridAutoFlow,
    GridColumn, GridColumnStart, GridColumnEnd, GridRow, GridRowStart, GridRowEnd,
    JustifyItems, JustifySelf
};

enum class SetterKind : std::uint8_t { Invalid = 0, Typed, Inherit, Var };

// Pre-parsed declaration setter stored contiguously on a Rule or Element; strings, transitions and var() sources live in side vectors indexed by aux.
struct CompiledDeclaration {
    PropertyId property = PropertyId::Unknown;
    SetterKind kind = SetterKind::Invalid;
    std::uint8_t flags = 0;       // bit 0: has_color (text-shadow/outline) or set_style (font-style); bit 1: set_weight (font-style)
    std::uint8_t enum_value = 0;  // enum value or background-repeat bitmask (bit 0: x, bit 1: y)
    union Payload {
        float f4[4];
        Length l4[4];
        Color c4[4];
        struct { float grow, shrink; Length basis; } flex;
        struct { bool enabled; float offset[2]; Color color; } text_shadow;
        struct { float width; Color color; } text_outline;
        struct { FontStyle style; int weight; } font_style;
        struct { GridLine start, end; } grid_span;
        int i;
        char32_t cp;
        std::uint32_t aux;
        struct { std::uint32_t source; int line; } var;  // of a kind Var: its text in the strings, its line in the sheet
        constexpr Payload() noexcept : f4{0, 0, 0, 0} {}
    } data{};
};

struct CompiledExtras {
    std::vector<std::vector<BoxShadow>> box_shadows;
    std::vector<BackgroundGradient> gradients;
    std::vector<GridTrackList> grid_tracks;
    void clear() noexcept { box_shadows.clear(); gradients.clear(); grid_tracks.clear(); }
};

[[nodiscard]] PropertyId parse_property_id(std::string_view property) noexcept;
// Compiles one declaration into a typed setter; for var() declarations parses PropertyId once and stores the raw source in `strings` (SetterKind::Var).
// `note` gets the line for a value it corrected (a negative background-slice becomes 0).
[[nodiscard]] bool compile_declaration(std::string_view property, std::string_view value, bool has_var, CompiledDeclaration& out,
                                       std::vector<std::string>& strings, std::vector<std::vector<Transition>>& transitions, std::string* note = nullptr,
                                       CompiledExtras* extras = nullptr);
// Applies a pre-parsed non-var() setter directly without property-name lookup or value parsing.
void apply_compiled(ComputedStyle& style, const CompiledDeclaration& decl, const ComputedStyle& parent,
                    std::span<const std::string> strings, std::span<const std::vector<Transition>> transitions,
                    const CompiledExtras* extras = nullptr);
// Applies a value text to an already-parsed PropertyId (used after var() substitution with zero property-name lookup).
[[nodiscard]] bool apply_property(ComputedStyle& style, PropertyId property, std::string_view value, const ComputedStyle& parent, std::string* note = nullptr);
// Applies a declaration to a style; false when the property or value is not understood.
[[nodiscard]] bool apply_declaration(ComputedStyle& style, std::string_view property, std::string_view value, const ComputedStyle& parent);
// Properties that inherit from the parent when no rule sets them.
[[nodiscard]] bool property_inherits(std::string_view property) noexcept;
[[nodiscard]] std::vector<std::string_view> known_properties();
// The value text a property has from a list of declarations: the last one that sets it, its part of a shorthand included
// ("margin-left" of "margin: 1px 2px" is "2px"); a var() as it was written, a null view when none does.
[[nodiscard]] std::string_view declared_value(std::span<const Declaration> declarations, std::string_view property);
[[nodiscard]] bool parse_length(std::string_view text, Length& out);
// Maps a CSS/USS `cursor` value (arrow, default, text, pointer, hand, ew-resize, ns-resize, nwse-resize, nesw-resize, move, not-allowed, crosshair, pen, pin) to platform::CursorShape.
[[nodiscard]] platform::CursorShape parse_cursor_shape(std::string_view value) noexcept;
// Clamps negative corner radii to 0 and scales all four if adjacent pairs exceed width or height (CSS Backgrounds 3, 5.5).
void resolve_corner_radii(const float in[4], float width, float height, float out[4]) noexcept;
// Elliptical inner corner radii (rx, ry) for outer corner radii inset by border widths (top, right, bottom, left), scaled to fit the padding box.
void inner_corner_radii(const float outer[4], const float widths[4], float box_width, float box_height, float rx[4], float ry[4]) noexcept;

}  // namespace jage::ui
