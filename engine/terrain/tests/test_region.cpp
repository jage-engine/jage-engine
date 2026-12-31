#include "edit_fixture.hpp"
#include "jage/terrain/region.hpp"

namespace tr = jage::terrain;
namespace p = jage::platform;

JAGE_TEST(region, both_formats_round_trip_nine_chunks_and_undo_restores_every_file_sha256) {
    terrain_test::World world("terrain-region-roundtrip", 9, 3);
    world.base(4, 3, 22.125f);
    world.base(8, 8, 20.25f);
    tr::Stroke stroke;
    stroke.x = stroke.z = 8; stroke.radius = 16; stroke.strength = 0.1f;
    (void)world.apply(stroke);
    const auto before = world.hash();
    std::string error;
    const tr::Region region{0, 0, 25, 25};
    for (const auto format : {tr::TileFormat::Raw, tr::TileFormat::Png16}) {
        const std::string path = p::join(world.folder, format == tr::TileFormat::Raw ? "region.r16" : "region.png");
        std::uint64_t off_grid = 0;
        JAGE_CHECK(tr::export_region(world.directory, world.terrain, world.grid, region, path, format, off_grid, error));
        JAGE_CHECK(off_grid > 0);
        tr::Heightmap map;
        JAGE_CHECK(tr::read_heightmap(path, format, map, error));
        JAGE_CHECK(map.region.width == 25 && map.region.depth == 25 && map.codes.size() == 625);
        JAGE_CHECK(map.base == 0 && map.quantum == 0.125 && map.codes[3 * 25 + 4] == 177 && map.codes[8 * 25 + 8] == 163);
        tr::StrokeEdit edit;
        JAGE_CHECK(tr::prepare_import(world.directory, world.terrain, world.grid, region, map, edit, error));
        JAGE_CHECK(edit.changed == 0 && edit.tiles.empty());
        JAGE_CHECK(tr::write_edit(edit, true, error) && world.hash() == before);
        map.codes[8 * 25 + 8] = 240;
        map.codes[24 * 25 + 24] = 320;
        JAGE_CHECK(tr::write_heightmap(path, format, map, error));
        JAGE_CHECK(tr::read_heightmap(path, format, map, error));
        JAGE_CHECK(tr::prepare_import(world.directory, world.terrain, world.grid, region, map, edit, error));
        JAGE_CHECK(edit.changed == 2 && edit.tiles.size() == 5);
        JAGE_CHECK(tr::write_edit(edit, true, error));
        const auto after = world.hash();
        JAGE_CHECK(after != before && world.read(1, 1).heights[0] == 30 && world.read(2, 2).heights[80] == 40);
        tr::ValidateReport report;
        JAGE_CHECK(tr::validate_world(world.project, "world", 1, report, error));
        JAGE_CHECK(report.ok() && report.borders_equal == 12 && report.corners_equal == 4 && report.samples_differing == 0);
        JAGE_CHECK(tr::write_edit(edit, false, error) && world.hash() == before);
        JAGE_CHECK(tr::write_edit(edit, true, error) && world.hash() == after);
        JAGE_CHECK(tr::write_edit(edit, false, error) && world.hash() == before);
    }
    tr::Heightmap source{{0, 0, 2, 3}, 10, 1, {1, 2, 3, 4, 5, 6}};
    tr::StampTransform transform;
    transform.x = 7; transform.z = 8; transform.rotation = 90; transform.scale = 2;
    tr::Stamp patch;
    JAGE_CHECK(tr::heightmap_stamp(source, transform, patch, error));
    JAGE_CHECK(patch.x == 7 && patch.z == 8 && patch.width == 5 && patch.depth == 3);
    JAGE_CHECK(patch.heights == std::vector<float>({15, 14, 13, 12, 11, 15.5f, 14.5f, 13.5f, 12.5f, 11.5f, 16, 15, 14, 13, 12}));
    transform.blend = tr::StampBlend::Add;
    JAGE_CHECK(tr::heightmap_stamp(source, transform, patch, error) && patch.heights.front() == 5);
    JAGE_CHECK(tr::stamp_delta(10, 2, 14, tr::StampBlend::Replace, 0.5f) == 3);
    JAGE_CHECK(tr::stamp_delta(10, 2, 14, tr::StampBlend::Add, 0.5f) == 9);
    JAGE_CHECK(tr::stamp_delta(10, 2, 8, tr::StampBlend::Min, 0.5f) == 0);
    JAGE_CHECK(tr::stamp_delta(10, 2, 8, tr::StampBlend::Max, 0.5f) == 2);
}

JAGE_TEST(region, wrong_size_and_out_of_range_imports_fail_without_writes_or_an_edit) {
    terrain_test::World world("terrain-region-refused");
    const auto before = world.hash();
    std::string error;
    tr::Heightmap map{{7, 7, 3, 2}, 0, 0.125, {80, 80, 80, 80, 80, 80}};
    tr::StrokeEdit edit;
    for (const auto format : {tr::TileFormat::Raw, tr::TileFormat::Png16}) {
        const std::string path = p::join(world.folder, format == tr::TileFormat::Raw ? "bad.r16" : "bad.png");
        JAGE_CHECK(tr::write_heightmap(path, format, map, error));
        tr::Heightmap loaded;
        JAGE_CHECK(tr::read_heightmap(path, format, loaded, error));
        JAGE_CHECK(!tr::prepare_import(world.directory, world.terrain, world.grid, {7, 7, 3, 3}, loaded, edit, error));
        JAGE_CHECK(error == "heightmap origin or size differs from the requested region" && edit.tiles.empty() && world.hash() == before);
        JAGE_CHECK(p::write_text(path + ".json", R"({"version":1,"x":7,"z":7,"width":4,"depth":2,"base":0,"quantum":0.125})"));
        JAGE_CHECK(!tr::read_heightmap(path, format, loaded, error));
        JAGE_CHECK(error.find("size") != std::string::npos && loaded.codes.empty() && world.hash() == before);
    }
    map.codes.back() = 65535; map.quantum = 1;
    JAGE_CHECK(!tr::prepare_import(world.directory, world.terrain, world.grid, map.region, map, edit, error));
    JAGE_CHECK(error.find("outside the world range") != std::string::npos && edit.tiles.empty() && world.hash() == before);
}
