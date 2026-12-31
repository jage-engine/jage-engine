// The surface map's quads with their one-quad apron (manual 42, "Material").
#include <algorithm>

#include "jage/terrain/terrain.hpp"

namespace jage::terrain {
namespace {

bool check_sizes(const TileSurface& own, const SurfaceNeighbours& neighbours, std::uint32_t q, std::string& error) {
    const std::size_t count = static_cast<std::size_t>(q) * q;
    const auto check = [&](const TileSurface& s) { return (s.paint.empty() || s.paint.size() == count) && (s.cut.empty() || s.cut.size() == count) && (s.blend.empty() || s.blend.size() == count); };
    if (!check(own)) { error = "a surface of another size than the tile's " + std::to_string(q) + " x " + std::to_string(q) + " quads"; return false; }
    for (const TileSurface& n : neighbours) if (n.present && !check(n)) { error = "a neighbour's surface of another size than " + std::to_string(q) + " x " + std::to_string(q) + " quads"; return false; }
    return true;
}

template <typename T, typename Value>
void apron_map(const TileSurface& own, const SurfaceNeighbours& neighbours, std::uint32_t q, const Value& value, std::vector<T>& out) {
    const int last = static_cast<int>(q) - 1;
    // an absent neighbour's quad takes the first present of its eight neighbours in one fixed order, so every tile that sees it agrees
    static constexpr int kIndex[3][3] = {{4, 2, 5}, {0, -1, 1}, {6, 3, 7}};
    static constexpr int kNear[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, 1}, {1, -1}, {-1, -1}};
    const int side = static_cast<int>(q);
    const auto direct = [&](int x, int z, T& v) {
        const int dx = x < 0 ? -1 : x > last ? 1 : 0, dz = z < 0 ? -1 : z > last ? 1 : 0;
        const TileSurface* t = dx == 0 && dz == 0 ? &own : neighbours[static_cast<std::size_t>(kIndex[dz + 1][dx + 1])].present ? &neighbours[static_cast<std::size_t>(kIndex[dz + 1][dx + 1])] : nullptr;
        if (t == nullptr) return false;
        v = value(*t, static_cast<std::size_t>(z - dz * side) * q + static_cast<std::size_t>(x - dx * side));
        return true;
    };
    const auto at = [&](int x, int z) -> T {
        T v = 0;
        if (direct(x, z, v)) return v;
        for (const auto& d : kNear) if (direct(x + d[0], z + d[1], v)) return v;
        return value(own, static_cast<std::size_t>(std::clamp(z, 0, last)) * q + static_cast<std::size_t>(std::clamp(x, 0, last)));
    };
    const std::size_t stride = static_cast<std::size_t>(q) + 2;
    out.assign(stride * stride, 0);
    for (int z = -1; z <= last + 1; ++z)
        for (int x = -1; x <= last + 1; ++x) out[static_cast<std::size_t>(z + 1) * stride + static_cast<std::size_t>(x + 1)] = at(x, z);
}

}  // namespace

bool surface_quads(const TileSurface& own, const SurfaceNeighbours& neighbours, std::uint32_t q, std::vector<std::uint8_t>& out, std::string& error) {
    if (!check_sizes(own, neighbours, q, error)) return false;
    apron_map(own, neighbours, q, [](const TileSurface& s, std::size_t i) -> std::uint8_t { return !s.cut.empty() && s.cut[i] != 0 ? kCutQuad : s.paint.empty() ? std::uint8_t{0} : s.paint[i]; }, out);
    return true;
}

bool surface_blend(const TileSurface& own, const SurfaceNeighbours& neighbours, std::uint32_t q, std::vector<std::uint16_t>& out, std::string& error) {
    out.clear();
    if (!check_sizes(own, neighbours, q, error)) return false;
    if (own.blend.empty() && std::all_of(neighbours.begin(), neighbours.end(), [](const TileSurface& n) { return !n.present || n.blend.empty(); })) return true;
    apron_map(own, neighbours, q, [](const TileSurface& s, std::size_t i) -> std::uint16_t { return s.blend.empty() || (!s.cut.empty() && s.cut[i] != 0) ? std::uint16_t{0} : s.blend[i]; }, out);
    if (std::all_of(out.begin(), out.end(), [](std::uint16_t v) { return v == 0; })) out.clear();
    return true;
}

}  // namespace jage::terrain
