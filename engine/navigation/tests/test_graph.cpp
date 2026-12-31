#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "jage/navigation/graph.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace {
using namespace jage::navigation;
using Id = std::uint32_t;

// All-pairs relaxation over a dense matrix, with adjacency from coordinate distances.
void check_routes(GraphView g) {
    constexpr auto inf = UINT64_MAX / 2;
    const auto n = static_cast<Id>(g.costs.size());
    std::vector<std::vector<std::uint64_t>> edge(n, std::vector<std::uint64_t>(n, inf));
    for (Id i = 0; i < n; ++i) for (Id j = 0; j < n; ++j) {
        if (!g.costs[i] || !g.costs[j] || i == j) continue;
        if (g.kind == GraphKind::Point) {
            for (auto e : g.edges) if (e.from == i && e.to == j)
                edge[i][j] = std::min(edge[i][j], std::uint64_t{e.cost} + g.costs[j] - 1);
            continue;
        }
        const int x = static_cast<int>(i % g.width) - static_cast<int>(j % g.width);
        const int y = static_cast<int>(i / g.width) - static_cast<int>(j / g.width);
        const int distance = g.kind == GraphKind::Grid ? std::abs(x) + std::abs(y) : std::max({std::abs(x), std::abs(y), std::abs(x + y)});
        if (distance == 1) edge[i][j] = g.costs[j];
    }
    auto d = edge;
    for (Id i = 0; i < n; ++i) if (g.costs[i]) d[i][i] = 0;
    for (Id k = 0; k < n; ++k) for (Id i = 0; i < n; ++i) for (Id j = 0; j < n; ++j)
        d[i][j] = std::min(d[i][j], d[i][k] + d[k][j]);
    FlowField field;
    std::vector<Id> path(n);
    Id pairs = 0;
    for (Id to = 0; to < n; ++to) {
        const bool ok = build_flow(g, to, field);
        JAGE_CHECK(ok == (g.costs[to] != 0));
        if (!ok) { JAGE_CHECK(field.next.empty()); continue; }
        for (Id from = 0; from < n; ++from) {
            ++pairs;
            const auto length = field.path(from, path);
            if (d[from][to] == inf) {
                JAGE_CHECK(!length && field.next[from] == kNoHop && field.distance[from] == UINT64_MAX);
                continue;
            }
            JAGE_CHECK(field.distance[from] == d[from][to]);
            Id current = from, steps = 0;
            while (current != to && steps < n) {
                JAGE_CHECK(path[steps++] == current);
                Id j = 0;
                while (j < n && edge[current][j] + d[j][to] != d[current][to]) ++j;
                current = j;
                if (current == n) break;
            }
            JAGE_CHECK(current == to && steps < n && path[steps] == to && length == steps + 1);
        }
    }
    std::printf("    kind %u: %u pairs\n", static_cast<Id>(g.kind), pairs);
}
}  // namespace

JAGE_TEST(graph, weighted_lattices_match_the_reference_for_every_start_and_goal) {
    const Id costs[]{1, 8, 1, 1, 1, 0, 7, 1, 2, 1, 1, 1};
    check_routes({GraphKind::Grid, 4, costs});
    check_routes({GraphKind::Hex, 4, costs});
}

JAGE_TEST(graph, directed_arcs_ties_and_costs_over_32_bits_match_in_both_input_orders) {
    const Id costs[]{1, 1, 1, 2, 1, 1, 0};
    GraphEdge edges[]{{0,2,1}, {0,1,1}, {1,3,UINT32_MAX}, {2,3,UINT32_MAX}, {0,1,4}, {3,4,5}, {4,2,2}, {0,6,1}, {6,3,1}};
    check_routes({GraphKind::Point, 0, costs, edges});
    std::reverse(std::begin(edges), std::end(edges));
    check_routes({GraphKind::Point, 0, costs, edges});
    FlowField f;
    JAGE_CHECK(build_flow({GraphKind::Point, 0, costs, edges}, 3, f));
    JAGE_CHECK(f.distance[0] == 4294967297ULL && f.next[0] == 1);
}

JAGE_TEST(graph, turn_points_keep_bends_endpoints_and_report_the_full_length) {
    const Id costs[]{1, 1, 1, 0, 0, 1, 0, 0, 1};
    FlowField f;
    std::array<Id, 3> out{};
    JAGE_CHECK(build_flow({GraphKind::Grid, 3, costs}, 8, f));
    JAGE_CHECK(f.path(0, out) == 5 && out[2] == 2);
    JAGE_CHECK(f.path(0, out, true) == 3 && out[0] == 0 && out[1] == 2 && out[2] == 8);
    JAGE_CHECK(f.path(8, {}, true) == 1 && f.path(9, out) == 0);
    const Id hex[]{1,1,1,1,1,1};
    JAGE_CHECK(build_flow({GraphKind::Hex, 2, hex}, 4, f));
    JAGE_CHECK(f.path(1, out, true) == 3 && out[1] == 2);
}

JAGE_TEST(graph, malformed_graphs_cannot_reuse_a_previous_route) {
    FlowField f;
    const Id costs[]{1, 1, 1, 0};
    GraphEdge edge[]{ {0, 1, 0} };
    JAGE_CHECK(build_flow({GraphKind::Grid, 2, costs}, 2, f));
    JAGE_CHECK(!build_flow({GraphKind::Hex, 3, costs}, 1, f) && !f.path(0, {}));
    JAGE_CHECK(!build_flow({GraphKind::Grid, 0, costs}, 0, f));
    JAGE_CHECK(!build_flow({GraphKind::Grid, 2, costs}, 3, f));
    JAGE_CHECK(!build_flow({GraphKind::Point, 0, costs, edge}, 0, f));
    edge[0] = {0, 4, 1};
    JAGE_CHECK(!build_flow({GraphKind::Point, 0, costs, edge}, 0, f));
    JAGE_CHECK(!build_flow({GraphKind::Point, 0, costs}, 4, f));
}

JAGE_TEST(graph, a_shared_field_pins_every_equal_cost_choice_on_a_256_square) {
    constexpr Id side = 256, count = side * side;
    const std::vector<Id> costs(count, 1);
    FlowField f;
    const auto start = jage::platform::monotonic_ns();
    const bool built = build_flow({GraphKind::Grid, side, costs}, 0, f);
    const auto elapsed = jage::platform::monotonic_ns() - start;
    JAGE_CHECK(built);
    if (!built) return;
    Id errors = 0;
    for (Id i = 0; i < count; ++i) {
        const Id expected = i >= side ? i - side : (i ? i - 1 : 0);
        if (f.distance[i] != i / side + i % side || f.next[i] != expected) ++errors;
    }
    JAGE_CHECK(!errors);
    JAGE_CHECK(f.path(count - 1, {}) == 511 && f.path(count - 1, {}, true) == 3);
    std::printf("    %u nodes in %.3f ms, %u errors\n", count, static_cast<double>(elapsed) / 1e6, errors);
}
