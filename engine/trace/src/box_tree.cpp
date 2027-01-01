// A tree over boxes by the surface area heuristic.
// source: wald2007, own, manual 62 "The tree"
#include "jage/trace/box_tree.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace jage::trace {
namespace {
constexpr float kInf = std::numeric_limits<float>::infinity();
constexpr Box kEmpty{{kInf, kInf, kInf}, {-kInf, -kInf, -kInf}};

void grow(Box& b, const Box& by) noexcept {
    for (std::size_t c = 0; c < 3; ++c) { b.lo[c] = std::min(b.lo[c], by.lo[c]); b.hi[c] = std::max(b.hi[c], by.hi[c]); }
}
double area(const Box& b) noexcept {
    const double x = static_cast<double>(b.hi[0]) - static_cast<double>(b.lo[0]), y = static_cast<double>(b.hi[1]) - static_cast<double>(b.lo[1]), z = static_cast<double>(b.hi[2]) - static_cast<double>(b.lo[2]);
    return x < 0 ? 0 : x * y + y * z + z * x;
}
float middle(const Box& b, std::size_t axis) noexcept { return b.lo[axis] * 0.5f + b.hi[axis] * 0.5f; }

struct Range { std::uint32_t from = 0, count = 0; Box box = kEmpty; };

struct Builder {
    static constexpr std::size_t kBins = 16;
    static constexpr int kByArea = 48;  // deeper, a split halves the number of boxes
    std::span<const Box> boxes;
    std::uint32_t leaf;
    float pad;
    std::vector<BoxTree::Node>& nodes;
    std::vector<std::uint32_t>& order;
    std::vector<std::uint32_t> scratch;

    void bound(Range& r) const noexcept {
        r.box = kEmpty;
        for (std::uint32_t i = r.from; i < r.from + r.count; ++i) grow(r.box, boxes[order[i]]);
    }
    void halve(const Range& r, std::size_t axis, Range& a, Range& b) {
        std::sort(order.begin() + r.from, order.begin() + r.from + r.count, [&](std::uint32_t i, std::uint32_t k) {
            const float x = middle(boxes[i], axis), y = middle(boxes[k], axis);
            return x != y ? x < y : i < k;
        });
        a = {r.from, r.count / 2, kEmpty};
        b = {r.from + a.count, r.count - a.count, kEmpty};
        bound(a);
        bound(b);
    }
    // False: the range is a leaf.
    bool split(const Range& r, int depth, Range& a, Range& b) {
        if (r.count < 2) return false;
        std::array<float, 3> lo{kInf, kInf, kInf}, hi{-kInf, -kInf, -kInf};
        for (std::uint32_t i = r.from; i < r.from + r.count; ++i)
            for (std::size_t c = 0; c < 3; ++c) { const float m = middle(boxes[order[i]], c); lo[c] = std::min(lo[c], m); hi[c] = std::max(hi[c], m); }
        std::size_t widest = 0;
        for (std::size_t c = 1; c < 3; ++c) if (hi[c] - lo[c] > hi[widest] - lo[widest]) widest = c;
        const double whole = area(r.box);
        if (depth >= kByArea || !(hi[widest] > lo[widest]) || !(whole > 0)) {
            if (r.count <= leaf) return false;
            halve(r, widest, a, b);
            return true;
        }
        struct Bin { Box box = kEmpty; std::uint32_t count = 0; };
        std::array<std::array<Bin, kBins>, 3> bins{};
        std::array<float, 3> scale{};
        for (std::size_t c = 0; c < 3; ++c) scale[c] = hi[c] > lo[c] ? static_cast<float>(kBins) / (hi[c] - lo[c]) : 0.0f;
        const auto bin_of = [&](const Box& box, std::size_t c) { return std::min(kBins - 1, static_cast<std::size_t>(std::max(0.0f, std::min(static_cast<float>(kBins), (middle(box, c) - lo[c]) * scale[c])))); };
        for (std::uint32_t i = r.from; i < r.from + r.count; ++i) {
            const Box& box = boxes[order[i]];
            for (std::size_t c = 0; c < 3; ++c) { Bin& bin = bins[c][bin_of(box, c)]; grow(bin.box, box); ++bin.count; }
        }
        double best = std::numeric_limits<double>::infinity();
        std::size_t axis = 0, at = 0;
        for (std::size_t c = 0; c < 3; ++c) {
            if (!(hi[c] > lo[c])) continue;
            std::array<double, kBins> right{};
            Bin sum;
            for (std::size_t k = kBins - 1; k > 0; --k) { grow(sum.box, bins[c][k].box); sum.count += bins[c][k].count; right[k] = sum.count == 0 ? -1 : area(sum.box) * static_cast<double>(sum.count); }
            sum = {};
            for (std::size_t k = 1; k < kBins; ++k) {
                grow(sum.box, bins[c][k - 1].box);
                sum.count += bins[c][k - 1].count;
                if (sum.count == 0 || right[k] < 0) continue;
                const double cost = area(sum.box) * static_cast<double>(sum.count) + right[k];
                if (cost < best) { best = cost; axis = c; at = k; }
            }
        }
        if (at == 0) {
            if (r.count <= leaf) return false;
            halve(r, widest, a, b);
            return true;
        }
        if (r.count <= leaf && best + whole >= whole * static_cast<double>(r.count)) return false;
        a = {r.from, 0, kEmpty};
        b = {0, 0, kEmpty};
        for (std::uint32_t i = r.from; i < r.from + r.count; ++i) {
            const std::uint32_t k = order[i];
            if (bin_of(boxes[k], axis) < at) { order[a.from + a.count++] = k; grow(a.box, boxes[k]); }
            else { scratch[b.count++] = k; grow(b.box, boxes[k]); }
        }
        b.from = a.from + a.count;
        std::copy(scratch.begin(), scratch.begin() + b.count, order.begin() + b.from);
        return true;
    }
    void node(std::uint32_t at, const Range& whole, int depth) {
        std::array<Range, 4> part{whole};
        std::array<bool, 4> leaf_part{};
        std::size_t n = 1;
        while (n < 4) {
            std::size_t pick = 4;
            for (std::size_t i = 0; i < n; ++i) if (!leaf_part[i] && (pick == 4 || area(part[i].box) > area(part[pick].box))) pick = i;
            if (pick == 4) break;
            Range a, b;
            if (!split(part[pick], depth, a, b)) { leaf_part[pick] = true; continue; }
            part[pick] = a;
            part[n++] = b;
        }
        for (std::size_t i = 0; i < 4; ++i) {
            const Box box = i < n ? part[i].box : kEmpty;
            for (std::size_t c = 0; c < 3; ++c) { nodes[at].lo[c][i] = box.lo[c] - pad; nodes[at].hi[c][i] = box.hi[c] + pad; }
            nodes[at].first[i] = i < n ? part[i].from : BoxTree::kNone;
            nodes[at].count[i] = i < n ? part[i].count : 0;
        }
        for (std::size_t i = 0; i < n; ++i) {
            if (leaf_part[i] || part[i].count <= leaf) continue;
            const auto child = static_cast<std::uint32_t>(nodes.size());
            nodes.push_back({});
            nodes[at].first[i] = child;
            nodes[at].count[i] = 0;
            node(child, part[i], depth + 1);
        }
    }
};
}  // namespace

namespace {
// eight roundings of the largest coordinate: a ray's start, a box and their difference as floats
float pad_of(const Box& b) noexcept {
    float far = 0;
    for (std::size_t c = 0; c < 3; ++c) far = std::max({far, std::fabs(b.lo[c]), std::fabs(b.hi[c])});
    return far * 0x1p-21f;
}
}  // namespace

void BoxTree::refit(std::span<const Box> sorted) {
    if (nodes_.empty() || sorted.size() != order_.size()) return;
    bounds_ = kEmpty;
    for (const Box& b : sorted) grow(bounds_, b);
    pad_ = pad_of(bounds_);
    std::vector<Box> whole(nodes_.size());
    for (std::size_t at = nodes_.size(); at-- > 0;) {  // a node lies behind the one that holds it
        Node& n = nodes_[at];
        whole[at] = kEmpty;
        for (std::size_t i = 0; i < 4; ++i) {
            if (n.first[i] == kNone) continue;
            Box box = kEmpty;
            if (n.count[i] == 0) box = whole[n.first[i]];
            else for (std::uint32_t k = n.first[i]; k < n.first[i] + n.count[i]; ++k) grow(box, sorted[k]);
            grow(whole[at], box);
            for (std::size_t c = 0; c < 3; ++c) { n.lo[c][i] = box.lo[c] - pad_; n.hi[c][i] = box.hi[c] + pad_; }
        }
    }
}

void BoxTree::build(std::span<const Box> boxes, std::uint32_t leaf) {
    nodes_.clear();
    order_.resize(boxes.size());
    bounds_ = {{0, 0, 0}, {0, 0, 0}};
    pad_ = 0;
    if (boxes.empty()) return;
    for (std::size_t i = 0; i < boxes.size(); ++i) order_[i] = static_cast<std::uint32_t>(i);
    Range all{0, static_cast<std::uint32_t>(boxes.size()), kEmpty};
    for (const Box& b : boxes) grow(all.box, b);
    bounds_ = all.box;
    pad_ = pad_of(bounds_);
    Builder b{boxes, leaf, pad_, nodes_, order_, std::vector<std::uint32_t>(boxes.size())};
    nodes_.push_back({});
    b.node(0, all, 0);
    nodes_.shrink_to_fit();
}

}  // namespace jage::trace
