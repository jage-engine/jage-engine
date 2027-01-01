#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::trace {

struct Box { std::array<float, 3> lo, hi; };

// A tree over boxes, four children a node, by surface area. The same boxes give the same tree on every system.
class BoxTree {
public:
    static constexpr std::uint32_t kNone = 0xFFFFFFFFu;
    static constexpr int kDepth = 80;  // no tree of 2^32 boxes is deeper: from level 48 on a split halves the number
    struct alignas(16) Node {
        float lo[3][4], hi[3][4];
        std::uint32_t first[4];  // a leaf's first place in order(), else the child node; kNone: no child
        std::uint32_t count[4];  // 0: a node
    };
    void build(std::span<const Box> boxes, std::uint32_t leaf);
    void refit(std::span<const Box> sorted);  // the same tree over boxes that moved, given in order(): what was near each other should still be
    [[nodiscard]] std::span<const Node> nodes() const noexcept { return nodes_; }
    [[nodiscard]] std::vector<std::uint32_t>& order() noexcept { return order_; }  // the boxes' numbers, leaf by leaf
    [[nodiscard]] const std::vector<std::uint32_t>& order() const noexcept { return order_; }
    [[nodiscard]] const Box& bounds() const noexcept { return bounds_; }
    [[nodiscard]] float pad() const noexcept { return pad_; }  // how far a node's boxes reach past what they hold
    [[nodiscard]] std::size_t bytes() const noexcept { return nodes_.capacity() * sizeof(Node) + order_.capacity() * sizeof(std::uint32_t); }

    // Calls take(first, count) for the leaves whose box, and every box above it, answers true to meets(lo, hi).
    template <typename Meets, typename Take>
    void visit(const Meets& meets, const Take& take) const {
        if (nodes_.empty()) return;
        std::array<std::uint32_t, static_cast<std::size_t>(kDepth) * 3 + 4> stack;
        std::size_t depth = 0;
        stack[depth++] = 0;
        while (depth > 0) {
            const Node& n = nodes_[stack[--depth]];
            for (std::size_t c = 0; c < 4; ++c) {
                if (n.first[c] == kNone || !meets(std::array<float, 3>{n.lo[0][c], n.lo[1][c], n.lo[2][c]}, std::array<float, 3>{n.hi[0][c], n.hi[1][c], n.hi[2][c]})) continue;
                if (n.count[c] > 0) take(n.first[c], n.count[c]);
                else stack[depth++] = n.first[c];
            }
        }
    }

private:
    std::vector<Node> nodes_;
    std::vector<std::uint32_t> order_;
    Box bounds_{{0, 0, 0}, {0, 0, 0}};
    float pad_ = 0;
};

}  // namespace jage::trace

JAGE_FP_STRICT_END
