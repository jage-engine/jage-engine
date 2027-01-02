// source: own, manual 13 "World labels"
#include "jage/ui/label_layout.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <tuple>

namespace jage::ui {
namespace {
constexpr float kCell = 48;
constexpr std::size_t kEmpty = ~std::size_t{0};

bool valid(LabelRect r) noexcept {
    return r.width >= 0 && r.height >= 0 && std::isfinite(r.x) && std::isfinite(r.y) &&
           std::isfinite(r.x + r.width) && std::isfinite(r.y + r.height);
}

bool overlaps(LabelRect a, LabelRect b) noexcept {
    return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height;
}
}  // namespace

std::unique_ptr<LabelScratch> make_label_scratch() { return std::make_unique<LabelScratch>(); }

std::size_t LabelScratch::storage_bytes() const noexcept {
    return (order.capacity() + heads_.capacity()) * sizeof(std::size_t) + entries_.capacity() * sizeof(Entry);
}

void LabelScratch::reset(LabelRect bounds) {
    bounds_ = valid(bounds) ? bounds : LabelRect{};
    const auto count = [](float size) { return static_cast<int>(std::clamp(std::ceil(size / kCell), 1.0f, 512.0f)); };
    columns_ = count(bounds_.width);
    rows_ = count(bounds_.height);
    heads_.assign(static_cast<std::size_t>(columns_ * rows_), kEmpty);
    entries_.clear();
}

LabelScratch::Cells LabelScratch::cells(LabelRect rect) const noexcept {
    const auto cell = [](float offset, int n) { return static_cast<int>(std::clamp(offset / kCell, 0.0f, static_cast<float>(n - 1))); };
    return {cell(rect.x - bounds_.x, columns_), cell(rect.y - bounds_.y, rows_),
            cell(rect.x + rect.width - bounds_.x, columns_), cell(rect.y + rect.height - bounds_.y, rows_)};
}

void LabelScratch::occupy(LabelRect rect, std::uint64_t owner) {
    if (!valid(rect) || !overlaps(rect, bounds_)) return;
    const auto area = cells(rect);
    for (int y = area.y0; y <= area.y1; ++y) for (int x = area.x0; x <= area.x1; ++x) {
        auto& head = heads_[static_cast<std::size_t>(y * columns_ + x)];
        entries_.push_back({rect, owner, head});
        head = entries_.size() - 1;
    }
}

bool LabelScratch::free(LabelRect rect, float margin, std::uint64_t owner) const {
    if (!valid(rect) || rect.x < bounds_.x || rect.y < bounds_.y ||
        rect.x + rect.width > bounds_.x + bounds_.width || rect.y + rect.height > bounds_.y + bounds_.height) return false;
    rect = {rect.x - margin, rect.y - margin, rect.width + margin * 2, rect.height + margin * 2};
    if (!valid(rect)) return false;
    const auto area = cells(rect);
    for (int y = area.y0; y <= area.y1; ++y) for (int x = area.x0; x <= area.x1; ++x) {
        for (auto i = heads_[static_cast<std::size_t>(y * columns_ + x)]; i != kEmpty; i = entries_[i].next) {
            const auto& item = entries_[i];
            if (owner && owner == item.owner) continue;
            if (overlaps(rect, item.rect)) return false;
        }
    }
    return true;
}

LabelPlace label_slot(const LabelBox& b, LabelRect bounds, std::uint8_t slot) noexcept {
    const float x = b.anchor.x + 0.5f * b.anchor.width, y = b.anchor.y + 0.5f * b.anchor.height;
    const float w = b.width, h = b.height;
    LabelPlace p;
    p.slot = slot;
    p.in_view = x >= bounds.x && x <= bounds.x + bounds.width && y >= bounds.y && y <= bounds.y + bounds.height;
    if (!(w > 0 && h > 0) || w > bounds.width || h > bounds.height || !valid(b.anchor) || !valid(bounds)) return p;
    if (!p.in_view) {
        if (!b.clamp) return p;
        const float cx = bounds.x + 0.5f * bounds.width, cy = bounds.y + 0.5f * bounds.height;
        const float dx = x - cx, dy = y - cy;
        const float sx = dx == 0 ? 1 : (bounds.width - w) * 0.5f / std::abs(dx);
        const float sy = dy == 0 ? 1 : (bounds.height - h) * 0.5f / std::abs(dy);
        const float t = std::min(sx, sy);
        p.edge_angle = std::atan2(dy, dx);
        p.x = cx + t * dx - w * 0.5f;
        p.y = cy + t * dy - h * 0.5f;
    } else {
        const bool both = b.side == LabelSide::AboveThenBelow || b.side == LabelSide::BelowThenAbove;
        const bool below = (b.side == LabelSide::Below || b.side == LabelSide::BelowThenAbove) != (both && (slot & 1u) != 0);
        const float line = static_cast<float>(both ? slot / 2 : slot) * (h + b.gap);
        p.x = x - w * 0.5f;
        if (b.side == LabelSide::Centre) p.y = y - h * 0.5f - line;
        else p.y = below ? b.anchor.y + b.anchor.height + b.gap + line : b.anchor.y - b.gap - h - line;
    }
    if (b.clamp) {
        p.x = std::clamp(p.x, bounds.x, std::max(bounds.x, bounds.x + bounds.width - w));
        p.y = std::clamp(p.y, bounds.y, std::max(bounds.y, bounds.y + bounds.height - h));
    }
    p.placed = std::isfinite(p.x) && std::isfinite(p.y);
    return p;
}

namespace {
void obstacles(LabelScratch& scratch, LabelRect bounds, std::span<const LabelRect> keep_out,
               bool anchors_block, std::span<const LabelBox> boxes) {
    scratch.reset(bounds);
    for (const auto& r : keep_out) scratch.occupy(r);
    if (anchors_block) for (const auto& b : boxes) if (b.anchor.width > 0 && b.anchor.height > 0) scratch.occupy(b.anchor, b.owner);
}

void snap(LabelPlace& p, float pixels) {
    if (pixels <= 0) return;
    p.x = std::round(p.x * pixels) / pixels;
    p.y = std::round(p.y * pixels) / pixels;
}

// Greedy point-feature placement, Christensen, Marks and Shieber (1995). See manual 13.
void solve(std::span<const LabelBox> boxes, std::span<const LabelRect> keep_out, const LabelRect& bounds, bool anchors_block,
                  std::span<LabelPlace> out, LabelScratch& scratch, float pixels) {
    obstacles(scratch, bounds, keep_out, anchors_block, boxes);
    auto& order = scratch.order;
    order.resize(std::min(boxes.size(), out.size()));
    std::iota(order.begin(), order.end(), std::size_t{0});
    const auto rank = [&](std::size_t i) {
        const auto& b = boxes[i];
        return std::tuple{b.priority, !b.incumbent, std::isfinite(b.depth) ? b.depth : 0, b.id, i};
    };
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return rank(a) < rank(b); });
    for (const auto i : order) {
        const auto& b = boxes[i];
        if (b.suppressed) { out[i] = {}; continue; }
        const auto attempt = [&](std::uint8_t slot) {
            auto& p = out[i];
            p = label_slot(b, bounds, slot);
            snap(p, pixels);
            const LabelRect area{p.x, p.y, b.width, b.height};
            if (p.placed) p.placed = scratch.free(area, std::max(0.0f, b.margin), b.owner);
            if (p.placed) scratch.occupy(area);
            return p.placed;
        };
        if (b.incumbent && b.held_slot <= b.moves && attempt(b.held_slot)) continue;
        for (unsigned k = 0; k <= b.moves; ++k) if (attempt(static_cast<std::uint8_t>(k))) break;
    }
}

float ease(float fraction) noexcept { return fraction * fraction * (3 - 2 * fraction); }

void advance(const LabelBox& b, LabelMotion& m, LabelPlace raw, LabelRect bounds, const LabelTiming& t, float dt, bool settle) {
    if (settle) {
        m = {};
        m.slot = raw.slot;
        m.shown = raw.placed;
        m.opacity = raw.placed ? 1.0f : 0.0f;
        m.visible = raw;
        return;
    }
    m.lock = std::max(0.0f, m.lock - dt);
    m.free_for = raw.placed ? m.free_for + dt : 0;
    m.blocked_for = raw.placed ? 0 : m.blocked_for + dt;
    m.lost_for = raw.placed && raw.slot != m.slot ? m.lost_for + dt : 0;
    if (m.shown != raw.placed && m.lock == 0 &&
        (raw.placed ? m.free_for >= t.show_after : m.blocked_for >= t.hide_after)) {
        m.shown = raw.placed;
        m.lock = t.show_after + t.hide_after;
        if (m.shown) {
            m.slot = raw.slot;
            m.glide = 0;
        }
    }
    const float step = t.fade > 0 ? dt / t.fade : 1;
    m.opacity = std::clamp(m.opacity + (m.shown ? step : -step), 0.0f, 1.0f);
    auto held = label_slot(b, bounds, m.slot);
    if (m.shown && raw.placed && raw.slot != m.slot && m.lost_for >= t.move_after) {
        m.dx = held.x - raw.x + m.dx * ease(m.glide);
        m.dy = held.y - raw.y + m.dy * ease(m.glide);
        m.slot = raw.slot;
        m.lost_for = 0;
        m.glide = 1;
        held = raw;
    }
    m.glide = t.glide > 0 ? std::max(0.0f, m.glide - dt / t.glide) : 0;
    held.x += m.dx * ease(m.glide);
    held.y += m.dy * ease(m.glide);
    m.visible = held;
    m.visible.placed = held.placed && m.opacity > 0;
}
}  // namespace

void place_labels(std::span<const LabelBox> boxes, std::span<const LabelRect> keep_out, const LabelRect& bounds, bool anchors_block,
                  std::span<LabelPlace> out, LabelScratch& scratch) {
    solve(boxes, keep_out, bounds, anchors_block, out, scratch, 0);
}

void advance_labels(std::span<LabelBox> boxes, std::span<LabelMotion* const> motions, std::span<const LabelRect> keep_out,
                    LabelRect bounds, bool anchors_block, const LabelTiming& timing, float dt, float pixels, bool settle,
                    std::span<LabelPlace> destinations, LabelScratch& scratch) {
    if (boxes.size() > motions.size() || boxes.size() > destinations.size()) return;
    for (std::size_t i = 0; i < boxes.size(); ++i) {
        boxes[i].incumbent = !settle && motions[i]->shown;
        boxes[i].held_slot = motions[i]->slot;
    }
    solve(boxes, keep_out, bounds, anchors_block, destinations, scratch, pixels);
    // Fades and glides can occupy different cells from the destinations.
    obstacles(scratch, bounds, keep_out, anchors_block, boxes);
    for (const auto i : scratch.order) {
        const auto& b = boxes[i];
        auto& m = *motions[i];
        advance(b, m, destinations[i], bounds, timing, std::max(0.0f, dt), settle);
        auto& p = m.visible;
        if (!p.placed) continue;
        snap(p, pixels);
        const LabelRect area{p.x, p.y, b.width, b.height};
        if (!scratch.free(area, 0, b.owner)) {
            p.placed = false;
            m.recovery = timing.show_after;
        } else if (m.recovery > 0) {
            m.recovery = std::max(0.0f, m.recovery - dt);
            p.placed = false;
        } else {
            scratch.occupy(area);
        }
    }
}

}  // namespace jage::ui
