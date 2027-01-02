#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace jage::ui {

enum class LabelSide : std::uint8_t { Above, Below, Centre, AboveThenBelow, BelowThenAbove };
enum class LabelEdge : std::uint8_t { Leave, Clamp };
enum class LabelOcclusion : std::uint8_t { None, Fade, Hide };

struct LabelRect { float x = 0, y = 0, width = 0, height = 0; };
struct LabelBox {
    LabelRect anchor;
    float depth = 0, width = 0, height = 0, gap = 0, margin = 0;
    LabelSide side = LabelSide::Above;
    std::uint8_t priority = 128, moves = 0;
    bool clamp = false, incumbent = false, suppressed = false;
    std::uint8_t held_slot = 0;
    std::uint64_t owner = 0, id = 0;
};
struct LabelPlace {
    float x = 0, y = 0;
    std::uint8_t slot = 0;
    bool placed = false, in_view = false;
    float edge_angle = 0;
};
struct LabelTiming { float show_after = 0.30f, hide_after = 0.20f, move_after = 0.60f, fade = 0.15f, glide = 0.20f; };

struct LabelMotion {
    LabelPlace visible{};
    float opacity = 0, free_for = 0, blocked_for = 0, lost_for = 0, lock = 0;
    float glide = 0, dx = 0, dy = 0, recovery = 0;
    bool shown = false;
    std::uint8_t slot = 0;
};

class LabelScratch {
public:
    [[nodiscard]] std::size_t storage_bytes() const noexcept;
    void reset(LabelRect bounds);
    void occupy(LabelRect rect, std::uint64_t owner = 0);
    [[nodiscard]] bool free(LabelRect rect, float margin, std::uint64_t owner) const;
    std::vector<std::size_t> order;

private:
    struct Entry { LabelRect rect; std::uint64_t owner; std::size_t next; };
    struct Cells { int x0, y0, x1, y1; };
    [[nodiscard]] Cells cells(LabelRect rect) const noexcept;
    LabelRect bounds_;
    int columns_ = 0, rows_ = 0;
    std::vector<std::size_t> heads_;
    std::vector<Entry> entries_;
};

[[nodiscard]] LabelPlace label_slot(const LabelBox& box, LabelRect bounds, std::uint8_t slot) noexcept;
void place_labels(std::span<const LabelBox> boxes, std::span<const LabelRect> keep_out, const LabelRect& bounds, bool anchors_block,
                  std::span<LabelPlace> out, LabelScratch& scratch);
[[nodiscard]] std::unique_ptr<LabelScratch> make_label_scratch();

// One motion per box, kept by the caller across frames. The result is in motion.visible.
void advance_labels(std::span<LabelBox> boxes, std::span<LabelMotion* const> motions, std::span<const LabelRect> keep_out,
                    LabelRect bounds, bool anchors_block, const LabelTiming& timing, float dt, float pixels, bool settle,
                    std::span<LabelPlace> destinations, LabelScratch& scratch);

}  // namespace jage::ui
