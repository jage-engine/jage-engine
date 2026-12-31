#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/window.hpp"
#include "jage/player/annotate.hpp"
#include "jage/ui/canvas.hpp"

// The marks of an annotation in the making, one model for the editor's Scene view and the player's overlay (manual 26, "Development annotations").
namespace jage::player::annotate {

enum class Tool : std::uint8_t { Pin = 0, Arrow, Rect, Freehand };
inline constexpr std::size_t kToolCount = 4;
[[nodiscard]] std::string_view tool_name(Tool tool) noexcept;   // "pin", "arrow", "rect", "freehand"
[[nodiscard]] std::string_view tool_title(Tool tool) noexcept;  // "Pin", "Arrow", "Rectangle", "Freehand"
[[nodiscard]] std::string_view tool_hint(Tool tool) noexcept;   // what the pointer does with it
[[nodiscard]] std::optional<Tool> tool_named(std::string_view name) noexcept;
[[nodiscard]] std::optional<Tool> tool_of_key(platform::Key key) noexcept;  // 1 to 4 in the bar's order
[[nodiscard]] platform::CursorShape tool_cursor(Tool tool) noexcept;
[[nodiscard]] std::string_view tool_cursor_style(Tool tool) noexcept;  // the same as a style value

[[nodiscard]] std::string_view text_within_limit(std::string_view text) noexcept;  // cut before the character that passes kMaxTextBytes

struct Mark {
    enum class Kind : std::uint8_t { None, Pin, Stroke };
    Kind kind = Kind::None;
    std::size_t index = 0;
    [[nodiscard]] bool operator==(const Mark&) const noexcept = default;
    [[nodiscard]] explicit operator bool() const noexcept { return kind != Kind::None; }
};

// Places are parts of the picture, 0 to 1; `width` and `height` are the picture's size on screen in points.
class Marks {
public:
    using Pick = std::function<void(float u, float v, std::optional<Pick3D>&, std::optional<PickUI>&)>;
    enum class Pressed : std::uint8_t { Nothing, Placed, Selected, Drawing };

    Tool tool = Tool::Pin;
    std::string color = "#ff4d4d";

    void set_picture(std::uint32_t width, std::uint32_t height) noexcept { picture_[0] = width; picture_[1] = height; }
    // A press on a mark selects it, elsewhere it uses the tool.
    Pressed press(float u, float v, float width, float height, const Pick& pick);
    bool drag(float u, float v, float width, float height);  // true when something on screen changed
    bool release(float u, float v, float width, float height, const Pick& pick);
    bool cancel_drag();
    [[nodiscard]] bool dragging() const noexcept { return drawing_ || moving_; }
    [[nodiscard]] const Stroke* live() const noexcept JAGE_LIFETIMEBOUND { return drawing_ && live_.has_value() ? &*live_ : nullptr; }

    [[nodiscard]] Mark at(float u, float v, float width, float height) const noexcept;  // the topmost mark within a few points
    void select(Mark mark) noexcept;
    [[nodiscard]] Mark selected() const noexcept { return selected_; }
    [[nodiscard]] const Pin* selected_pin() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const std::string* selected_note() const noexcept JAGE_LIFETIMEBOUND;
    bool set_note(std::string_view text);  // typing on one mark is one step
    bool erase_selected();
    bool undo();
    bool redo();
    void load(std::vector<Stroke> strokes, std::vector<Pin> pins);  // without a step back

    [[nodiscard]] bool empty() const noexcept { return now_.strokes.empty() && now_.pins.empty(); }
    [[nodiscard]] std::size_t count() const noexcept { return now_.strokes.size() + now_.pins.size(); }
    [[nodiscard]] const std::vector<Stroke>& strokes() const noexcept JAGE_LIFETIMEBOUND { return now_.strokes; }
    [[nodiscard]] const std::vector<Pin>& pins() const noexcept JAGE_LIFETIMEBOUND { return now_.pins; }
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }  // moves with every change of the marks or their notes

private:
    struct State { std::vector<Stroke> strokes; std::vector<Pin> pins; };
    void step();  // before a change: what Undo gives back
    void changed() noexcept { ++revision_; }
    void place_selected(float du, float dv);
    void restore(std::vector<State>& from, std::vector<State>& to);

    State now_, before_move_;
    std::vector<State> undo_, redo_;
    Mark selected_;
    std::optional<Stroke> live_;
    std::array<float, 2> start_{};
    std::array<std::uint32_t, 2> picture_{};
    std::optional<std::size_t> noting_;  // the pin whose typing the last step holds
    bool drawing_ = false, moving_ = false, moved_ = false;
    std::uint64_t revision_ = 0;
};

struct ClipFrames;

// An annotation in the making: the picture, what it was taken of, and the marks.
struct Draft {
    Annotation info;
    std::shared_ptr<const ClipFrames> clip;
    bool lost_clip = false;
    std::shared_ptr<const std::vector<std::uint8_t>> picture;  // RGBA8 of info.image
    Marks marks;
    std::string category = "look", summary;
    [[nodiscard]] bool empty() const noexcept { return marks.empty() && summary.empty(); }
};

// The draft and the last one thrown away, which Undo brings back until a new one begins.
struct DraftDesk {
    Draft draft;
    std::optional<Draft> discarded;
    bool discard();  // the picture stays, the marks and the summary go
    bool undo();
    bool redo() { return draft.marks.redo(); }
    void begun() { discarded.reset(); }
    void changed() noexcept { ++revision; }
    std::uint64_t revision = 0;  // moves when the draft was exchanged or its summary or category changed
};

// Where the picture stands in `view`: as large as it fits with its shape kept, centred.
[[nodiscard]] ui::Rect fit_picture(const ui::Rect& view, std::uint32_t width, std::uint32_t height) noexcept;
// The marks over the picture shown in `r`, with the stroke being drawn, the pins' numbers and the selected mark ringed.
void paint_marks(ui::DrawList& out, const ui::Rect& r, const Marks& marks);

}  // namespace jage::player::annotate
