#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <limits>

#include "edit_fixture.hpp"
#include "jage/physics/physics.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/package.hpp"

namespace tr = jage::terrain;
namespace sc = jage::scene;
namespace st = jage::streaming;
namespace p = jage::platform;

JAGE_TEST(edit, a_forty_metre_corner_stroke_survives_save_reload_and_byte_exact_undo_redo) {
    terrain_test::World world("terrain-edit-corner", 65);
    const auto before = world.hash();
    tr::Stroke stroke;
    stroke.x = stroke.z = 64; stroke.radius = 40; stroke.strength = 0.1f;
    const tr::StrokeEdit edit = world.apply(stroke);
    JAGE_CHECK(edit.tiles.size() == 4 && edit.changed == 5013);
    const auto after = world.hash();
    JAGE_CHECK(after != before);
    for (const auto& diff : edit.tiles) JAGE_CHECK(!diff.blocks.empty() && diff.region.x1 > diff.region.x0 && diff.region.z1 > diff.region.z0);
    sc::Document reload;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(reload.load(world.directory, issues) && reload.save());
    JAGE_CHECK(world.hash() == after);
    tr::ValidateReport report;
    std::string error;
    JAGE_CHECK(tr::validate_world(world.project, "world", 1, report, error));
    JAGE_CHECK(report.ok() && report.borders_equal == 4 && report.corners_equal == 1 && report.off_grid > 0);
    for (std::uint32_t z = 0; z < 2; ++z)
        for (std::uint32_t x = 0; x < 2; ++x) {
            const tr::EditTile tile = world.read(x, z);
            const std::size_t at = static_cast<std::size_t>(z == 0 ? 64 : 0) * 65 + (x == 0 ? 64 : 0);
            std::vector<float> apron;
            jage::core::Sha256 digest;
            JAGE_CHECK(tr::apron_heights(p::join(world.directory, "chunks"), world.grid, x, z, tile.base, 65, apron, digest, error, nullptr, &world.terrain));
            JAGE_CHECK(digest == report.aprons[z * 2 + x]);
            const std::size_t apron_at = static_cast<std::size_t>((z == 0 ? 64 : 0) + tr::kApron) * 69 + (x == 0 ? 64 : 0) + tr::kApron;
            JAGE_CHECK(apron[apron_at] == 10.125f);
            JAGE_CHECK(tile.base[at] == 10 && tile.heights[at] == 10.1f && tile.sculpt.at(x == 0 ? 64 : 0, z == 0 ? 64 : 0) == 0.1f);
        }
    tr::TileReport exported;
    const std::string export_dir = p::join(world.folder, "export");
    JAGE_CHECK(tr::export_tiles(world.project, "world", export_dir, tr::TileFormat::Raw, 1, exported, error));
    std::vector<std::uint8_t> raw;
    JAGE_CHECK(p::read_file(p::join(export_dir, "001_001.r16"), raw));
    JAGE_CHECK(raw.size() >= 2 && raw[0] == 81 && raw[1] == 0);
    JAGE_CHECK(tr::write_edit(edit, false, error) && world.hash() == before);
    JAGE_CHECK(tr::validate_world(world.project, "world", 1, report, error) && report.ok());
    JAGE_CHECK(tr::write_edit(edit, true, error) && world.hash() == after);
    tr::Stroke restore = stroke; restore.brush = tr::Brush::Restore;
    const tr::StrokeEdit restored = world.apply(restore);
    JAGE_CHECK(world.hash() == before);
    JAGE_CHECK(tr::write_edit(restored, false, error) && world.hash() == after);
}

namespace {
// Every chunk's server package read from disk, its physics block restored, the decoded edge heights of its terrain.
struct PackedEdges { std::vector<float> west, east, south, north; jage::core::Sha256 bytes; };
bool load_packages(const terrain_test::World& world, std::uint32_t s, PackedEdges (&out)[4]) {
    std::string error;
    for (std::uint32_t k = 0; k < 4; ++k) {
        std::vector<std::uint8_t> bytes;
        st::ServerPackage pkg;
        jage::physics::PreparedBlock block;
        bool restored = false;
        if (!p::read_file(st::packed_package_path(world.project, "world", st::PackageTarget::Server, world.grid.key_of(k % 2, k / 2)), bytes) ||
            !st::decode_server_package(bytes, pkg, error) || !st::prepare_package_block(pkg, k, block, restored, error)) {
            std::printf("package %u: %s\n", k, error.c_str());
            return false;
        }
        PackedEdges& e = out[k];
        e.bytes = jage::core::sha256(bytes);
        e.west.resize(s); e.east.resize(s); e.south.resize(s); e.north.resize(s);
        for (std::uint32_t i = 0; i < s; ++i)
            if (!jage::physics::static_block_terrain_height(block, 0, i, e.west[i]) || !jage::physics::static_block_terrain_height(block, s - 1, i, e.east[i]) ||
                !jage::physics::static_block_terrain_height(block, i, 0, e.south[i]) || !jage::physics::static_block_terrain_height(block, i, s - 1, e.north[i])) return false;
    }
    return true;
}
bool bits_equal(const std::vector<float>& a, const std::vector<float>& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
}
}

JAGE_TEST(edit, a_sculpted_corner_survives_pack_unload_and_reload_and_undo_packs_the_same_bytes) {
    jage::physics::link_physics_components();
    terrain_test::World world("terrain-edit-pack", 65);
    std::string error;
    st::PackResult packed;
    JAGE_CHECK(st::pack_world(world.project, "world", st::PackageTarget::Server, 1, packed, error) && packed.baked == 4);
    PackedEdges plain[4];
    JAGE_CHECK(load_packages(world, 65, plain));
    tr::Stroke stroke;
    stroke.x = stroke.z = 64; stroke.radius = 40; stroke.strength = 0.1f;
    const tr::StrokeEdit edit = world.apply(stroke);
    JAGE_CHECK(st::pack_world(world.project, "world", st::PackageTarget::Server, 1, packed, error) && packed.baked == 4 && packed.reused == 0);
    PackedEdges loaded[4], reloaded[4];
    JAGE_CHECK(load_packages(world, 65, loaded));
    JAGE_CHECK(load_packages(world, 65, reloaded));
    std::uint32_t differ = 0;
    for (std::uint32_t k = 0; k < 4; ++k)
        differ += (loaded[k].bytes == reloaded[k].bytes && bits_equal(loaded[k].east, reloaded[k].east) && bits_equal(loaded[k].north, reloaded[k].north)) ? 0u : 1u;
    differ += bits_equal(loaded[0].east, loaded[1].west) ? 0u : 1u;
    differ += bits_equal(loaded[2].east, loaded[3].west) ? 0u : 1u;
    differ += bits_equal(loaded[0].north, loaded[2].south) ? 0u : 1u;
    differ += bits_equal(loaded[1].north, loaded[3].south) ? 0u : 1u;
    const float corner[4] = {loaded[0].east[64], loaded[1].west[64], loaded[2].east[0], loaded[3].west[0]};
    for (const float c : corner) differ += std::bit_cast<std::uint32_t>(c) == std::bit_cast<std::uint32_t>(corner[0]) ? 0u : 1u;
    std::printf("after the stroke: corner %.6f m in all four packages (unsculpted %.6f m), %u mismatches\n", static_cast<double>(corner[0]), static_cast<double>(plain[0].east[64]), differ);
    JAGE_CHECK(differ == 0 && corner[0] > plain[0].east[64] && std::abs(static_cast<double>(corner[0]) - 10.1) <= 0.0625);
    JAGE_CHECK(tr::write_edit(edit, false, error));
    JAGE_CHECK(st::pack_world(world.project, "world", st::PackageTarget::Server, 1, packed, error) && packed.chunks == 4 && packed.baked == 4);
    PackedEdges undone[4];
    JAGE_CHECK(load_packages(world, 65, undone));
    for (std::uint32_t k = 0; k < 4; ++k) JAGE_CHECK(undone[k].bytes == plain[k].bytes);
}

namespace {
// chunk k's tile from disk as u16 codes on the world's grid: the client package's, and the server package's physics block's
bool client_codes(const terrain_test::World& world, std::uint32_t k, std::uint32_t s, std::vector<std::uint16_t>& out) {
    std::vector<std::uint8_t> bytes;
    st::ClientPackage pkg;
    std::string error;
    if (!p::read_file(st::packed_package_path(world.project, "world", st::PackageTarget::Client, world.grid.key_of(k % 2, k / 2)), bytes) || !st::decode_client_package(bytes, pkg, error)) {
        std::printf("client package %u: %s\n", k, error.c_str());
        return false;
    }
    out.clear();
    const std::size_t side = s + 2 * tr::kApron;
    if (pkg.terrain.codes.size() != side * side) return false;
    for (std::size_t z = 0; z < s; ++z)
        for (std::size_t x = 0; x < s; ++x) out.push_back(pkg.terrain.codes[(z + tr::kApron) * side + x + tr::kApron]);
    return true;
}
bool server_codes(const terrain_test::World& world, std::uint32_t k, std::uint32_t s, std::vector<std::uint16_t>& out) {
    std::vector<std::uint8_t> bytes;
    st::ServerPackage pkg;
    jage::physics::PreparedBlock block;
    std::string error;
    bool restored = false;
    if (!p::read_file(st::packed_package_path(world.project, "world", st::PackageTarget::Server, world.grid.key_of(k % 2, k / 2)), bytes) ||
        !st::decode_server_package(bytes, pkg, error) || !st::prepare_package_block(pkg, k, block, restored, error)) {
        std::printf("server package %u: %s\n", k, error.c_str());
        return false;
    }
    out.clear();
    for (std::uint32_t z = 0; z < s; ++z)
        for (std::uint32_t x = 0; x < s; ++x) {
            float h = 0;
            if (!jage::physics::static_block_terrain_height(block, x, z, h)) return false;
            out.push_back(tr::height_code(world.terrain, h));
        }
    return true;
}
}

JAGE_TEST(edit, client_packages_take_sculpted_heights_on_the_grid_and_only_the_edit_goes_stale) {
    jage::physics::link_physics_components();
    terrain_test::World world("terrain-edit-client", 65);
    std::string error;
    st::PackResult client, server;
    const bool plain = st::pack_world(world.project, "world", st::PackageTarget::Client, 1, client, error);
    if (!plain) std::printf("%s\n", error.c_str());
    JAGE_CHECK(plain && client.baked == 4);
    std::vector<std::uint8_t> far_before, far_after;
    JAGE_CHECK(p::read_file(st::far_terrain_path(world.project, "world"), far_before));
    tr::Stroke stroke;
    stroke.x = stroke.z = 64; stroke.radius = 40; stroke.strength = 0.1f;
    const tr::StrokeEdit corner = world.apply(stroke);
    const bool packed = st::pack_world(world.project, "world", st::PackageTarget::Client, 1, client, error) && st::pack_world(world.project, "world", st::PackageTarget::Server, 1, server, error);
    if (!packed) std::printf("%s\n", error.c_str());
    JAGE_CHECK(packed && client.baked == 4);
    std::uint32_t differ = 0, sculpted = 0;
    for (std::uint32_t k = 0; k < 4; ++k) {
        std::vector<std::uint16_t> drawn, stood;
        const bool read = client_codes(world, k, 65, drawn) && server_codes(world, k, 65, stood);
        JAGE_CHECK(read);
        if (!read) return;
        for (std::size_t i = 0; i < drawn.size(); ++i) { differ += drawn[i] == stood[i] ? 0u : 1u; sculpted += drawn[i] != 80 ? 1u : 0u; }
    }
    std::printf("client and server tiles as u16 codes: %u of %d samples differ, %u sculpted\n", differ, 4 * 65 * 65, sculpted);
    JAGE_CHECK(differ == 0 && sculpted > 0);
    JAGE_CHECK(p::read_file(st::far_terrain_path(world.project, "world"), far_after) && far_after != far_before);
    JAGE_CHECK(tr::write_edit(corner, false, error));
    JAGE_CHECK(st::pack_world(world.project, "world", st::PackageTarget::Client, 1, client, error) && client.baked == 4);
    JAGE_CHECK(p::read_file(st::far_terrain_path(world.project, "world"), far_after) && far_after == far_before);
    stroke.x = stroke.z = 32; stroke.radius = 8;
    (void)world.apply(stroke);
    JAGE_CHECK(st::pack_world(world.project, "world", st::PackageTarget::Client, 1, client, error) && client.baked == 1 && client.reused == 3);
    tr::TileReport tiles;
    const std::string folder = p::join(world.folder, "tiles");
    JAGE_CHECK(tr::export_tiles(world.project, "world", folder, tr::TileFormat::Raw, 1, tiles, error));
    JAGE_CHECK(tr::import_tiles(world.project, "world", folder, tr::ImportOptions{}, tiles, error));
    JAGE_CHECK(!p::exists(p::join(world.tile(0, 0), tr::kSculptFile)) && world.read(0, 0).base[32 * 65 + 32] == 10.125f);
}

JAGE_TEST(edit, seven_brushes_pin_samples_and_stacked_diffs_restore_exact_bytes) {
    terrain_test::World world("terrain-edit-brushes");
    world.base(9, 8, 19);
    const auto before = world.hash();
    tr::Stroke s;
    s.x = s.z = 8; s.radius = 16; s.strength = 0.5f; s.falloff = tr::Falloff::Linear;
    const tr::Brush brushes[] = {tr::Brush::Raise, tr::Brush::Lower, tr::Brush::Smooth, tr::Brush::Flatten, tr::Brush::Ramp, tr::Brush::Noise, tr::Brush::Stamp};
    const float expected[] = {10.5f, 9.5f, 10.5f, 12.0f, 12.0f, 0.0f, 13.0f};
    std::string error;
    for (std::size_t i = 0; i < std::size(brushes); ++i) {
        s.brush = brushes[i]; s.height = 14; s.end_x = 10; s.end_z = 8; s.end_height = 18; s.seed = 123;
        s.stamp = tr::Stamp{8, 8, 2, 1, {16, 20}};
        const tr::StrokeEdit edit = world.apply(s);
        const auto tile = world.read(1, 1);
        if (s.brush != tr::Brush::Noise) JAGE_CHECK(tile.heights[0] == expected[i]);
        else JAGE_CHECK(std::bit_cast<std::uint32_t>(tile.heights[0]) == 0x41268720u);
        if (s.brush == tr::Brush::Raise) JAGE_CHECK(tile.heights[1] == 19.25f && tile.heights[2] == 10);
        if (s.brush == tr::Brush::Smooth) JAGE_CHECK(tile.heights[1] == 17.0f);
        if (s.brush == tr::Brush::Ramp) JAGE_CHECK(tile.heights[1] == 17.5f && tile.heights[2] == 14);
        if (s.brush == tr::Brush::Stamp) JAGE_CHECK(tile.heights[1] == 19.25f && tile.heights[2] == 10);
        JAGE_CHECK(tr::write_edit(edit, false, error) && world.hash() == before);
    }
    s.brush = tr::Brush::Raise; s.falloff = tr::Falloff::Smooth; s.radius = 32;
    JAGE_CHECK(tr::brush_weight(s, 9, 8, 8) == 0.84375f);
    s.falloff = tr::Falloff::Linear;
    JAGE_CHECK(tr::brush_weight(s, 9, 8, 8) == 0.75f);
    s.brush = tr::Brush::Raise; s.strength = 0.1f; s.radius = 8; s.falloff = tr::Falloff::Constant;
    const auto first = world.apply(s);
    const auto first_hash = world.hash();
    const auto second = world.apply(s);
    const auto second_hash = world.hash();
    JAGE_CHECK(tr::write_edit(second, false, error) && world.hash() == first_hash);
    JAGE_CHECK(tr::write_edit(second, true, error) && world.hash() == second_hash);
    JAGE_CHECK(tr::write_edit(second, false, error));
    JAGE_CHECK(tr::write_edit(first, false, error) && world.hash() == before);
}

JAGE_TEST(edit, a_seeded_set_of_strokes_over_borders_and_the_corner_leaves_the_validator_without_a_mismatch) {
    terrain_test::World world("terrain-edit-seeded", 17);
    std::uint32_t state = 7;
    const auto next = [&](std::uint32_t n) { state = state * 1664525u + 1013904223u; return (state >> 8) % n; };
    std::uint64_t changed = 0;
    for (std::uint32_t i = 0; i < 24; ++i) {
        tr::Stroke s;
        s.brush = static_cast<tr::Brush>(i % 8);
        s.x = static_cast<double>(next(33)); s.z = static_cast<double>(next(33));
        s.end_x = static_cast<double>(next(33)); s.end_z = static_cast<double>(next(33));
        if (s.end_x == s.x && s.end_z == s.z) s.end_x = s.x == 0 ? 1 : s.x - 1;
        s.radius = static_cast<float>(4 + next(37));
        s.falloff = static_cast<tr::Falloff>(next(3));
        const bool blend = s.brush == tr::Brush::Smooth || s.brush == tr::Brush::Flatten || s.brush == tr::Brush::Ramp || s.brush == tr::Brush::Stamp;
        s.strength = blend ? 0.25f * static_cast<float>(1 + next(4)) : 0.5f;
        s.height = 12; s.end_height = 8; s.seed = i;
        const auto px = static_cast<std::uint32_t>(s.x > 0 ? s.x - 1 : 0), pz = static_cast<std::uint32_t>(s.z > 0 ? s.z - 1 : 0);
        s.stamp = tr::Stamp{px, pz, 3, 3, {11, 12, 13, 12, 14, 12, 13, 12, 11}};
        changed += world.apply(s).changed;
    }
    tr::ValidateReport report;
    std::string error;
    JAGE_CHECK(tr::validate_world(world.project, "world", 1, report, error));
    std::printf("24 seeded strokes, %llu samples changed: %u of %u borders and %u of %u corners equal, %llu shared samples differ\n", static_cast<unsigned long long>(changed),
                report.borders_equal, report.borders_expected, report.corners_equal, report.corners_expected, static_cast<unsigned long long>(report.samples_differing));
    JAGE_CHECK(report.ok() && changed > 0 && report.borders_equal == 4 && report.corners_equal == 1 && report.samples_differing == 0);
}

JAGE_TEST(edit, a_missing_touched_tile_fails_before_any_write_and_bad_sculpt_is_refused) {
    terrain_test::World world("terrain-edit-refused");
    const std::string missing = p::join(world.tile(1, 1), sc::kTerrainFile);
    JAGE_CHECK(p::remove_file(missing));
    const auto before = world.hash();
    tr::Stroke s; s.x = s.z = 8; s.radius = 40;
    tr::StrokeEdit edit;
    std::string error;
    JAGE_CHECK(!tr::prepare_stroke(world.directory, world.terrain, world.grid, s, edit, error));
    JAGE_CHECK(error == "cannot read " + missing && edit.tiles.empty() && world.hash() == before);
    tr::Sculpt sculpt; sculpt.samples = 65; sculpt.set(64, 64, 0.25f);
    auto bytes = tr::sculpt_bytes(sculpt);
    tr::Sculpt decoded;
    JAGE_CHECK(tr::check_sculpt(bytes, 65, decoded, error) && tr::sculpt_bytes(decoded) == bytes);
    bytes.push_back(0);
    JAGE_CHECK(!tr::check_sculpt(bytes, 65, decoded, error));
    bytes = tr::sculpt_bytes(sculpt); bytes[24] = 2;
    JAGE_CHECK(!tr::check_sculpt(bytes, 65, decoded, error));
    bytes = tr::sculpt_bytes(sculpt); bytes[36] = 1;
    JAGE_CHECK(!tr::check_sculpt(bytes, 65, decoded, error));
    s.radius = std::numeric_limits<float>::quiet_NaN();
    JAGE_CHECK(!tr::check_stroke(s, error));
}

JAGE_TEST(edit, polygon_validation_refuses_bad_outlines_and_holes_naming_the_edge) {
    tr::PolygonIssue issue;
    tr::Polygon r;
    JAGE_CHECK(!tr::check_polygon(r, issue) && issue.ring == -1 && issue.edge == -1);
    r.outline = {{0, 0}, {10, 0}};
    JAGE_CHECK(!tr::check_polygon(r, issue) && issue.ring == -1 && issue.edge == -1);
    r.outline.clear();
    for (int i = 0; i < 201; ++i) r.outline.push_back(tr::Point2{static_cast<double>(i), 0.0});
    JAGE_CHECK(!tr::check_polygon(r, issue) && issue.ring == -1 && issue.edge == -1);
    // repeated start point at end gives zero-length closing edge 3
    r.outline = {{0, 0}, {10, 0}, {10, 10}, {0, 0}};
    JAGE_CHECK(!tr::check_polygon(r, issue) && issue.ring == -1 && issue.edge == 3 && issue.message.find("edge 3") != std::string::npos);
    // backtracking adjacent edges 1 and 2
    r.outline = {{0, 0}, {10, 0}, {20, 0}, {15, 0}, {10, 10}};
    JAGE_CHECK(!tr::check_polygon(r, issue) && issue.ring == -1 && issue.edge == 1 && issue.other_edge == 2);
    // collinear zero-area triangle
    r.outline = {{0, 0}, {5, 0}, {10, 0}};
    JAGE_CHECK(!tr::check_polygon(r, issue) && issue.ring == -1 && issue.edge >= 0);
    // symmetric bowtie self-crossing edges 1 and 3 (zero signed area)
    r.outline = {{0, 0}, {10, 0}, {0, 10}, {10, 10}};
    JAGE_CHECK(!tr::check_polygon(r, issue) && issue.ring == -1 && issue.edge == 1 && issue.other_edge == 3 &&
               issue.message.find("edges 1 and 3") != std::string::npos);
    // valid concave 200-point outline with two disjoint holes
    r.outline.clear();
    for (int i = 0; i < 100; ++i) r.outline.push_back(tr::Point2{static_cast<double>(i), 0.0});
    for (int i = 0; i < 100; ++i) r.outline.push_back(tr::Point2{99.0 - static_cast<double>(i), (i % 2 == 0) ? 40.0 : 35.0});
    JAGE_CHECK(r.outline.size() == 200);
    r.holes = {{{10, 5}, {20, 5}, {20, 15}, {10, 15}}, {{40, 5}, {50, 5}, {50, 15}, {40, 15}}};
    JAGE_CHECK(tr::check_polygon(r, issue) && issue.message.empty());
    // hole crossing outline
    r.holes = {{{-5, 5}, {15, 5}, {15, 15}, {-5, 15}}};
    JAGE_CHECK(!tr::check_polygon(r, issue) && issue.ring == 0 && issue.other_ring == -1 && issue.edge >= 0 && issue.other_edge >= 0);
    // hole completely outside outline
    r.holes = {{{200, 200}, {210, 200}, {210, 210}, {200, 210}}};
    JAGE_CHECK(!tr::check_polygon(r, issue) && issue.ring == 0 && issue.message.find("outside outline") != std::string::npos);
    // overlapping holes and nested holes
    r.holes = {{{10, 5}, {25, 5}, {25, 15}, {10, 15}}, {{20, 10}, {30, 10}, {30, 20}, {20, 20}}};
    JAGE_CHECK(!tr::check_polygon(r, issue) && issue.ring == 0 && issue.other_ring == 1 && issue.edge >= 0 && issue.other_edge >= 0);
    r.holes = {{{10, 5}, {30, 5}, {30, 25}, {10, 25}}, {{15, 10}, {25, 10}, {25, 20}, {15, 20}}};
    JAGE_CHECK(!tr::check_polygon(r, issue) && issue.message.find("inside hole") != std::string::npos);
    // negative falloff refused
    r.holes.clear(); r.falloff_in = -1.0f;
    JAGE_CHECK(!tr::check_polygon(r, issue));
    r.falloff_in = 0.0f; r.falloff_out = -0.5f;
    JAGE_CHECK(!tr::check_polygon(r, issue));
    // stroke checks for plane/mode/polygon combinations and stroke_bounds
    std::string error;
    tr::Stroke s;
    s.brush = tr::Brush::Raise; s.mode = tr::FlattenMode::Cut;
    JAGE_CHECK(!tr::check_stroke(s, error));
    s.mode = tr::FlattenMode::Both; s.plane.set = true;
    JAGE_CHECK(!tr::check_stroke(s, error));
    s.plane.set = false; s.polygon.falloff_out = 4.0f;
    JAGE_CHECK(!tr::check_stroke(s, error));
    s.polygon.falloff_out = 0.0f;
    s.polygon.outline = {{10, 10}, {20, 10}, {20, 20}};
    s.brush = tr::Brush::Stamp; JAGE_CHECK(!tr::check_stroke(s, error));
    s.brush = tr::Brush::Paint; JAGE_CHECK(!tr::check_stroke(s, error));
    s.brush = tr::Brush::Hole; JAGE_CHECK(!tr::check_stroke(s, error));
    s.brush = tr::Brush::Raise; s.polygon.falloff_out = 4.0f;
    std::uint32_t x0 = 0, z0 = 0, x1 = 0, z1 = 0;
    JAGE_CHECK(tr::stroke_bounds(s, 2.0f, 64, 64, x0, z0, x1, z1, error) && x0 == 8 && z0 == 8 && x1 == 22 && z1 == 22);
}

JAGE_TEST(edit, concave_polygon_with_hole_across_four_chunk_corner_matches_python_reference) {
    terrain_test::World world("terrain-edit-region-ref", 33);
    const std::uint32_t q = 32;
    for (std::uint32_t cz = 0; cz < 2; ++cz)
        for (std::uint32_t cx = 0; cx < 2; ++cx) {
            const std::string path = p::join(world.tile(cx, cz), sc::kTerrainFile);
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(path, bytes));
            for (std::uint32_t lz = 0; lz < 33; ++lz)
                for (std::uint32_t lx = 0; lx < 33; ++lx) {
                    const float h = 10.0f + 0.25f * static_cast<float>(cx * q + lx) + 0.125f * static_cast<float>(cz * q + lz);
                    const std::size_t at = sizeof(sc::HeightsHead) + (static_cast<std::size_t>(lz) * 33 + lx) * sizeof(float);
                    std::memcpy(bytes.data() + at, &h, sizeof h);
                }
            JAGE_CHECK(p::write_file(path, bytes));
        }
    const auto before = world.hash();
    tr::Stroke s;
    s.brush = tr::Brush::Flatten;
    s.strength = 0.75f;
    s.falloff = tr::Falloff::Smooth;
    s.plane = tr::Plane{true, 32.0, 32.0, 22.0f, 0.1f, -0.05f};
    s.polygon.outline = {{16, 16}, {48, 16}, {48, 48}, {36, 48}, {36, 38}, {28, 38}, {28, 48}, {16, 48}};
    s.polygon.holes = {{{26, 22}, {38, 22}, {38, 30}, {26, 30}}};
    s.polygon.falloff_in = 6.0f;
    s.polygon.falloff_out = 4.0f;
    const tr::StrokeEdit edit = world.apply(s);
    JAGE_CHECK(edit.tiles.size() == 4 && edit.changed == 1055);
    std::vector<std::uint8_t> combined;
    for (std::uint32_t cz = 0; cz < 2; ++cz)
        for (std::uint32_t cx = 0; cx < 2; ++cx) {
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(p::join(world.tile(cx, cz), tr::kSculptFile), bytes));
            combined.insert(combined.end(), bytes.begin(), bytes.end());
            const tr::EditTile tile = world.read(cx, cz);
            for (std::uint32_t lz = 0; lz < 33; ++lz)
                for (std::uint32_t lx = 0; lx < 33; ++lx) {
                    const std::uint32_t gx = cx * q + lx, gz = cz * q + lz;
                    const float base = tile.base[static_cast<std::size_t>(lz) * 33 + lx];
                    const float expected = tr::brush_delta(s, gx, gz, 2.0f, base, 0.0f, 0.0f);
                    const float got = tile.sculpt.at(lx, lz);
                    JAGE_CHECK(std::bit_cast<std::uint32_t>(got) == std::bit_cast<std::uint32_t>(expected == 0 ? 0.0f : expected));
                    if (gx >= 26 && gx <= 38 && gz >= 22 && gz <= 30) JAGE_CHECK(got == 0.0f);
                }
        }
    JAGE_CHECK(jage::core::sha256(combined).hex() == "87c523ac7fcd0e8f6bf0960bf0a34995751f2ed7e5aafd6cf758d621f9a2f989");
    tr::ValidateReport report;
    std::string error;
    JAGE_CHECK(tr::validate_world(world.project, "world", 1, report, error) && report.ok() && report.borders_equal == 4 && report.corners_equal == 1);
    const auto after = world.hash();
    JAGE_CHECK(tr::write_edit(edit, false, error) && world.hash() == before);
    // reversed winding for both outline and hole must be byte-identical
    std::reverse(s.polygon.outline.begin(), s.polygon.outline.end());
    std::reverse(s.polygon.holes[0].begin(), s.polygon.holes[0].end());
    const tr::StrokeEdit rev = world.apply(s);
    JAGE_CHECK(rev.changed == edit.changed && world.hash() == after);
    JAGE_CHECK(tr::write_edit(rev, false, error) && world.hash() == before);
}

JAGE_TEST(edit, flatten_cut_fill_and_plane_preserve_direction_invariants) {
    terrain_test::World world("terrain-edit-cut-fill", 17);
    const std::uint32_t q = 16;
    for (std::uint32_t gz = 0; gz <= 2 * q; ++gz)
        for (std::uint32_t gx = 0; gx <= 2 * q; ++gx)
            world.base(gx, gz, 10.0f + static_cast<float>(gx) * 0.75f - static_cast<float>(gz) * 0.25f);
    // seed an existing sculpt delta so base + delta rounding is exercised
    tr::Stroke pre;
    pre.brush = tr::Brush::Raise; pre.x = 16; pre.z = 16; pre.radius = 40; pre.strength = 0.37f; pre.falloff = tr::Falloff::Constant;
    (void)world.apply(pre);
    const auto read_all = [&] {
        std::vector<float> h((2 * q + 1) * (2 * q + 1));
        for (std::uint32_t cz = 0; cz < 2; ++cz)
            for (std::uint32_t cx = 0; cx < 2; ++cx) {
                const tr::EditTile tile = world.read(cx, cz);
                for (std::uint32_t lz = 0; lz < 17; ++lz)
                    for (std::uint32_t lx = 0; lx < 17; ++lx)
                        h[(cz * q + lz) * (2 * q + 1) + (cx * q + lx)] = tile.heights[lz * 17 + lx];
            }
        return h;
    };
    const std::vector<float> start = read_all();
    tr::Stroke cut;
    cut.brush = tr::Brush::Flatten; cut.height = 18.0f; cut.mode = tr::FlattenMode::Cut; cut.strength = 0.8f;
    cut.polygon.outline = {{6, 6}, {26, 6}, {26, 26}, {6, 26}};
    cut.polygon.falloff_in = 8.0f; cut.polygon.falloff_out = 4.0f;
    const tr::StrokeEdit cut_edit = world.apply(cut);
    JAGE_CHECK(cut_edit.changed > 0);
    const std::vector<float> after_cut = read_all();
    bool lowered = false;
    for (std::size_t i = 0; i < start.size(); ++i) {
        JAGE_CHECK(after_cut[i] <= start[i]);
        if (after_cut[i] < start[i]) lowered = true;
    }
    JAGE_CHECK(lowered);
    std::string error;
    JAGE_CHECK(tr::write_edit(cut_edit, false, error));
    tr::Stroke fill = cut;
    fill.mode = tr::FlattenMode::Fill;
    fill.plane = tr::Plane{true, 16.0, 16.0, 20.0f, 0.05f, -0.02f};
    const tr::StrokeEdit fill_edit = world.apply(fill);
    JAGE_CHECK(fill_edit.changed > 0);
    const std::vector<float> after_fill = read_all();
    bool raised = false;
    for (std::size_t i = 0; i < start.size(); ++i) {
        JAGE_CHECK(after_fill[i] >= start[i]);
        if (after_fill[i] > start[i]) raised = true;
    }
    JAGE_CHECK(raised);
    JAGE_CHECK(tr::write_edit(fill_edit, false, error));
    // full-strength plane flatten matches the plane equation inside the polygon
    tr::Stroke plane_both;
    plane_both.brush = tr::Brush::Flatten; plane_both.strength = 1.0f; plane_both.falloff = tr::Falloff::Constant;
    plane_both.plane = tr::Plane{true, 16.0, 16.0, 24.0f, 0.1f, 0.05f};
    plane_both.polygon.outline = {{10, 10}, {22, 10}, {22, 22}, {10, 22}};
    (void)world.apply(plane_both);
    const tr::EditTile t11 = world.read(1, 1);
    // global (18, 17) -> tile (1, 1) local (2, 1); spacing = 64/16 = 4 m -> dx=8, dz=4 -> 24 + 0.8 + 0.2 = 25.0
    JAGE_CHECK(t11.heights[1 * 17 + 2] == 25.0f);
}

JAGE_TEST(edit, all_polygon_brushes_cross_four_chunk_corner_with_zero_seam_mismatches) {
    terrain_test::World world("terrain-edit-region-brushes", 17);
    const auto before = world.hash();
    tr::Polygon r;
    r.outline = {{8, 8}, {24, 8}, {24, 24}, {18, 24}, {18, 19}, {14, 19}, {14, 24}, {8, 24}};
    r.holes = {{{12, 11}, {20, 11}, {20, 15}, {12, 15}}};
    r.falloff_in = 4.0f; r.falloff_out = 4.0f;
    const std::array<tr::Brush, 6> brushes{tr::Brush::Raise, tr::Brush::Lower, tr::Brush::Smooth, tr::Brush::Flatten, tr::Brush::Ramp, tr::Brush::Noise};
    for (const tr::Brush b : brushes) {
        tr::Stroke s;
        s.brush = b; s.polygon = r; s.falloff = tr::Falloff::Linear;
        s.strength = b == tr::Brush::Raise ? 2.0f : (b == tr::Brush::Lower ? 0.75f : (b == tr::Brush::Noise ? 1.5f : 0.5f));
        s.height = 14.0f; s.end_height = 18.0f; s.x = 8; s.z = 8; s.end_x = 24; s.end_z = 24; s.seed = 42;
        const tr::StrokeEdit e = world.apply(s);
        JAGE_CHECK(e.changed > 0);
        tr::ValidateReport report;
        std::string error;
        JAGE_CHECK(tr::validate_world(world.project, "world", 1, report, error) && report.ok() && report.borders_equal == 4 && report.corners_equal == 1);
    }
    tr::Stroke restore;
    restore.brush = tr::Brush::Restore; restore.polygon = r; restore.falloff = tr::Falloff::Constant;
    (void)world.apply(restore);
    JAGE_CHECK(world.hash() == before);
}

// Noise with a scale: no jump between neighbouring samples, the value of a global sample alone, so a four-chunk corner stays whole.
JAGE_TEST(edit, noise_with_a_scale_is_smooth_bounded_and_whole_over_the_corner) {
    terrain_test::World world("terrain-edit-noise", 33);
    tr::Stroke s;
    s.brush = tr::Brush::Noise; s.falloff = tr::Falloff::Constant;
    s.x = 32; s.z = 32; s.radius = 40; s.strength = 1; s.seed = 7; s.scale = 20; s.octaves = 4;
    std::string error;
    float low = 0, high = 0, step = 0;
    for (std::uint32_t z = 24; z < 40; ++z)
        for (std::uint32_t x = 24; x < 40; ++x) {
            const float v = tr::brush_delta(s, x, z, 2, 10, 0, 0), next = tr::brush_delta(s, x + 1, z, 2, 10, 0, 0);
            low = std::min(low, v); high = std::max(high, v); step = std::max(step, std::fabs(next - v));
        }
    JAGE_CHECK(low >= -1 && high <= 1 && high - low > 0.3f && step < 0.5f);
    const auto before = world.hash();
    const tr::StrokeEdit e = world.apply(s);
    tr::ValidateReport report;
    JAGE_CHECK(e.tiles.size() == 4 && tr::validate_world(world.project, "world", 1, report, error) && report.ok() && report.corners_equal == 1);
    JAGE_CHECK(tr::write_edit(e, false, error) && world.hash() == before);
    s.octaves = 9;
    JAGE_CHECK(!tr::check_stroke(s, error));
}
