#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "edit_fixture.hpp"
#include "jage/core/detmath.hpp"
#include "jage/terrain/copy.hpp"

namespace {
namespace p = jage::platform;
namespace sc = jage::scene;
namespace tr = jage::terrain;
using terrain_test::World;

float hills(std::uint32_t gx, std::uint32_t gz) {
    const double raw = 10.0 + 0.25 * gx + 0.125 * gz + 4.0 * jage::core::detmath::sin(gx * 0.25) * jage::core::detmath::cos(gz * 0.2);
    return static_cast<float>(std::round(raw / 0.125) * 0.125);
}

template <typename Height>
void lay(const World& w, const Height& height) {
    const std::uint32_t n = w.terrain.samples, q = n - 1;
    for (std::uint32_t cz = 0; cz < w.grid.count_z; ++cz)
        for (std::uint32_t cx = 0; cx < w.grid.count_x; ++cx) {
            const std::string path = p::join(w.tile(cx, cz), sc::kTerrainFile);
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(path, bytes));
            for (std::uint32_t z = 0; z < n; ++z)
                for (std::uint32_t x = 0; x < n; ++x) {
                    const float h = height(cx * q + x, cz * q + z);
                    std::memcpy(bytes.data() + sizeof(sc::HeightsHead) + (static_cast<std::size_t>(z) * n + x) * sizeof(float), &h, sizeof h);
                }
            JAGE_CHECK(p::write_file(path, bytes));
        }
}

struct Ground {
    const World& w;
    std::vector<tr::EditTile> tiles;
    explicit Ground(const World& world) : w(world) { for (std::uint32_t z = 0; z < w.grid.count_z; ++z) for (std::uint32_t x = 0; x < w.grid.count_x; ++x) tiles.push_back(w.read(x, z)); }
    const tr::EditTile& of(std::uint32_t cell_x, std::uint32_t cell_z) const { return tiles[static_cast<std::size_t>(cell_z) * w.grid.count_x + cell_x]; }
    float height(std::uint32_t gx, std::uint32_t gz) const {
        const std::uint32_t q = w.terrain.samples - 1, cx = std::min(gx / q, w.grid.count_x - 1), cz = std::min(gz / q, w.grid.count_z - 1);
        return of(cx, cz).heights[static_cast<std::size_t>(gz - cz * q) * w.terrain.samples + (gx - cx * q)];
    }
    tr::QuadLayers layers(std::uint32_t x, std::uint32_t z) const {
        const std::uint32_t q = w.terrain.samples - 1;
        const tr::EditTile& t = of(x / q, z / q);
        const std::size_t i = static_cast<std::size_t>(z % q) * q + x % q;
        return {t.paint.empty() ? std::uint8_t{0} : t.paint[i], t.blend.empty() ? std::uint16_t{0} : t.blend[i]};
    }
    bool hole(std::uint32_t x, std::uint32_t z) const {
        const std::uint32_t q = w.terrain.samples - 1;
        const tr::EditTile& t = of(x / q, z / q);
        return !t.holes.empty() && t.holes[static_cast<std::size_t>(z % q) * q + x % q] != 0;
    }
};

void check_borders(const World& w) {
    tr::ValidateReport report;
    tr::validate_tiles(w.directory, "world", w.terrain, w.grid, 0, report);
    const std::uint32_t n = w.grid.count_x;
    JAGE_CHECK(report.ok() && report.samples_differing == 0 && report.borders_equal == 2 * n * (n - 1) && report.corners_equal == (n - 1) * (n - 1));
}
}  // namespace

JAGE_TEST(copy, a_copy_at_0_and_90_degrees_writes_the_bytes_of_the_same_stamp) {
    const tr::Region source{4, 6, 17, 13};
    constexpr std::uint32_t kAt = 26;  // over the corner of four chunks
    for (const std::uint32_t turn : {0u, 90u})
        for (const double scale : {1.0, 0.75, 1.3})
            for (const tr::StampBlend blend : {tr::StampBlend::Replace, tr::StampBlend::Add, tr::StampBlend::Min, tr::StampBlend::Max}) {
                World stamped("terrain-copy-stamp", 33, 2), copied("terrain-copy-copy", 33, 2);
                for (World* w : {&stamped, &copied}) {
                    w->terrain.base = -20.3; w->terrain.quantum = 0.01;  // no round numbers: what a stamp adds is its codes' metres
                    lay(*w, [&](std::uint32_t x, std::uint32_t z) { return tr::code_height(w->terrain, tr::height_code(w->terrain, hills(x, z) - static_cast<float>(0.25 * x + 0.125 * z))); });  // flat in the mean: up a slope Max has nothing to raise
                }
                std::string error;
                std::uint64_t off_grid = 0;
                const std::string file = p::join(stamped.folder, "region.raw");
                tr::Heightmap map;
                tr::Stamp patch;
                tr::StrokeEdit stamp;
                JAGE_CHECK(tr::export_region(stamped.directory, stamped.terrain, stamped.grid, source, file, tr::TileFormat::Raw, off_grid, error) && off_grid == 0);
                JAGE_CHECK(tr::read_heightmap(file, tr::TileFormat::Raw, map, error));
                JAGE_CHECK(tr::heightmap_stamp(map, {kAt, kAt, turn, scale, blend, 0.8f}, patch, error));
                JAGE_CHECK(tr::prepare_patch(stamped.directory, stamped.terrain, stamped.grid, patch, blend, 0.8f, stamp, error) && tr::write_edit(stamp, true, error));

                tr::CopySpec spec;
                spec.rect = source;
                spec.target_x = kAt + (turn == 90 ? source.depth - 1.0 : source.width - 1.0) * 0.5 * scale;
                spec.target_z = kAt + (turn == 90 ? source.width - 1.0 : source.depth - 1.0) * 0.5 * scale;
                spec.angle = turn;
                spec.scale = scale;
                spec.blend = blend;
                spec.strength = 0.8f;
                spec.paint = spec.holes = false;
                tr::CopyResult copy;
                JAGE_CHECK(tr::prepare_copy(copied.directory, copied.terrain, copied.grid, spec, copy, error) && tr::write_edit(copy.edit, true, error));
                JAGE_CHECK(copy.heights > 0 && copy.heights == copy.edit.changed && copy.edit.changed == stamp.changed);
                JAGE_CHECK(stamped.hash() == copied.hash());
                check_borders(copied);
            }
}

JAGE_TEST(copy, a_polygon_with_a_hole_at_30_degrees_equals_the_reference_within_a_height_code) {
    World w("terrain-copy-30", 33, 2);
    lay(w, hills);
    const auto before = w.hash();
    tr::CopySpec spec;
    spec.polygon.outline = {{4, 4}, {28, 4}, {28, 14}, {18, 14}, {18, 28}, {4, 28}};
    spec.polygon.holes = {{{8, 8}, {13, 8}, {13, 13}, {8, 13}}};
    spec.target_x = spec.target_z = 34;
    spec.angle = 30;
    spec.height_offset = 2.5f;
    spec.falloff = 6;
    spec.paint = spec.holes = false;
    tr::CopyResult copy;
    std::string error;
    JAGE_CHECK(tr::prepare_copy(w.directory, w.terrain, w.grid, spec, copy, error) && tr::write_edit(copy.edit, true, error));
    check_borders(w);
    const Ground ground(w);
    // computed from the same surface by a separate program (Python, math.sin and math.cos)
    const struct { std::uint32_t x, z; float height; } known[] = {{34, 30, 23.644694f}, {30, 32, 16.404329f}, {32, 32, 19.447847f}, {33, 33, 20.042468f}, {26, 36, 16.904329f}, {48, 32, 23.157855f}, {44, 26, 22.363798f}};
    for (const auto& k : known) JAGE_CHECK(std::fabs(ground.height(k.x, k.z) - k.height) < 0.001f);
    // every sample of the world by the plain formulas: the place turned back, even crossings, the distance to each edge
    const auto distance = [](const std::vector<tr::Point2>& ring, double x, double z, bool& inside) {
        double nearest = 1e9;
        for (std::size_t i = 0; i < ring.size(); ++i) {
            const tr::Point2 a = ring[i], b = ring[(i + 1) % ring.size()];
            if ((a.z > z) != (b.z > z) && x < a.x + (z - a.z) * (b.x - a.x) / (b.z - a.z)) inside = !inside;
            const double dx = b.x - a.x, dz = b.z - a.z, t = std::clamp(((x - a.x) * dx + (z - a.z) * dz) / (dx * dx + dz * dz), 0.0, 1.0);
            nearest = std::min(nearest, std::hypot(x - a.x - dx * t, z - a.z - dz * t));
        }
        return nearest * 2;  // metres between samples
    };
    const double c = std::sqrt(3.0) / 2, s = 0.5;
    std::uint32_t covered = 0;
    float worst = 0;
    for (std::uint32_t gz = 0; gz <= 64; ++gz)
        for (std::uint32_t gx = 0; gx <= 64; ++gx) {
            const double x = 16 + c * (gx - 34.0) + s * (gz - 34.0), z = 16 - s * (gx - 34.0) + c * (gz - 34.0);
            bool in = false, cut = false;
            const double edge = std::min(distance(spec.polygon.outline, x, z, in), distance(spec.polygon.holes[0], x, z, cut));
            double want = static_cast<double>(hills(gx, gz));
            if (in && !cut) {
                const auto x0 = static_cast<std::uint32_t>(x), z0 = static_cast<std::uint32_t>(z);
                const double fx = x - x0, fz = z - z0, t = std::min(1.0, edge / 6);
                const auto at = [&](std::uint32_t dx, std::uint32_t dz) { return static_cast<double>(hills(x0 + dx, z0 + dz)); };
                const double from = (at(0, 0) * (1 - fx) + at(1, 0) * fx) * (1 - fz) + (at(0, 1) * (1 - fx) + at(1, 1) * fx) * fz + 2.5;
                want += (from - want) * t * t * (3 - 2 * t);
                ++covered;
            }
            worst = std::max(worst, std::fabs(ground.height(gx, gz) - static_cast<float>(want)));
        }
    JAGE_CHECK(covered >= 409 && covered <= 412 && copy.heights >= 400 && copy.heights <= 412 && worst < 0.125f);
    JAGE_CHECK(tr::write_edit(copy.edit, false, error) && w.hash() == before);
}

JAGE_TEST(copy, the_edge_is_fitted_to_the_targets_ground_in_the_mean) {
    World w("terrain-copy-fit", 33, 2);
    lay(w, [](std::uint32_t x, std::uint32_t) { return x < 24 ? 20.0f : 45.5f; });
    tr::CopySpec spec;
    spec.rect = {2, 2, 13, 13};
    spec.target_x = spec.target_z = 45;
    spec.angle = 45;
    spec.fit_edge = true;
    tr::CopyResult copy;
    std::string error;
    JAGE_CHECK(tr::prepare_copy(w.directory, w.terrain, w.grid, spec, copy, error));
    JAGE_CHECK(copy.height_offset == 25.5 && copy.heights == 0);  // a plateau onto a plateau
    spec.target_x = 200;
    JAGE_CHECK(!tr::prepare_copy(w.directory, w.terrain, w.grid, spec, copy, error) && error.find("beyond the world") != std::string::npos && copy.edit.tiles.empty());
}

JAGE_TEST(copy, paint_with_its_second_layer_and_holes_land_on_the_turned_quads) {
    World w("terrain-copy-quads", 33, 2);
    w.terrain.layers = {"grass", "rock", "sand", "snow"};
    constexpr std::uint32_t q = 32;
    const auto source = [](std::uint32_t x, std::uint32_t z) { return x < 16 ? tr::QuadLayers{1, static_cast<std::uint16_t>(3u | (((x * 7 + z) % 200 + 1) << 8))} : tr::QuadLayers{2, 0}; };
    std::vector<std::uint8_t> paint, holes;
    std::vector<std::uint16_t> blend;
    for (std::uint32_t z = 0; z < q; ++z) for (std::uint32_t x = 0; x < q; ++x) { paint.push_back(source(x, z).first); blend.push_back(source(x, z).blend); holes.push_back(x >= 10 && x <= 13 && z >= 10 && z <= 15 ? 1 : 0); }
    for (std::uint32_t cz = 0; cz < 2; ++cz)
        for (std::uint32_t cx = 0; cx < 2; ++cx) {
            const bool from = cx == 0 && cz == 0;
            JAGE_CHECK(p::write_file(p::join(w.tile(cx, cz), sc::kPaintFile), sc::paint_bytes(q, from ? paint : std::vector<std::uint8_t>(paint.size(), 0))));
            if (from) JAGE_CHECK(p::write_file(p::join(w.tile(cx, cz), sc::kBlendFile), sc::blend_bytes(q, blend)) && p::write_file(p::join(w.tile(cx, cz), sc::kHolesFile), sc::holes_bytes(q, holes)));
            else JAGE_CHECK(p::remove_file(p::join(w.tile(cx, cz), sc::kHolesFile)));
        }
    const auto before = w.hash();
    tr::CopySpec spec;
    spec.rect = {4, 4, 25, 25};
    spec.target_x = spec.target_z = 44;
    spec.angle = 90;
    spec.heights = false;
    tr::CopyResult copy;
    std::string error;
    JAGE_CHECK(tr::prepare_copy(w.directory, w.terrain, w.grid, spec, copy, error) && copy.heights == 0 && copy.holes == 24 && tr::write_edit(copy.edit, true, error));
    {
        // a quarter turn brings every quad over whole, both layers and their share: +x of the source runs along +z of the target
        const Ground ground(w);
        std::uint32_t wrong = 0;
        for (std::uint32_t z = 4; z < 28; ++z) for (std::uint32_t x = 4; x < 28; ++x) if (!(ground.layers(59 - z, 28 + x) == source(x, z)) || ground.hole(59 - z, 28 + x) != (holes[z * q + x] != 0)) ++wrong;
        JAGE_CHECK(wrong == 0);
    }
    JAGE_CHECK(tr::write_edit(copy.edit, false, error) && w.hash() == before);

    spec.angle = 30;
    spec.falloff = 6;
    JAGE_CHECK(tr::prepare_copy(w.directory, w.terrain, w.grid, spec, copy, error) && tr::write_edit(copy.edit, true, error));
    const Ground ground(w);
    std::uint32_t mixed = 0, whole = 0, faded = 0, cut = 0;
    for (std::uint32_t z = q; z < 2 * q; ++z)
        for (std::uint32_t x = q; x < 2 * q; ++x) {
            const tr::Point2 at = copy.transform.to_source(x + 0.5, z + 0.5);
            const double edge = std::min({at.x - 4, at.z - 4, 28 - at.x, 28 - at.z});
            const tr::QuadLayers got = ground.layers(x, z);
            if (edge < 0) { JAGE_CHECK(got == tr::QuadLayers{}); continue; }
            if (edge < 0.5) { if (got.first == 0) ++faded; continue; }  // the target's own grass holds most of the quad there
            if (edge < 3) continue;                                    // 6 metres
            if (at.x > 16.8) { JAGE_CHECK(got == (tr::QuadLayers{2, 0})); ++whole; }
            else if (at.x > 15.7 && at.x < 16.3) { JAGE_CHECK(got.first == 1 || got.first == 2); if (got.blend != 0) ++mixed; }
            else if (at.x < 15.2) JAGE_CHECK(got.first == 1 && (got.blend & 0xFFu) == 3);
            if (at.x > 10.5 && at.x < 13.5 && at.z > 10.5 && at.z < 15.5) { JAGE_CHECK(ground.hole(x, z)); ++cut; }
            if (at.x < 9.2 || at.x > 14.8 || at.z < 9.2 || at.z > 16.8) JAGE_CHECK(!ground.hole(x, z));
        }
    JAGE_CHECK(whole > 60 && mixed > 3 && faded > 10 && cut > 8);
    JAGE_CHECK(tr::write_edit(copy.edit, false, error) && w.hash() == before);
}

JAGE_TEST(copy, a_target_over_its_source_takes_the_ground_from_before_the_copy) {
    World copied("terrain-copy-overlap", 17, 3), stamped("terrain-copy-apart", 17, 3);
    lay(copied, hills); lay(stamped, hills);
    tr::CopySpec spec;
    spec.rect = {8, 8, 25, 25};  // four chunk corners inside
    spec.target_x = 22; spec.target_z = 24;
    spec.angle = 90;
    spec.paint = spec.holes = false;
    tr::CopyResult copy;
    std::string error;
    JAGE_CHECK(tr::prepare_copy(copied.directory, copied.terrain, copied.grid, spec, copy, error) && tr::write_edit(copy.edit, true, error));
    const std::string file = p::join(stamped.folder, "kept.raw");
    std::uint64_t off_grid = 0;
    tr::Heightmap map;
    tr::Stamp patch;
    tr::StrokeEdit stamp;
    JAGE_CHECK(tr::export_region(stamped.directory, stamped.terrain, stamped.grid, spec.rect, file, tr::TileFormat::Raw, off_grid, error) && off_grid == 0 && tr::read_heightmap(file, tr::TileFormat::Raw, map, error));
    JAGE_CHECK(tr::heightmap_stamp(map, {10, 12, 90, 1, tr::StampBlend::Replace, 1}, patch, error));
    JAGE_CHECK(tr::prepare_patch(stamped.directory, stamped.terrain, stamped.grid, patch, tr::StampBlend::Replace, 1, stamp, error) && tr::write_edit(stamp, true, error));
    JAGE_CHECK(copied.hash() == stamped.hash());
    check_borders(copied);
}

JAGE_TEST(copy, points_in_the_source_get_their_ground_before_and_after) {
    World w("terrain-copy-points", 33, 2);
    lay(w, hills);
    std::vector<std::uint8_t> holes(32 * 32, 0);
    holes[16 * 32 + 16] = 1;
    JAGE_CHECK(p::write_file(p::join(w.tile(0, 0), sc::kHolesFile), sc::holes_bytes(32, holes)));
    tr::CopySpec spec;
    spec.rect = {4, 4, 21, 21};
    spec.target_x = 45; spec.target_z = 44;
    spec.angle = 180;
    spec.height_offset = 3;
    std::vector<tr::CopyPoint> points{{9.25, 7.5}, {16.5, 16.5}, {20, 20}};  // the second stands over the hole
    tr::CopyResult copy;
    std::string error;
    JAGE_CHECK(tr::prepare_copy(w.directory, w.terrain, w.grid, spec, copy, error, nullptr, points) && tr::write_edit(copy.edit, true, error));
    // the diagonal runs from (0, 0) to (1, 1): 9.25, 7.5 lies in the triangle of (0, 1)
    const float a = hills(9, 7), b = hills(9, 8), d = hills(10, 8), expected = a + (d - b) * 0.25f + (b - a) * 0.5f;
    JAGE_CHECK(points[0].had_ground && std::fabs(points[0].before - expected) < 1e-4f && points[0].has_ground);
    JAGE_CHECK(!points[1].had_ground && !points[1].has_ground);
    const Ground ground(w);
    const tr::Point2 there = copy.transform.to_target(20, 20);
    JAGE_CHECK(points[2].had_ground && points[2].before == hills(20, 20) && points[2].has_ground && there.x == 39 && there.z == 38);
    JAGE_CHECK(points[2].after == ground.height(39, 38) && points[2].after == hills(20, 20) + 3);
    JAGE_CHECK(std::fabs(points[0].change) < 1e-4f && std::fabs(points[2].change) < 1e-4f);  // no edge and no blend: the area alone
    spec.target_x = 60;  // the source's low side lands beyond the world, its high side in it
    points = {{5, 14}, {23, 14}};
    JAGE_CHECK(tr::prepare_copy(w.directory, w.terrain, w.grid, spec, copy, error, nullptr, points) && !points[0].has_ground && points[1].has_ground);
}

JAGE_TEST(copy, wrong_specs_torn_borders_and_a_cancel_leave_no_edit) {
    World w("terrain-copy-refused", 9, 2);
    const auto before = w.hash();
    tr::CopySpec good;
    good.rect = {0, 0, 5, 5};
    good.target_x = good.target_z = 10;
    tr::CopyTransform t;
    std::string error;
    JAGE_CHECK(tr::check_copy(w.terrain, w.grid, good, t, error));
    const auto refused = [&](auto change, std::string_view why) {
        tr::CopySpec s = good;
        change(s);
        JAGE_CHECK(!tr::check_copy(w.terrain, w.grid, s, t, error) && error.find(why) != std::string::npos);
    };
    refused([](tr::CopySpec& s) { s.fit_edge = true; s.height_offset = 1; }, "not both");
    refused([](tr::CopySpec& s) { s.fit_edge = true; s.blend = tr::StampBlend::Add; }, "fit_edge");
    refused([](tr::CopySpec& s) { s.scale = 0; }, "scale");
    refused([](tr::CopySpec& s) { s.angle = std::nan(""); }, "angle");
    refused([](tr::CopySpec& s) { s.target_x = 1e300; }, "target");
    refused([](tr::CopySpec& s) { s.rect.width = 40; }, "exceed the world sample grid");
    refused([](tr::CopySpec& s) { s.polygon.outline = {{-1, 0}, {5, 0}, {5, 5}}; }, "must lie in the world");
    refused([](tr::CopySpec& s) { s.polygon.outline = {{0, 0}, {5, 5}, {5, 0}, {0, 5}}; }, "cross");
    refused([](tr::CopySpec& s) { s.polygon.outline = {{0, 0}, {5, 0}, {5, 5}}; s.polygon.falloff_in = 2; s.falloff = 2; }, "not both");

    tr::CopyResult copy;
    std::vector<std::string> steps;
    good.fit_edge = true;
    JAGE_CHECK(tr::prepare_copy(w.directory, w.terrain, w.grid, good, copy, error, nullptr, {}, [&](std::string_view step, std::uint64_t done, std::uint64_t total) { JAGE_CHECK(done < total); if (steps.empty() || steps.back() != step) steps.emplace_back(step); return true; }));
    JAGE_CHECK(steps == std::vector<std::string>({"Reads the source", "Fits the edge", "Computes the target"}) && copy.paint == 0);
    for (const std::string& stop : steps) {
        JAGE_CHECK(!tr::prepare_copy(w.directory, w.terrain, w.grid, good, copy, error, nullptr, {}, [&](std::string_view step, std::uint64_t, std::uint64_t) { return step != stop; }));
        JAGE_CHECK(error == "cancelled" && copy.edit.tiles.empty() && w.hash() == before);
    }
    // one side of a border another program moved: the copy would tear it further
    std::vector<std::uint8_t> bytes;
    const std::string torn = p::join(w.tile(1, 0), sc::kTerrainFile);
    JAGE_CHECK(p::read_file(torn, bytes));
    const float off = 11;
    std::memcpy(bytes.data() + sizeof(sc::HeightsHead) + 9 * sizeof(float), &off, sizeof off);
    JAGE_CHECK(p::write_file(torn, bytes));
    good.fit_edge = false;
    good.target_z = 4;
    JAGE_CHECK(!tr::prepare_copy(w.directory, w.terrain, w.grid, good, copy, error) && error.find("shared sample (8, 1) differs") != std::string::npos && copy.edit.tiles.empty());
}

JAGE_TEST(copy, a_target_moves_onto_whole_samples_at_quarter_turns_only) {
    World w("terrain-copy-snap", 33, 2);
    tr::CopySpec spec;
    spec.rect = {3, 5, 8, 11};
    spec.target_x = 40.3; spec.target_z = 41.8;
    tr::CopyTransform t;
    std::string error;
    for (const double turn : {0.0, 90.0, 180.0, 270.0}) {
        spec.angle = turn;
        JAGE_CHECK(tr::check_copy(w.terrain, w.grid, spec, t, error));
        const tr::Point2 to = tr::copy_target_on_samples(t);
        JAGE_CHECK(std::fabs(to.x - 40.3) <= 0.5 && std::fabs(to.z - 41.8) <= 0.5);
        t.dst_x = to.x; t.dst_z = to.z;
        const tr::Point2 corner = t.to_target(3, 5);
        JAGE_CHECK(corner.x == std::round(corner.x) && corner.z == std::round(corner.z));
    }
    spec.angle = 30;
    JAGE_CHECK(tr::check_copy(w.terrain, w.grid, spec, t, error) && tr::copy_target_on_samples(t).x == 40.3);
}
