#pragma once
#include <array>

#include "junction_rings.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::area {

// Carriageway, with kerbs, with walks, and the lines at which the ground may step.
// A line of the mark layer only stays an edge.
inline constexpr std::size_t kLayers = 4, kWallLayer = 3, kMarkLayer = 4;
// How often an edge is run by the rings of each layer, counted along the edge.
using Net = std::array<std::int8_t, kLayers>;

// Positive when d lies inside the circle through a, b, c (which turn left), exact for coordinates below 2^23.
[[nodiscard]] int in_circle(Pt a, Pt b, Pt c, Pt d) noexcept;

// A constrained Delaunay triangulation on whole numbers. Lines that cross get a common point on the raster.
class Mesh {
public:
    static constexpr std::uint32_t kNo = 0xffffffffu;
    struct Triangle {
        std::array<std::uint32_t, 3> v{}, n{};
        std::array<Net, 3> net{};
        std::array<bool, 3> fixed{};
        Net wind{};
    };

    // Everything lies within `reach` steps of the origin.
    explicit Mesh(std::int32_t reach);
    std::uint32_t add_point(Pt p);
    // False when the lines cannot be laid, which exact input never causes.
    [[nodiscard]] bool add_ring(const Ring& ring, std::size_t layer) { return add_chain(ring, layer, true); }
    [[nodiscard]] bool add_chain(std::span<const Pt> chain, std::size_t layer, bool closed);
    // Counts for every triangle how often each layer's rings run round it.
    void wind();
    [[nodiscard]] std::uint32_t locate(Pt p) const noexcept;

    [[nodiscard]] const std::vector<Pt>& points() const noexcept { return points_; }
    [[nodiscard]] const std::vector<Triangle>& triangles() const noexcept { return triangles_; }
    // The corners of the frame round everything come first.
    static constexpr std::uint32_t kFrame = 4;

private:
    struct Line {
        std::uint32_t a, b;
        Net net;
    };
    [[nodiscard]] bool add_line(Line line);
    [[nodiscard]] int corner_of(const Triangle& t, std::uint32_t v) const noexcept;
    [[nodiscard]] std::uint32_t with_edge(std::uint32_t a, std::uint32_t b, int& opposite) const noexcept;
    void add_net(std::uint32_t t, int edge, const Net& net);
    void put(std::uint32_t t, std::uint32_t a, std::uint32_t b, std::uint32_t c);
    void link(std::uint32_t t, int edge, std::uint32_t other, const Net& net, bool fixed);
    void flip(std::uint32_t t, int edge);
    void settle();
    std::vector<Pt> points_;
    std::vector<Triangle> triangles_;
    std::vector<std::uint32_t> at_;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> open_;
    mutable std::uint32_t last_ = 0;
};

}  // namespace jage::roads::area
JAGE_FP_STRICT_END
