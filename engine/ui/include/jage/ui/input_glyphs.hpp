#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "jage/platform/window.hpp"
#include "jage/ui/canvas.hpp"

// Input prompt glyph sets and vector drawing (manual 13, "Input glyphs").
namespace jage::ui {

enum class GlyphId : std::uint16_t {
    None = 0,
    KeyFirst = 1,
    MouseLeft = 256,
    MouseRight,
    MouseMiddle,
    MouseBack,
    MouseForward,
    MouseMove,
    MouseMoveX,
    MouseMoveY,
    MouseWheel,
    MouseWheelX,
    PadSouth = 512,
    PadEast,
    PadWest,
    PadNorth,
    PadLeftShoulder,
    PadRightShoulder,
    PadBack,
    PadStart,
    PadGuide,
    PadLeftStickPress,
    PadRightStickPress,
    PadDpadUp,
    PadDpadRight,
    PadDpadDown,
    PadDpadLeft,
    PadDpad,
    PadDpadX,
    PadDpadY,
    PadLeftTrigger,
    PadRightTrigger,
    PadLeftStick,
    PadLeftStickX,
    PadLeftStickY,
    PadLeftStickUp,
    PadLeftStickDown,
    PadLeftStickLeft,
    PadLeftStickRight,
    PadRightStick,
    PadRightStickX,
    PadRightStickY,
    PadRightStickUp,
    PadRightStickDown,
    PadRightStickLeft,
    PadRightStickRight,
    TouchTap = 768,
    TouchHold,
    TouchDrag,
    NativeKeyFirst = 1024,
    Count = 1088
};

[[nodiscard]] constexpr GlyphId key_glyph(platform::Key k) noexcept {
    const auto v = static_cast<std::uint16_t>(k);
    return (v >= 1 && v < static_cast<std::uint16_t>(platform::Key::Count))
        ? static_cast<GlyphId>(static_cast<std::uint16_t>(GlyphId::KeyFirst) + v - 1)
        : GlyphId::None;
}

[[nodiscard]] std::string_view glyph_name(GlyphId id) noexcept;
[[nodiscard]] GlyphId glyph_named(std::string_view name) noexcept;
[[nodiscard]] GlyphId native_key_glyph(std::uint32_t code) noexcept;

enum class GlyphForm : std::uint8_t {
    Text,
    KeyCap,
    KeyCapWide,
    KeyCapTall,
    Round,
    Pill,
    Bumper,
    Trigger,
    Stick,
    StickPress,
    StickAxis,
    StickDirection,
    Dpad,
    DpadAxis,
    DpadArm,
    Centre,
    Mouse,
    MouseButton,
    MouseWheel,
    Touch
};

enum class GlyphSymbol : std::uint8_t {
    None,
    Cross,
    Circle,
    Square,
    Triangle,
    ArrowUp,
    ArrowRight,
    ArrowDown,
    ArrowLeft,
    ArrowsX,
    ArrowsY,
    Left,
    Right,
    Middle,
    Lit0,
    Lit1,
    Lit2,
    Lit3
};

struct GlyphDef {
    GlyphForm form = GlyphForm::Text;
    GlyphSymbol symbol = GlyphSymbol::None;
    char label[14] = {};
};
static_assert(sizeof(GlyphDef) == 16, "GlyphDef is 16 bytes");

struct GlyphRegion {
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
};

class GlyphSet {
public:
    enum class Kind : std::uint8_t { Empty, KeyboardMouse, Letters };

    constexpr explicit GlyphSet(Kind kind, std::string_view name) noexcept : kind_(kind), name_(name) {}

    [[nodiscard]] std::string_view name() const noexcept { return name_; }
    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] bool has(GlyphId id) const noexcept;
    [[nodiscard]] const GlyphDef& def(GlyphId id) const noexcept;
    [[nodiscard]] std::string_view text(GlyphId id) const noexcept;
    [[nodiscard]] const TextureRef* atlas() const noexcept { return nullptr; }
    [[nodiscard]] GlyphRegion region(GlyphId id) const noexcept { (void)id; return {}; }
    [[nodiscard]] float aspect(GlyphId id) const noexcept;

private:
    Kind kind_ = Kind::Empty;
    std::string_view name_;
};

[[nodiscard]] const GlyphSet& builtin_glyph_set(std::string_view name) noexcept;
[[nodiscard]] std::span<const std::string_view> builtin_glyph_sets() noexcept;
void use_glyph_set(platform::DeviceClass cls, std::uint8_t variant, std::shared_ptr<const GlyphSet> set);
[[nodiscard]] const GlyphSet& glyph_set(platform::DeviceClass cls, std::uint8_t variant = 0) noexcept;
[[nodiscard]] std::uint64_t glyph_set_epoch() noexcept;
[[nodiscard]] std::uint64_t key_label_epoch() noexcept;
void reset_glyph_sets() noexcept;

struct GlyphStyle {
    Color ink{1, 1, 1, 1};
    Color fill{0, 0, 0, 0};
    float stroke = 0;
};

void draw_glyph(DrawList& out, const FontSet& fonts, const GlyphSet& set, GlyphId id, const Rect& box, const GlyphStyle& style);
void draw_glyph(DrawList& out, const FontSet* fonts, const GlyphSet& set, GlyphId id, const Rect& box, const GlyphStyle& style,
                const TextBlock* cached_label = nullptr, std::string_view fallback_text = {}, std::string_view font_family = {});
[[nodiscard]] float glyph_width(const FontSet& fonts, const GlyphSet& set, GlyphId id, float height);
[[nodiscard]] float glyph_width(const FontSet* fonts, const GlyphSet& set, GlyphId id, float height, std::string_view fallback_text = {});
[[nodiscard]] std::string_view glyph_display_label(const GlyphSet& set, GlyphId id, std::string_view fallback_text = {}) noexcept;

void prepare_key_labels() noexcept;  // warm the current layout without invalidating unchanged labels
void refresh_key_labels() noexcept;
using KeyLabelProvider = std::string (*)(platform::Key);
void set_key_label_provider(KeyLabelProvider provider) noexcept;

struct InputGlyphStats {
    std::uint64_t label_builds = 0;
    std::uint64_t relayouts = 0;
};
[[nodiscard]] InputGlyphStats input_glyph_stats() noexcept;
void reset_input_glyph_stats() noexcept;

namespace detail {
void note_glyph_label_build() noexcept;
void note_glyph_relayout() noexcept;
void build_glyph_label_block(std::string_view text, const FontSet& fonts, float height, float max_width,
                             std::string_view font_family, TextBlock& out);
void draw_glyph_label_centered(DrawList& out, const FontSet& fonts, const TextBlock& block, const Rect& r, const Color& ink);
}  // namespace detail

}  // namespace jage::ui
