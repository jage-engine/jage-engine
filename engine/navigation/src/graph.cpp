#include "jage/navigation/graph.hpp"

#include <algorithm>
#include <functional>
#include <queue>
#include <utility>

#include "jage/core/profiler.hpp"

namespace jage::navigation {
namespace {
using Node = std::uint32_t;
using Entry = std::pair<std::uint64_t, Node>;

bool valid(GraphView g, Node goal) {
    if (g.costs.size() > kGraphNodes || goal >= g.costs.size() || !g.costs[goal]) return false;
    if (g.kind == GraphKind::Grid || g.kind == GraphKind::Hex)
        return g.width && g.costs.size() % g.width == 0 && g.edges.empty();
    if (g.kind != GraphKind::Point || g.width || g.edges.size() > kGraphEdges) return false;
    for (const auto& e : g.edges)
        if (!e.cost || e.from >= g.costs.size() || e.to >= g.costs.size()) return false;
    return true;
}
}  // namespace

bool build_flow(GraphView g, Node goal, FlowField& field) {
    JAGE_PROFILE_ZONE("nav.flow", "navigation");
    if (!valid(g, goal)) { field = {}; return false; }
    const Node count = static_cast<Node>(g.costs.size());
    std::vector<Node> offsets;
    std::vector<GraphEdge> incoming;
    if (g.kind == GraphKind::Point) {
        offsets.resize(count + 1);
        for (const auto& e : g.edges) ++offsets[e.to + 1];
        for (Node i = 1; i <= count; ++i) offsets[i] += offsets[i - 1];
        auto cursor = offsets;
        incoming.resize(g.edges.size());
        for (const auto& e : g.edges) incoming[cursor[e.to]++] = e;
    }
    field.kind = g.kind;
    field.width = g.width;
    field.goal = goal;
    field.next.assign(count, kNoHop);
    field.distance.assign(count, UINT64_MAX);
    field.next[goal] = goal;
    field.distance[goal] = 0;
    std::priority_queue<Entry, std::vector<Entry>, std::greater<>> queue;
    queue.emplace(0, goal);
    Node reached = 0;
    while (!queue.empty()) {
        const auto [distance, to] = queue.top();
        queue.pop();
        if (distance != field.distance[to]) continue;
        ++reached;
        auto relax = [&](Node from, Node cost = 1) {
            if (!g.costs[from]) return;
            const auto candidate = distance + cost + g.costs[to] - 1;
            auto& current = field.distance[from];
            if (candidate == current) field.next[from] = std::min(field.next[from], to);
            if (candidate >= current) return;
            current = candidate;
            field.next[from] = to;
            queue.emplace(candidate, from);
        };
        if (g.kind == GraphKind::Point) {
            for (Node i = offsets[to]; i < offsets[to + 1]; ++i) relax(incoming[i].from, incoming[i].cost);
            continue;
        }
        const Node x = to % g.width;
        const bool right = x + 1 < g.width, below = to + g.width < count;
        if (x) relax(to - 1);
        if (right) relax(to + 1);
        if (to >= g.width) relax(to - g.width);
        if (below) relax(to + g.width);
        if (g.kind == GraphKind::Hex) {
            if (right && to >= g.width) relax(to - g.width + 1);
            if (x && below) relax(to + g.width - 1);
        }
    }
    core::counter("nav.flow.reached", "navigation", reached);
    return true;
}

Node FlowField::path(Node from, std::span<Node> out, bool turns_only) const {
    JAGE_PROFILE_ZONE("nav.graph-path", "navigation");
    Node written = 0, previous = kNoHop;
    for (std::size_t steps = 0; steps < next.size() && from < next.size(); ++steps) {
        const Node hop = next[from];
        if (hop >= next.size()) return 0;
        bool keep = !turns_only || !width || previous == kNoHop || from == goal;
        if (!keep) {
            const auto delta = [&](Node a, Node b) {
                return std::pair{static_cast<int>(a % width) - static_cast<int>(b % width),
                                 static_cast<int>(a / width) - static_cast<int>(b / width)};
            };
            keep = delta(hop, from) != delta(from, previous);
        }
        if (keep) {
            if (written < out.size()) out[written] = from;
            ++written;
        }
        if (from == goal) return written;
        previous = from;
        from = hop;
    }
    return 0;
}

}  // namespace jage::navigation
