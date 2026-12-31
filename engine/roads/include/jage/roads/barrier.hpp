#pragma once
#include <array>
#include <map>
#include <span>

#include "jage/roads/line.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads {

enum class BarrierMaterial : std::uint8_t { stone, coping, timber, steel, foliage, leaves };
[[nodiscard]] std::string_view barrier_material(BarrierMaterial material) noexcept;

struct BarrierPoint {
    XZ at;
    double y = 0;
};

struct BarrierVertex {
    BarrierPoint position;
    std::array<float, 3> normal;
    float u = 0, v = 0;
};

// One draw per key. Zero is fixed, positive parts index gates starting at one.
struct BarrierDraw {
    std::int32_t x = 0, z = 0;
    BarrierMaterial material{};
    std::uint32_t part = 0;
    friend auto operator<=>(const BarrierDraw&, const BarrierDraw&) = default;
};

struct BarrierMesh {
    std::vector<BarrierVertex> vertices;
    std::vector<std::uint32_t> indices;
};

struct BarrierGate {
    std::string owner;
    BarrierPoint pivot;
    double width = 0;
};

enum class BarrierTest : std::uint8_t { figure = 1, shot = 2, sight = 4 };

struct BarrierEnd {
    XZ left, right;
    double bottom = 0, top = 0;
};

struct BarrierSpan {
    BarrierEnd from, to;
    std::uint32_t part = 0;
    std::uint8_t mask = 0;
};

struct BarrierPost {
    XZ at;
    double foot = 0, seat = 0, top = 0;
};

struct Barriers {
    std::vector<BarrierSpan> spans;
    std::vector<BarrierGate> gates;
    std::vector<BarrierPost> posts;
    std::map<BarrierDraw, BarrierMesh> draws;
    // Gate angles in radians about +y, in gate order. Omitted angles mean closed.
    [[nodiscard]] bool blocks(BarrierPoint from, BarrierPoint to, BarrierTest test,
                              std::span<const double> angles = {}) const noexcept;
    [[nodiscard]] std::uint64_t held_bytes() const noexcept;
};

// Pass the ground below the network. A server can omit all draw data.
bool build_barriers(const Document& document, Kinds kinds, const Ground& ground, Barriers& out,
                    Problems& problems, bool meshes = true);

// Deck rim at walk height. Repeat the first point to close it.
bool build_barriers(std::span<const BarrierPoint> rim, std::string_view kind, Barriers& out,
                    Problems& problems, bool meshes = true);

}  // namespace jage::roads
JAGE_FP_STRICT_END
