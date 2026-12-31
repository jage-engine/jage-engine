#pragma once
#include <cstdint>
#include <span>
#include <vector>

namespace jage::navigation {

enum class GraphKind : std::uint32_t { Grid, Hex, Point };
struct GraphEdge {
    std::uint32_t from, to, cost;
};

struct GraphView {
    GraphKind kind;
    std::uint32_t width;  // row length for grid or axial hex, zero for points
    std::span<const std::uint32_t> costs;  // zero blocks, one is neutral
    std::span<const GraphEdge> edges{};  // directed, only for points
};

inline constexpr std::uint32_t kGraphNodes = 1u << 20;
inline constexpr std::uint32_t kGraphEdges = 1u << 22;
inline constexpr std::uint32_t kNoHop = UINT32_MAX;
struct FlowField {
    GraphKind kind{};
    std::uint32_t width = 0;
    std::uint32_t goal = kNoHop;
    std::vector<std::uint32_t> next;
    std::vector<std::uint64_t> distance;

    // Returns the required length, including both ends, or zero when unreachable. Writes the prefix that fits.
    [[nodiscard]] std::uint32_t path(std::uint32_t from, std::span<std::uint32_t> out, bool turns_only = false) const;
};

// Replaces the field, clearing it for a malformed graph or blocked goal.
[[nodiscard]] bool build_flow(GraphView graph, std::uint32_t goal, FlowField& field);

}  // namespace jage::navigation
