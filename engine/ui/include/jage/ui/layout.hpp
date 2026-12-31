#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

#include "jage/core/lifetime.hpp"
#include "jage/ui/element.hpp"

// The flexbox layout engine, on the CSS box model (CSS Flexible Box Layout 1); leaves are sized by a measure callback.
namespace jage::ui {

struct TextBlock;
struct MeasureRequest {
    const Element* element;
    float available_width, available_height;
    bool width_definite, height_definite;
    const TextBlock** text_block = nullptr;  // editing borrows the measured lines until the next measure or paint
};
struct MeasureResult { float width = 0, height = 0, baseline = 0; };
using MeasureFunction = std::function<MeasureResult(const MeasureRequest&)>;

// measures: leaf measurement requests; evaluations: the distinct ones the measure function answered (equal requests in a pass share one answer);
// grid_cells: the cells grid placement looked at for a free place
struct LayoutStats { std::uint32_t elements = 0, measures = 0, evaluations = 0; std::uint64_t grid_cells = 0; };

// The layout's working memory: its caches and per-level arrays keep their capacity, so a relayout of a tree laid out before
// allocates nothing. One per document, used on one thread at a time; a measure callback must not lay out with the same scratch.
class LayoutScratch {
public:
    LayoutScratch();
    ~LayoutScratch();
    LayoutScratch(LayoutScratch&&) noexcept;
    LayoutScratch& operator=(LayoutScratch&&) noexcept;
    LayoutScratch(const LayoutScratch&) = delete;
    LayoutScratch& operator=(const LayoutScratch&) = delete;
    [[nodiscard]] std::size_t bytes() const noexcept;  // the capacity it holds: grows to the largest tree laid out, never shrinks
    [[nodiscard]] std::uint64_t cache_lookups() const noexcept;  // measure and extent cache lookups of the last layout
    [[nodiscard]] std::uint64_t cache_probes() const noexcept;   // the slots those lookups visited
    struct Impl;  // defined in layout.cpp
private:
    friend LayoutStats layout(Element&, float, float, const MeasureFunction&, float, LayoutScratch&);
    std::unique_ptr<Impl> impl_;
};

// Lays out the subtree of `root` into width x height (its border box); a null `measure` uses 8 x 16 px per character.
// pixels_per_point > 0 rounds the boxes' edges to that pixel grid, measured leaves ceiled to it first.
LayoutStats layout(Element& root, float width, float height, const MeasureFunction& measure = nullptr, float pixels_per_point = 0);
LayoutStats layout(Element& root, float width, float height, const MeasureFunction& measure, float pixels_per_point, LayoutScratch& scratch);

// A position in layout units rounded to the pixel grid of pixels_per_point as the layout rounds a box's absolute edges.
[[nodiscard]] float round_to_pixel_grid(double value, double pixels_per_point) noexcept;

// The width an element's own text wraps at: the one the layout measured it with, not that of its box on the pixel grid.
[[nodiscard]] float text_wrap_width(const Element& element) noexcept;

// The ScrollView an element scrolls with: its nearest scroll container (a ScrollView, a virtual ListView, a multiline field,
// an element with overflow: scroll) when that is a ScrollView, else null.
[[nodiscard]] Element* enclosing_scroll_view(const Element& element) noexcept;

// One participant inside a stacking context, ordered back-to-front (paint order; hit-testing walks in reverse).
struct StackingEntry {
    const Element* element = nullptr;
    bool is_stacking_context = false;
    std::int32_t z_index = 0;
};
[[nodiscard]] bool creates_stacking_context(const Element& element) noexcept;
[[nodiscard]] bool needs_stacking_sort(const Element& sc) noexcept;
void collect_stacking_context(const Element& sc, std::vector<StackingEntry>& out);

// Hit test in world coordinates: the topmost pickable element under the point (null when none).
[[nodiscard]] Element* pick(Element& root JAGE_LIFETIMEBOUND, float x, float y);

}  // namespace jage::ui
