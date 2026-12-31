#pragma once
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/ui/element.hpp"

namespace jage::ui {

struct TimelineItem {
    std::int64_t start, end;
    std::string label;
    bool key = false;
};
struct TimelineRow {
    std::string name;
    std::vector<TimelineItem> items;  // sorted by start, so paint and hit tests visit only the visible ones
};
struct TimelineEdit {
    enum class Op { Select, Seek, Move, TrimStart, TrimEnd, Box };
    Op op;
    std::size_t row, item;
    std::int64_t at;
};

// Keep this model alive while its elements are attached; call build again after changing rows or markers.
class Timeline {
public:
    using Time = std::int64_t;
    static constexpr std::size_t ruler = SIZE_MAX;
    static constexpr Time finest = 1000;  // the narrowest visible span in nanoseconds
    Time duration = 0, playhead = 0;
    std::vector<TimelineRow> rows;
    std::vector<TimelineItem> markers;  // sorted by start
    std::set<std::pair<std::size_t, std::size_t>> selected;
    std::function<void(const TimelineEdit&)> changed;
    std::function<void(Time)> scrub;
    std::function<std::string(Time)> format;
    std::function<void()> viewed;  // a wheel or key zoomed or scrolled the view
    std::size_t focus = SIZE_MAX;
    bool read_only = false;  // the items stay where they are: a press on a row's time seeks there and a drag scrubs

    void build(Element& parent, const std::string& id);
    void show(Time first, Time length);  // a span of 0 or beyond the duration shows all of it
    void zoom(double factor, Time anchor);  // a factor above 1 narrows the view and keeps anchor in place
    void scroll(Time by);
    [[nodiscard]] Time start() const noexcept;
    [[nodiscard]] Time span() const noexcept;
    [[nodiscard]] float x(const Rect& bounds, Time at) const;
    [[nodiscard]] bool dragging() const noexcept { return active_; }
    [[nodiscard]] std::size_t examined() const noexcept { return examined_; }  // items the last paint or hit test visited

private:
    using Op = TimelineEdit::Op;
    struct Reach { bool sorted = true; std::vector<Time> ends; };
    TimelineEdit drag_{Op::Select, ruler, SIZE_MAX, 0};
    Time from_ = 0, to_ = 0, start_ = 0, span_ = 0;
    std::size_t last_ = 0;
    bool active_ = false, moved_ = false;
    float down_x_ = 0, down_y_ = 0;
    std::uint32_t pointer_ = 0;
    std::string id_;
    mutable std::size_t examined_ = 0;
    mutable std::unordered_map<std::size_t, Reach> reach_;

    [[nodiscard]] const std::vector<TimelineItem>& items_of(std::size_t row) const;
    [[nodiscard]] std::pair<std::size_t, std::size_t> visible(std::size_t row, Time from, Time to) const;
    [[nodiscard]] Time time_at(const Rect& bounds, float x) const;
    [[nodiscard]] Time pixels(const Rect& bounds, float px) const;
    void paint(std::size_t row, const Element& el, DrawList& out, const Rect& r) const;
    void pointer(std::size_t row, Element& el, const PointerEventRef& ev);
    [[nodiscard]] bool wheel(std::size_t row, Element& el, const PointerEventRef& ev);
    void key(Element& el, KeyboardEvent& ev);
    void moved_view(Element& el);
    void ticks(Element& head, const Rect& r) const;
    [[nodiscard]] Time target() const;
};

}  // namespace jage::ui
