// The layers of a tile and the regions of a layer (manual 47, "The bake"): what the engine's own steps keep, and that they equal Recast's
// and Detour's where the heights and counts fit.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "recast.hpp"
#include "scenes.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/rng.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/test/test.hpp"

namespace nav = jage::navigation;
namespace d = jage::navigation::detail;
using nav::Vec3;

namespace {

struct FreeCompact { void operator()(rcCompactHeightfield* p) const { rcFreeCompactHeightfield(p); } };
using Compact = std::unique_ptr<rcCompactHeightfield, FreeCompact>;

// A tile's eroded compact heightfield, the input of the layer step.
Compact compact_of(const nav::BakeTriangles& g, const nav::NavProfile& p, nav::TileKey key) {
    const d::Voxels vx = d::voxels_of(p);
    const float edge = static_cast<float>(vx.border) * p.cell;
    const float lo[3] = {static_cast<float>(key.x) * p.tile - edge, 0, static_cast<float>(key.z) * p.tile - edge};
    const float hi[3] = {static_cast<float>(key.x + 1) * p.tile + edge, 100, static_cast<float>(key.z + 1) * p.tile + edge};
    rcContext ctx(false);
    rcHeightfield* hf = rcAllocHeightfield();
    JAGE_CHECK(rcCreateHeightfield(&ctx, *hf, vx.size, vx.size, lo, hi, p.cell, p.cell_height));
    const std::vector<int> idx(g.indices.begin(), g.indices.end());
    const float limit = static_cast<float>(jage::core::detmath::cos(static_cast<double>(p.slope) / 180.0 * 3.14159265358979323846));
    std::vector<unsigned char> areas(idx.size() / 3, RC_NULL_AREA);
    for (std::size_t t = 0; t < areas.size(); ++t) {
        const Vec3 &a = g.vertices[g.indices[t * 3]], &b = g.vertices[g.indices[t * 3 + 1]], &c = g.vertices[g.indices[t * 3 + 2]];
        const float nx = (b.y - a.y) * (c.z - a.z) - (b.z - a.z) * (c.y - a.y), ny = (b.z - a.z) * (c.x - a.x) - (b.x - a.x) * (c.z - a.z), nz = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
        if (ny >= limit * std::sqrt(nx * nx + ny * ny + nz * nz)) areas[t] = nav::kWalkableArea;
    }
    JAGE_CHECK(rcRasterizeTriangles(&ctx, &g.vertices[0].x, static_cast<int>(g.vertices.size()), idx.data(), areas.data(), static_cast<int>(areas.size()), *hf, vx.climb));
    rcFilterLowHangingWalkableObstacles(&ctx, vx.climb, *hf);
    rcFilterLedgeSpans(&ctx, vx.height, vx.climb, *hf);
    rcFilterWalkableLowHeightSpans(&ctx, vx.height, *hf);
    Compact chf(rcAllocCompactHeightfield());
    JAGE_CHECK(rcBuildCompactHeightfield(&ctx, vx.height, vx.climb, *hf, *chf) && rcErodeWalkableArea(&ctx, vx.radius, *chf));
    rcFreeHeightField(hf);
    return chf;
}

// Broken ground of 64 m: a bumpy floor of one metre quads with steps, and `bits` slabs of one to three metres over it and over each other.
nav::BakeTriangles rough(std::uint64_t seed, int bits) {
    jage::core::Rng rng = jage::core::Rng::stream(seed, "navigation.rough");
    nav::BakeTriangles g;
    std::vector<float> h(65 * 65);
    for (float& y : h) y = 20 + rng.uniform_f32() * 0.5f + (rng.uniform_f32() < 0.06f ? 1.5f : 0.0f);
    const auto at = [&](int x, int z) { return Vec3{static_cast<float>(x), h[static_cast<std::size_t>(z * 65 + x)], static_cast<float>(z)}; };
    for (int z = 0; z < 64; ++z)
        for (int x = 0; x < 64; ++x) d::add_quad(g, at(x, z), at(x, z + 1), at(x + 1, z + 1), at(x + 1, z));
    for (int i = 0; i < bits; ++i) {
        const float x = rng.uniform_f32() * 61, z = rng.uniform_f32() * 61, y = 20 + rng.uniform_f32() * 14, w = 1.2f + rng.uniform_f32() * 1.8f, l = 1.2f + rng.uniform_f32() * 1.8f;
        d::add_box(g, {x, y, z}, {x + w, y + 0.3f, z + l});
    }
    return g;
}

// What the layers must keep of the compact heightfield; false with the first break printed.
bool keeps(const rcCompactHeightfield& chf, const d::Voxels& vx, const std::vector<d::LayerGrid>& layers) {
    const int w = chf.width - 2 * vx.border, h = chf.height - 2 * vx.border;
    std::vector<int> layer_of(static_cast<std::size_t>(chf.spanCount), -1);
    const auto cell = [&](int x, int y) -> const rcCompactCell& { return chf.cells[x + vx.border + (y + vx.border) * chf.width]; };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            // the column's walkable spans and the layers with ground here, both from below: one layer a span
            std::vector<std::uint32_t> spans;
            std::vector<std::pair<int, int>> here;
            const rcCompactCell& c = cell(x, y);
            for (std::uint32_t i = c.index; i < c.index + c.count; ++i)
                if (chf.areas[i] != RC_NULL_AREA) spans.push_back(i);
            const auto at = static_cast<std::size_t>(y * w + x);
            for (std::size_t k = 0; k < layers.size(); ++k)
                if (layers[k].areas[at] != RC_NULL_AREA) here.emplace_back(layers[k].hmin + layers[k].heights[at], static_cast<int>(k));
            std::sort(here.begin(), here.end());
            if (spans.size() != here.size()) { std::printf("    cell %d,%d: %zu walkable spans, %zu layers\n", x, y, spans.size(), here.size()); return false; }
            for (std::size_t i = 0; i < spans.size(); ++i) {
                const int lift = here[i].first - chf.spans[spans[i]].y;  // a portal takes the height of the higher side
                if (lift < 0 || lift > vx.climb) { std::printf("    cell %d,%d: a span %d voxels off its layer\n", x, y, lift); return false; }
                layer_of[spans[i]] = here[i].second;
            }
        }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const rcCompactCell& c = cell(x, y);
            for (std::uint32_t i = c.index; i < c.index + c.count; ++i) {
                if (layer_of[i] < 0) continue;
                const unsigned char con = layers[static_cast<std::size_t>(layer_of[i])].cons[static_cast<std::size_t>(y * w + x)];
                for (int dir = 0; dir < 4; ++dir) {
                    const int nx = x + rcGetDirOffsetX(dir), ny = y + rcGetDirOffsetY(dir);
                    if (rcGetCon(chf.spans[i], dir) == RC_NOT_CONNECTED || nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                    const int o = layer_of[cell(nx, ny).index + static_cast<std::uint32_t>(rcGetCon(chf.spans[i], dir))];
                    if (o < 0) continue;
                    const bool kept = o == layer_of[i] ? ((con >> dir) & 1) != 0 : ((con >> (dir + 4)) & 1) != 0;
                    if (!kept) { std::printf("    cell %d,%d direction %d: the step from layer %d to %d is lost\n", x, y, dir, layer_of[i], o); return false; }
                }
            }
        }
    return true;
}

// Whether the layers equal Recast's, byte for byte; `compared` false when Recast's function gives up.
bool equals_recast(const rcCompactHeightfield& chf, const d::Voxels& vx, const std::vector<d::LayerGrid>& layers, bool& compared) {
    rcContext ctx(false);
    rcHeightfieldLayerSet* set = rcAllocHeightfieldLayerSet();
    compared = rcBuildHeightfieldLayers(&ctx, chf, vx.border, vx.height, *set);
    bool same = !compared || static_cast<std::size_t>(set->nlayers) == layers.size();
    for (std::size_t k = 0; compared && same && k < layers.size(); ++k) {
        const rcHeightfieldLayer& r = set->layers[k];
        const d::LayerGrid& l = layers[k];
        same = r.width == l.width && r.height == l.height && r.hmin == l.hmin && r.hmax == l.hmax && std::equal(l.bmin, l.bmin + 3, r.bmin) && std::equal(l.bmax, l.bmax + 3, r.bmax) &&
               std::equal(l.heights.begin(), l.heights.end(), r.heights) && std::equal(l.areas.begin(), l.areas.end(), r.areas) && std::equal(l.cons.begin(), l.cons.end(), r.cons);
    }
    rcFreeHeightfieldLayerSet(set);
    return same;
}

}  // namespace

// Acceptance: every walkable span lies in one layer, no layer holds two over each other, every connected step stays inside a layer or
// becomes a portal, for the reference scenes and for broken ground; where Recast's function succeeds the layers are its bytes.
JAGE_TEST(layers, every_span_and_every_step_is_kept_and_recasts_layers_are_met) {
    const nav::NavProfile p;
    const d::Voxels vx = d::voxels_of(p);
    const auto check = [&](const char* name, const nav::BakeTriangles& g) {
        std::uint32_t tiles = 0, compared = 0, most = 0;
        for (const nav::TileKey key : nav::tiles_touched(p, g)) {
            const Compact chf = compact_of(g, p, key);
            const std::vector<d::LayerGrid> built = d::build_layers(*chf, vx.border, vx.height), cut = d::tile_layers(*chf, vx);
            bool recast = false;
            JAGE_CHECK(equals_recast(*chf, vx, built, recast));
            JAGE_CHECK(keeps(*chf, vx, built) && keeps(*chf, vx, cut));
            ++tiles;
            compared += recast ? 1u : 0u;
            most = std::max(most, static_cast<std::uint32_t>(cut.size()));
        }
        std::printf("    %s: %u tiles, %u of them compared with Recast's layers, at most %u layers\n", name, tiles, compared, most);
        return compared;
    };
    for (const std::string_view scene : d::reference_scenes()) {
        nav::BakeTriangles g;
        JAGE_CHECK(d::reference_scene(scene, g) && check(std::string(scene).c_str(), g) > 0);
    }
    JAGE_CHECK(check("rough, 60 slabs", rough(1, 60)) > 0);
    (void)check("rough, 900 slabs", rough(2, 900));
}

JAGE_TEST(layers, a_ramp_over_255_height_steps_keeps_its_path_and_height_in_both_directions) {
    for (const float step : {0.1f, 0.02f}) for (const bool across : {false, true}) {
        nav::NavSettings settings;
        auto& p = settings.profiles.emplace_back();
        p.cell = 0.125f;
        p.cell_height = step;
        p.tile = 30;
        p.radius = 0.375f;
        p.climb = 4 * step;
        // A rise of 288 voxels, along a row or across rows. The surface continues beyond the tile.
        const auto point = [&](float x, float z) {
            return Vec3{x, (16.75f + (across ? x : z) * 9.6f) * step, z};
        };
        nav::BakeTriangles g;
        d::add_quad(g, point(-1, -1), point(-1, 31), point(31, 31), point(31, -1));
        const auto vx = d::voxels_of(p);
        const auto chf = compact_of(g, p, {0, 0});
        const auto layers = d::tile_layers(*chf, vx);
        JAGE_CHECK(layers.size() == 2 && keeps(*chf, vx, layers));
        for (const auto& layer : layers) JAGE_CHECK(layer.hmax - layer.hmin < 255);

        const std::vector<nav::TileKey> keys{{0, 0}};
        std::string error;
        std::vector<nav::BakedTile> tiles;
        JAGE_CHECK(nav::bake_tiles(settings, 0, g, keys, tiles, error) && tiles.size() == 2);
        auto mesh = nav::Mesh::create(settings, 0, 64, error);
        JAGE_CHECK(mesh != nullptr);
        if (!mesh) return;
        for (const auto& t : tiles) JAGE_CHECK(mesh->add_tile_copy(t.mesh_data, error));
        const auto at = [&](float m) { return across ? point(m, 15) : point(15, m); };
        const auto path = mesh->find_path(at(0.5f), at(29.5f), {}, {});
        JAGE_CHECK(path.status == nav::NavStatus::Complete && !path.partial);
        for (int i = 1; i < 60; ++i) {
            const Vec3 q = at(static_cast<float>(i) * 0.5f);
            nav::NavHit hit;
            JAGE_CHECK(mesh->sample(q, {}, hit) && std::abs(hit.point.y - q.y) <= step + 1e-5f);
        }
    }
}

JAGE_TEST(layers, a_portal_to_a_higher_neighbour_saturates_and_an_in_range_layer_keeps_its_bytes) {
    const nav::NavProfile p;
    const auto vx = d::voxels_of(p);
    nav::BakeTriangles g;
    d::add_quad(g, {-2, 1, -2}, {-2, 1, 34}, {34, 1, 34}, {34, 1, -2});
    const auto chf = compact_of(g, p, {0, 0});
    const auto change = [&](int beyond) {
        for (int z = 0; z < chf->height; ++z) for (int x = 0; x < chf->width; ++x) {
            const auto& c = chf->cells[x + z * chf->width];
            const int column = x - vx.border;
            const int offset = column >= vx.tile ? beyond : std::clamp(column * 2, 0, 252);
            for (std::uint32_t i = c.index; i < c.index + c.count; ++i)
                chf->spans[i].y = static_cast<unsigned short>(10 + offset);
        }
        return d::build_layers(*chf, vx.border, vx.height);
    };
    bool compared = false;
    const auto original = change(254);
    JAGE_CHECK(original.size() == 1 && equals_recast(*chf, vx, original, compared) && compared);
    const auto raised = change(257);
    JAGE_CHECK(raised.size() == 1 && keeps(*chf, vx, raised));
    if (raised.size() != 1) return;
    const auto at = static_cast<std::size_t>((vx.tile / 2 + 1) * vx.tile - 1);
    JAGE_CHECK((raised[0].cons[at] & (16u << 2)) != 0 && raised[0].heights[at] == 254);
}

// Acceptance: a layer's regions are Detour's on the reference scenes.
JAGE_TEST(layers, regions_are_detours_on_the_reference_scenes) {
    const nav::NavProfile p;
    const d::Voxels vx = d::voxels_of(p);
    std::uint32_t compared = 0;
    for (const std::string_view scene : d::reference_scenes()) {
        nav::TileSet set;
        std::string error;
        JAGE_CHECK(d::bake_reference(scene, set, error));
        for (nav::BakedTile& t : set.profiles[0].tiles) {
            d::RunLengthCoder coder;
            dtTileCacheAlloc alloc;
            dtTileCacheLayer* layer = nullptr;
            JAGE_CHECK(!dtStatusFailed(dtDecompressTileCacheLayer(&alloc, &coder, t.layer_data.data(), static_cast<int>(t.layer_data.size()), &layer)));
            d::LayerGrid g;
            g.width = layer->header->width;
            g.height = layer->header->height;
            const std::size_t cells = static_cast<std::size_t>(g.width) * static_cast<std::size_t>(g.height);
            g.heights.assign(layer->heights, layer->heights + cells);
            g.areas.assign(layer->areas, layer->areas + cells);
            std::vector<std::uint32_t> region;
            const std::uint32_t count = d::build_regions(g, vx.climb, region);
            JAGE_CHECK(!dtStatusFailed(dtBuildTileCacheRegions(&alloc, *layer, vx.climb)) && count == layer->regCount);
            bool same = true;
            for (std::size_t i = 0; i < cells; ++i) same = same && (layer->regs[i] == 0xff ? region[i] == ~0u : region[i] == layer->regs[i]);
            JAGE_CHECK(same);
            ++compared;
            dtFreeTileCacheLayer(&alloc, layer);
        }
    }
    std::printf("    %u layers compared\n", compared);
    JAGE_CHECK(compared > 20);
}

// Bug: ground under more than 63 separate walkable bits (rocks, crates) refused its tile, and with it its chunk; so did more than 255
// regions of a tile or of one layer.
JAGE_TEST(layers, a_floor_under_four_hundred_platforms_bakes) {
    nav::BakeTriangles g;
    d::add_quad(g, {0, 0, 0}, {0, 0, 60}, {60, 0, 60}, {60, 0, 0});
    for (int z = 0; z < 20; ++z)
        for (int x = 0; x < 20; ++x) {
            const float x0 = 0.5f + 3 * static_cast<float>(x), z0 = 0.5f + 3 * static_cast<float>(z);
            d::add_quad(g, {x0, 3, z0}, {x0, 3, z0 + 2}, {x0 + 2, 3, z0 + 2}, {x0 + 2, 3, z0});
        }
    nav::NavSettings settings;
    settings.profiles.push_back(nav::NavProfile{});
    settings.profiles[0].tile = 60;
    const Compact chf = compact_of(g, settings.profiles[0], nav::TileKey{0, 0});
    bool recast = true;
    (void)equals_recast(*chf, d::voxels_of(settings.profiles[0]), {}, recast);
    std::vector<nav::BakedTile> one, many;
    std::string error;
    const nav::TileKey key{0, 0};
    const bool baked = nav::bake_tiles(settings, 0, g, std::span<const nav::TileKey>(&key, 1), one, error);
    std::uint32_t polygons = 0;
    for (const nav::BakedTile& t : one) polygons += t.polygons;
    std::printf("    Recast's layers %d, baked %d: %zu layers, %u polygons %s\n", recast, baked, one.size(), polygons, error.c_str());
    JAGE_CHECK(!recast && baked && one.size() == 3 && polygons >= 401);
    const std::unique_ptr<nav::Mesh> m = nav::Mesh::create(settings, 0, 16, error);
    for (const nav::BakedTile& t : one) JAGE_CHECK(m->add_tile_copy(t.mesh_data, error));
    std::uint32_t on = 0;
    for (int z = 0; z < 20; ++z)
        for (int x = 0; x < 20; ++x) {
            nav::NavHit hit;
            on += m->sample(Vec3{1.5f + 3 * static_cast<float>(x), 3, 1.5f + 3 * static_cast<float>(z)}, {}, hit) && hit.point.y > 2.5f ? 1u : 0u;
        }
    const nav::PathResult r = m->find_path(Vec3{1, 0, 1}, Vec3{58, 0, 58}, {}, {});
    JAGE_CHECK(on == 400 && r.status == nav::NavStatus::Complete && !r.partial);
}

// Acceptance: broken ground in one connected layer of more than 248 regions is cut in two whose halves a path crosses, and every worker
// count gives the same bytes.
JAGE_TEST(layers, a_layer_of_too_many_regions_is_cut_and_still_connected) {
    nav::BakeTriangles g;
    d::add_quad(g, {0, 0, 0}, {0, 0, 60}, {60, 0, 60}, {60, 0, 0});
    nav::NavSettings settings;
    settings.profiles.push_back(nav::NavProfile{});
    settings.profiles[0].tile = 60;
    for (int z = 0; z < 25; ++z)
        for (int x = 0; x < 25; ++x) {
            // areas in a chessboard, so no two regions join
            const float x0 = 2.4f * static_cast<float>(x), z0 = 2.4f * static_cast<float>(z);
            if ((x + z) % 2 == 0) g.volumes.push_back(nav::BakeVolume{{{x0, 0, z0}, {x0, 0, z0 + 2.4f}, {x0 + 2.4f, 0, z0 + 2.4f}, {x0 + 2.4f, 0, z0}}, -1, 1, 5});
        }
    std::vector<nav::BakedTile> one, many;
    std::string error;
    const std::vector<nav::TileKey> keys{{0, 0}};
    const bool baked = nav::bake_tiles(settings, 0, g, keys, one, error);
    std::printf("    baked %d: %zu layers %s\n", baked, one.size(), error.c_str());
    JAGE_CHECK(baked && one.size() >= 2);
    const std::unique_ptr<nav::Mesh> m = nav::Mesh::create(settings, 0, 64, error);
    for (const nav::BakedTile& t : one) JAGE_CHECK(m->add_tile_copy(t.mesh_data, error));
    std::uint32_t reached = 0;
    for (int i = 0; i < 20; ++i) {
        const nav::PathResult r = m->find_path(Vec3{2, 0, 2}, Vec3{3.0f * static_cast<float>(i) + 1.2f, 0, 58}, {}, {});
        reached += r.status == nav::NavStatus::Complete && !r.partial ? 1u : 0u;
    }
    std::printf("    %u of 20 points across the cut reached\n", reached);
    JAGE_CHECK(reached == 20);
    const jage::jobs::ScopedStart pool(4);
    const nav::BakeTriangles broken = rough(3, 400);
    const nav::NavSettings plain;
    const std::vector<nav::TileKey> all = nav::tiles_touched(nav::profile_of(plain, 0), broken);
    JAGE_CHECK(nav::bake_tiles(plain, 0, broken, all, one, error, 1) && nav::bake_tiles(plain, 0, broken, all, many, error, 0) && one.size() == many.size());
    bool same = one.size() == many.size();
    for (std::size_t i = 0; same && i < one.size(); ++i) same = one[i].layer_data == many[i].layer_data && one[i].mesh_data == many[i].mesh_data;
    JAGE_CHECK(same);
}

// Bug: a polygon was flat between its corners, so over uneven ground it lay metres off and Sample took another floor for the one asked for.
JAGE_TEST(layers, two_uneven_floors_over_each_other_keep_their_heights) {
    // hills of 4 m over 24 m, and the same hills 3 m higher
    const auto height = [](double x, double z) { return static_cast<float>(2 * jage::core::detmath::sin(x * 0.26) + 2 * jage::core::detmath::cos(z * 0.23)); };
    nav::BakeTriangles g;
    for (const float up : {0.0f, 3.0f})
        for (int z = 0; z < 64; ++z)
            for (int x = 0; x < 64; ++x) {
                const auto at = [&](int i, int k) { return Vec3{static_cast<float>(i), height(i, k) + up, static_cast<float>(k)}; };
                d::add_quad(g, at(x, z), at(x, z + 1), at(x + 1, z + 1), at(x + 1, z));
            }
    const nav::NavSettings settings;
    const nav::NavProfile p = nav::profile_of(settings, 0);
    std::vector<nav::BakedTile> tiles;
    std::string error;
    JAGE_CHECK(nav::bake_tiles(settings, 0, g, nav::tiles_touched(p, g), tiles, error));
    const std::unique_ptr<nav::Mesh> m = nav::Mesh::create(settings, 0, 64, error);
    for (const nav::BakedTile& t : tiles) JAGE_CHECK(m->add_tile_copy(t.mesh_data, error));
    std::uint32_t asked = 0, wrong = 0;
    float most = 0;
    for (int z = 2; z < 62; ++z)
        for (int x = 2; x < 62; ++x)
            for (const float up : {0.0f, 3.0f}) {
                const Vec3 at{static_cast<float>(x), height(x, z) + up, static_cast<float>(z)};
                nav::NavHit hit;
                ++asked;
                const bool found = m->sample(at, {}, hit);
                const float off = found ? std::fabs(hit.point.y - at.y) : 9.0f;
                most = std::max(most, off);
                wrong += off > 0.5f ? 1u : 0u;
            }
    // a layer rebuilt without a change is its baked tile again
    bool same = true;
    for (const nav::BakedTile& t : tiles) {
        std::vector<std::uint8_t> again;
        std::uint32_t polygons = 0;
        same = same && nav::build_mesh_tile(p, t.layer_data, again, polygons, error) && again == t.mesh_data && polygons == t.polygons;
    }
    std::printf("    %u points on two floors 3 m apart: %u off their floor, at most %.3f m; %zu layers rebuilt alike %d\n", asked, wrong, static_cast<double>(most), tiles.size(), same);
    JAGE_CHECK(wrong == 0 && same);
}
