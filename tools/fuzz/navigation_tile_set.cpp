// A tile set (a scene's nav/<scene>.jagenav and `jage nav tile|path` read any file; section 7 of a chunk package is the same format behind
// the package's hash): the read, then what a world does with it: the meshes, a path, a ray, and a tile rebuilt from its layer.
#include <cstdio>
#include <memory>
#include <string>

#include "fuzz.hpp"
#include "jage/navigation/navigation.hpp"

namespace nav = jage::navigation;

namespace {

int run(std::span<const std::uint8_t> input) {
    nav::TileSet set;
    std::string error;
    if (!nav::read_tile_set(input, set, error)) return 0;
    const nav::NavSettings settings = nav::settings_of(set);
    for (std::uint32_t p = 0; p < set.profiles.size(); ++p) {
        const std::unique_ptr<nav::Mesh> mesh = nav::Mesh::create(settings, p, 16, error);
        JAGE_FUZZ_REQUIRE(mesh != nullptr);
        std::size_t rebuilt = 0;
        for (const nav::BakedTile& t : set.profiles[p].tiles) {
            JAGE_FUZZ_REQUIRE(t.polygons <= nav::kMaxTilePolygons);
            (void)mesh->add_tile_copy(t.mesh_data, error);
            std::vector<std::uint8_t> bytes;
            std::uint32_t polygons = 0;
            if (rebuilt++ < 2) (void)nav::build_mesh_tile(set.profiles[p].profile, t.layer_data, bytes, polygons, error);
        }
        nav::NavQuery q;
        q.profile = p;
        nav::Vec3 corners[16];
        const nav::PathResult r = mesh->find_path(nav::Vec3{4, 0, 4}, nav::Vec3{60, 0, 20}, q, corners);
        JAGE_FUZZ_REQUIRE(r.corners <= 16);
        nav::RayResult ray;
        (void)mesh->raycast(nav::Vec3{4, 0, 4}, nav::Vec3{60, 0, 20}, q, ray);
    }
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    nav::NavSettings settings;
    settings.profiles.push_back(nav::NavProfile{});
    nav::BakeTriangles g;
    for (const float y : {0.0f, 3.0f}) {
        const auto base = static_cast<std::uint32_t>(g.vertices.size());
        const float end = y > 0 ? 24.0f : 64.0f;
        g.vertices.insert(g.vertices.end(), {nav::Vec3{0, y, 0}, nav::Vec3{0, y, 32}, nav::Vec3{end, y, 32}, nav::Vec3{end, y, 0}});
        g.indices.insert(g.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    nav::TileSet set;
    set.settings_hash = nav::settings_hash(settings);
    set.profiles.resize(1);
    set.profiles[0].profile = nav::profile_of(settings, 0);
    std::string error;
    if (!nav::bake_tiles(settings, 0, g, nav::tiles_touched(set.profiles[0].profile, g), set.profiles[0].tiles, error)) {
        std::fprintf(stderr, "navigation_tile_set: %s\n", error.c_str());
        return {};
    }
    return {nav::write_tile_set(set)};
}

}  // namespace

JAGE_FUZZ_HARNESS(navigation_tile_set, run, seeds);
