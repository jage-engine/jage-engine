// Reference geometry of the probes, the CLI and the tests (manual 47, "Reference scenes").
#include "scenes.hpp"

#include "jage/core/detmath.hpp"
#include "jage/physics/physics.hpp"

namespace jage::navigation::detail {

void add_quad(BakeTriangles& g, Vec3 a, Vec3 b, Vec3 c, Vec3 d, std::uint8_t area) {
    const auto base = static_cast<std::uint32_t>(g.vertices.size());
    g.vertices.insert(g.vertices.end(), {a, b, c, d});
    g.indices.insert(g.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    g.areas.insert(g.areas.end(), {area, area});
}

void add_box(BakeTriangles& g, Vec3 lo, Vec3 hi, std::uint8_t area) {
    add_quad(g, {lo.x, hi.y, lo.z}, {lo.x, hi.y, hi.z}, {hi.x, hi.y, hi.z}, {hi.x, hi.y, lo.z}, area);  // top
    add_quad(g, {lo.x, lo.y, lo.z}, {hi.x, lo.y, lo.z}, {hi.x, lo.y, hi.z}, {lo.x, lo.y, hi.z}, area);  // bottom
    add_quad(g, {lo.x, lo.y, lo.z}, {lo.x, hi.y, lo.z}, {hi.x, hi.y, lo.z}, {hi.x, lo.y, lo.z}, area);
    add_quad(g, {lo.x, lo.y, hi.z}, {hi.x, lo.y, hi.z}, {hi.x, hi.y, hi.z}, {lo.x, hi.y, hi.z}, area);
    add_quad(g, {lo.x, lo.y, lo.z}, {lo.x, lo.y, hi.z}, {lo.x, hi.y, hi.z}, {lo.x, hi.y, lo.z}, area);
    add_quad(g, {hi.x, lo.y, lo.z}, {hi.x, hi.y, lo.z}, {hi.x, hi.y, hi.z}, {hi.x, lo.y, hi.z}, area);
}

void add_ramp(BakeTriangles& g, float x0, float z0, float z1, float length, float degrees) {
    const float rise = static_cast<float>(core::detmath::tan(static_cast<double>(degrees) / 180.0 * 3.14159265358979323846)) * length;
    const float x1 = x0 + length;
    add_quad(g, {x0, 0, z0}, {x0, 0, z1}, {x1, rise, z1}, {x1, rise, z0});
    add_box(g, {x1, 0, z0}, {x1 + 4, rise, z1});
}

namespace {

void ground(BakeTriangles& g, float x0, float z0, float x1, float z1, float y = 0) { add_quad(g, {x0, y, z0}, {x0, y, z1}, {x1, y, z1}, {x1, y, z0}); }

}  // namespace

const std::vector<std::string_view>& reference_scenes() {
    static const std::vector<std::string_view> names{"floor", "wall", "steps", "bridge", "workload"};
    return names;
}

bool reference_scene(std::string_view name, BakeTriangles& g) {
    g = BakeTriangles{};
    if (name == "floor") {
        ground(g, 0, 0, 64, 64);
        return true;
    }
    if (name == "wall") {
        ground(g, 0, 0, 96, 32);
        add_box(g, {47, 0, 0}, {49, 3, 24});
        return true;
    }
    if (name == "steps") {
        ground(g, 0, 0, 96, 64);
        add_box(g, {20, 0, 4}, {28, 0.9f, 12});
        add_box(g, {20, 0, 20}, {28, 1.0f, 28});
        add_ramp(g, 40, 36, 44, 6, 45);
        add_ramp(g, 40, 52, 60, 6, 50);
        return true;
    }
    if (name == "bridge") {
        ground(g, 0, 0, 96, 96);
        add_box(g, {40, 0, 40}, {56, 3, 56});
        // a deck 4 m over the ground, reached by ramps of 4 m over 12 m at both ends
        add_quad(g, {8, 0, 70}, {8, 0, 74}, {20, 4, 74}, {20, 4, 70});
        ground(g, 20, 70, 76, 74, 4);
        add_quad(g, {76, 4, 70}, {76, 4, 74}, {88, 0, 74}, {88, 0, 70});
        return true;
    }
    if (name == "workload") {
        // the server workload of `jage physics bench`: 4 x 4 cells of 32 m, a seeded heightfield and 40 box buildings each
        for (std::uint32_t c = 0; c < 16; ++c) {
            const physics::BenchCell cell = physics::bench_cell(c, 4);
            const auto h = [&](std::uint32_t x, std::uint32_t z) { return cell.heights[std::size_t{z} * cell.samples + x]; };
            for (std::uint32_t z = 0; z + 1 < cell.samples; ++z)
                for (std::uint32_t x = 0; x + 1 < cell.samples; ++x) {
                    const float x0 = cell.origin.x + static_cast<float>(x) * cell.spacing, z0 = cell.origin.z + static_cast<float>(z) * cell.spacing;
                    const float x1 = x0 + cell.spacing, z1 = z0 + cell.spacing;
                    add_quad(g, {x0, h(x, z), z0}, {x0, h(x, z + 1), z1}, {x1, h(x + 1, z + 1), z1}, {x1, h(x + 1, z), z0});
                }
            for (const physics::BenchBox& b : cell.boxes)
                add_box(g, {b.center.x - b.size.x * 0.5f, b.center.y - b.size.y * 0.5f, b.center.z - b.size.z * 0.5f}, {b.center.x + b.size.x * 0.5f, b.center.y + b.size.y * 0.5f, b.center.z + b.size.z * 0.5f});
        }
        return true;
    }
    return false;
}

bool bake_reference(std::string_view name, TileSet& out, std::string& error) {
    BakeTriangles g;
    if (!reference_scene(name, g)) { error = "no reference scene " + std::string(name); return false; }
    const NavSettings settings;
    out = TileSet{};
    out.settings_hash = settings_hash(settings);
    out.profiles.resize(1);
    out.profiles[0].profile = profile_of(settings, 0);
    const std::vector<TileKey> keys = tiles_touched(out.profiles[0].profile, g);
    return bake_tiles(settings, 0, g, keys, out.profiles[0].tiles, error);
}

}  // namespace jage::navigation::detail
