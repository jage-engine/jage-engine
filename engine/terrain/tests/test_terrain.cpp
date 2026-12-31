#include <algorithm>
#include <cfloat>
#if !defined(_WIN32)
#include <unistd.h>
#endif
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/sha256.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/terrain/terrain.hpp"
#include "jage/test/test.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace sc = jage::scene;
namespace tr = jage::terrain;
namespace p = jage::platform;

namespace {

sc::WorldTerrain large_world_grid() {
    sc::WorldTerrain t;
    t.set = true;
    t.samples = 513;
    t.quantum = 1000.0 / 65535.0;
    return t;
}

// a world of n x n cells of 64 m with `samples` per tile axis (0: no terrain); one entity and collider per chunk
jage::test::TempDir world(const std::string& tag, std::uint32_t n, std::uint32_t paint, std::uint32_t holes, sc::WorldReport& report, std::uint32_t samples = 9) {
    jage::physics::link_physics_components();
    jage::test::TempDir folder_dir(tag, false);
    const std::string& folder = folder_dir.path();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = n;
    spec.cell = 64;
    spec.entities = sc::Distribution{1, 1, 1, 1, std::uint64_t{n} * n};
    spec.colliders = spec.entities;
    spec.terrain = samples;
    spec.paint = paint;
    spec.holes = holes;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(folder, spec, report, error));
    if (!error.empty()) std::printf("generate: %s\n", error.c_str());
    return folder_dir;
}

std::string heights_file(const sc::Project& project, const std::string& key) { return p::join(scene_dir(project, "world/" + key), std::string(sc::kTerrainFile)); }

// gzip of `plain` around the assets' deflate
std::vector<std::uint8_t> gzip(const std::vector<std::uint8_t>& plain) {
    const std::vector<std::uint8_t> z = jage::assets::zlib_deflate(plain);
    std::vector<std::uint8_t> out = {0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 0xff};
    out.insert(out.end(), z.begin() + 2, z.end() - 4);
    const std::uint32_t tail[2] = {jage::assets::crc32(plain), static_cast<std::uint32_t>(plain.size())};
    out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(tail), reinterpret_cast<const std::uint8_t*>(tail) + 8);
    return out;
}

}  // namespace

JAGE_TEST(grid, equal_heights_give_equal_codes_and_every_code_comes_back) {
    const sc::WorldTerrain t = large_world_grid();
    // the same f32 read from two tiles gives one code; a code's height gives the code back, for all 65536
    std::uint32_t back = 0;
    for (std::uint32_t c = 0; c <= 65535; ++c) {
        const float a = tr::code_height(t, static_cast<std::uint16_t>(c));
        float b;
        std::memcpy(&b, &a, 4);
        if (tr::height_code(t, a) == c && tr::height_code(t, b) == tr::height_code(t, a) && tr::on_grid(t, a)) ++back;
    }
    std::printf("large-world grid: %u of 65536 codes come back through their f32 height\n", back);
    JAGE_CHECK(back == 65536);
    JAGE_CHECK(tr::height_code(t, -5.0f) == 0 && tr::height_code(t, 2000.0f) == 65535 && tr::height_code(t, std::numeric_limits<float>::quiet_NaN()) == 0);
    JAGE_CHECK(!tr::on_grid(t, tr::code_height(t, 100) + 0.004f));
    // code 0 comes back as +0: a -0 height is off the grid, so export counts it and import does not give it back
    JAGE_CHECK(tr::on_grid(t, 0.0f) && !tr::on_grid(t, -0.0f));
}

JAGE_TEST(grid, a_grid_whose_top_code_is_no_finite_f32_below_flt_max_is_refused) {
    sc::WorldTerrain t = large_world_grid();
    std::string error;
    JAGE_CHECK(t.valid(error));
    // finite in double, infinite as the f32 a sample is
    t.quantum = 1e35;
    JAGE_CHECK(!t.valid(error) && error.find("FLT_MAX") != std::string::npos);
    t.quantum = static_cast<double>(FLT_MAX) / 65535.0;
    JAGE_CHECK(!t.valid(error));
}

JAGE_TEST(formats, flt_max_is_refused_in_heights_and_the_quad_files_check_their_contents) {
    sc::HeightsHead head;
    head.samples = 4;
    head.stable = std::uint64_t{1} << 40;
    std::vector<float> h(16, 1.0f);
    sc::HeightsHead out;
    std::string error;
    JAGE_CHECK(sc::check_heights(sc::heights_bytes(head, h), out, error));
    h[5] = FLT_MAX;
    JAGE_CHECK(!sc::check_heights(sc::heights_bytes(head, h), out, error) && error.find("FLT_MAX") != std::string::npos);
    std::printf("FLT_MAX: %s\n", error.c_str());
    std::vector<std::uint8_t> paint(9, 2);
    std::span<const std::uint8_t> indices;
    JAGE_CHECK(sc::check_paint(sc::paint_bytes(3, paint), 3, 3, indices, error) && indices.size() == 9);
    JAGE_CHECK(!sc::check_paint(sc::paint_bytes(3, paint), 3, 2, indices, error) && error.find("layer 2") != std::string::npos);
    std::vector<std::uint8_t> cut(9, 0), back;
    std::uint32_t count = 0;
    JAGE_CHECK(!sc::check_holes(sc::holes_bytes(3, cut), 3, back, count, error));
    cut[4] = cut[8] = 1;
    JAGE_CHECK(sc::check_holes(sc::holes_bytes(3, cut), 3, back, count, error) && count == 2 && back == cut);
    std::vector<std::uint16_t> blend(9, 0), read;
    JAGE_CHECK(!sc::check_blend(sc::blend_bytes(3, blend), 3, 3, read, error) && error.find("no quad") != std::string::npos);
    blend[4] = 2 | (128 << 8);
    JAGE_CHECK(sc::check_blend(sc::blend_bytes(3, blend), 3, 3, read, error) && read == blend);
    JAGE_CHECK(!sc::check_blend(sc::blend_bytes(3, blend), 3, 2, read, error) && error.find("layer 2") != std::string::npos && error.find("delete the file") != std::string::npos);
    JAGE_CHECK(!sc::check_blend(sc::blend_bytes(3, blend), 4, 3, read, error));
    blend[4] = 2;
    JAGE_CHECK(!sc::check_blend(sc::blend_bytes(3, blend), 3, 3, read, error) && error.find("without a share") != std::string::npos);
}

JAGE_TEST(formats, the_terrain_block_saves_and_loads_bit_for_bit) {
    const jage::test::TempDir folder_tmp_2("terrain-block", false);
    const std::string& folder = folder_tmp_2.path();
    sc::Document w;
    w.set_kind(sc::DocumentKind::World);
    w.set_name("world");
    sc::WorldTerrain t = large_world_grid();
    t.layers = {"grass", "rock"};
    w.set_terrain(t);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(w.save(folder, issues, false));
    sc::Document back;
    JAGE_CHECK(back.load(folder, issues) && issues.empty() && back.terrain() == t);
    (void)p::remove_directory(folder);
}

JAGE_TEST(validate, every_border_and_corner_of_a_32_by_32_world_is_compared_and_a_changed_sample_names_both_chunks) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = world("terrain-validate", 32, 0, 0, report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    tr::ValidateReport r;
    JAGE_CHECK(tr::validate_world(project, "world", 0, r, error));
    std::printf("32 x 32: %s\n", tr::summary(r).c_str());
    JAGE_CHECK(r.ok() && r.borders_expected == 1984 && r.borders_compared == 1984 && r.borders_equal == 1984 && r.corners_expected == 961 && r.corners_compared == 961 && r.corners_equal == 961);
    // the generator's heights lie on the world's u16 grid, so a client package codes each one exactly
    JAGE_CHECK(r.off_grid == 0 && r.files.size() == 1024 && !(r.files[0].heights == jage::core::Sha256{}));
    // one shared sample, not a corner: on the east border of 010_007, row 4
    std::vector<std::uint8_t> bytes;
    const std::string file = heights_file(project, "010_007");
    JAGE_CHECK(p::read_file(file, bytes));
    float h;
    std::memcpy(&h, bytes.data() + 64 + (4 * 9 + 8) * 4, 4);
    h = h > 32.0f ? h - 1.0f : h + 1.0f;
    std::memcpy(bytes.data() + 64 + (4 * 9 + 8) * 4, &h, 4);
    JAGE_CHECK(p::write_file(file, bytes));
    JAGE_CHECK(tr::validate_world(project, "world", 0, r, error));
    std::printf("one changed sample: %zu error: %s\n", r.errors.size(), r.errors.empty() ? "" : r.errors[0].c_str());
    JAGE_CHECK(r.errors.size() == 1 && r.errors[0].find("010_007 | 011_007") != std::string::npos && r.samples_differing == 1 && r.borders_compared == 1984);
    // a tile gone: its four borders and four corners are not compared, and that is an error of its own
    JAGE_CHECK(p::remove_file(file));
    JAGE_CHECK(tr::validate_world(project, "world", 0, r, error));
    JAGE_CHECK(!r.ok() && r.borders_compared == 1980 && r.corners_compared == 957);
    bool counted = false;
    for (const std::string& e : r.errors) counted = counted || e.find("compared 1980 of 1984 borders and 957 of 961 corners") != std::string::npos;
    JAGE_CHECK(counted);
    // a report given twice holds the second run's counts alone
    sc::Document d;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(d.load(scene_dir(project, "world"), issues));
    tr::validate_tiles(scene_dir(project, "world"), "world", d.terrain(), d.grid(), 0, r);
    tr::validate_tiles(scene_dir(project, "world"), "world", d.terrain(), d.grid(), 0, r);
    JAGE_CHECK(r.borders_compared == 1980 && r.corners_compared == 957 && r.tiles == 1023);
    (void)p::remove_directory(folder);
}

// the import's workers check gzip tiles: the first CRC-32 of the process on eight threads at once (the thread sanitizer's case)
JAGE_TEST(tiles, the_first_crc32_of_the_process_on_eight_threads_at_once_gives_one_value) {
    const std::vector<std::uint8_t> nine = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    std::uint32_t got[8] = {};
    std::vector<std::thread> threads;
    for (std::uint32_t& g : got) threads.emplace_back([&nine, &g] { g = jage::assets::crc32(nine); });
    for (std::thread& t : threads) t.join();
    for (const std::uint32_t g : got) JAGE_CHECK(g == 0xCBF43926u);
}

JAGE_TEST(tiles, a_gzip_raw_tile_with_paint_and_holes_imports_and_exports_byte_for_byte) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = world("terrain-tiles", 2, 0, 0, report, 0);
    const std::string& folder = folder_dir.path();
    const jage::test::TempDir in_dir("terrain-tiles-in", false), out_dir("terrain-tiles-out", false);
    const std::string& in = in_dir.path();
    const std::string& out = out_dir.path();
    JAGE_CHECK(p::create_directories(in));
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    // four large-world tiles of 9 x 9: shared borders, 8 x 8 paint, one with 24 cut quads
    std::vector<std::vector<std::uint8_t>> plain(4);
    for (std::uint32_t k = 0; k < 4; ++k) {
        const std::uint32_t cx = k % 2, cz = k / 2;
        std::vector<std::uint8_t>& b = plain[k];
        for (std::uint32_t z = 0; z < 9; ++z)
            for (std::uint32_t x = 0; x < 9; ++x) {
                const std::uint32_t gx = cx * 8 + x, gz = cz * 8 + z;
                const auto code = static_cast<std::uint16_t>((gx * 7919u + gz * 104729u) % 65536u);
                b.push_back(static_cast<std::uint8_t>(code & 0xFF));
                b.push_back(static_cast<std::uint8_t>(code >> 8));
            }
        for (std::uint32_t i = 0; i < 64; ++i) b.push_back(static_cast<std::uint8_t>((i + k) % 5));
        if (k == 3) for (std::uint32_t i = 0; i < 64; ++i) b.push_back(i >= 20 && i < 44 ? 1 : 0);
        JAGE_CHECK(p::write_file(p::join(in, sc::WorldGrid{}.key_of(cx, cz) + ".bytes"), gzip(b)));
    }
    tr::ImportOptions o;
    o.ext = ".bytes";
    o.quantum = 1000.0 / 65535.0;
    o.layers = 5;
    tr::TileReport r;
    // 226 bytes are 9 x 9 heights with paint or 8 x 8 with paint and holes: the samples decide
    JAGE_CHECK(!tr::import_tiles(project, "world", in, o, r, error) && error.find("--samples") != std::string::npos);
    o.samples = 9;
    error.clear();
    JAGE_CHECK(tr::import_tiles(project, "world", in, o, r, error));
    if (!error.empty()) std::printf("import: %s\n", error.c_str());
    JAGE_CHECK(r.tiles == 4 && r.paint == 4 && r.holes == 1 && r.hole_quads == 24);
    tr::ValidateReport v;
    JAGE_CHECK(tr::validate_world(project, "world", 0, v, error) && v.ok() && v.off_grid == 0 && v.borders_compared == 4 && v.corners_compared == 1);
    JAGE_CHECK(tr::export_tiles(project, "world", out, tr::TileFormat::Raw, 0, r, error) && r.tiles == 4 && r.off_grid == 0);
    for (std::uint32_t k = 0; k < 4; ++k) {
        std::vector<std::uint8_t> back;
        JAGE_CHECK(p::read_file(p::join(out, sc::WorldGrid{}.key_of(k % 2, k / 2) + ".r16"), back));
        JAGE_CHECK(jage::core::sha256(back) == jage::core::sha256(plain[k]));
    }
    // a world block that already names another grid refuses a different one
    o.quantum = 1.0 / 1024.0;
    JAGE_CHECK(!tr::import_tiles(project, "world", in, o, r, error) && error.find("u16 grid") != std::string::npos);
    for (const std::string& f : {folder, in, out}) (void)p::remove_directory(f);
}

JAGE_TEST(tiles, png16_tiles_round_trip_through_a_second_world) {
    sc::WorldReport ra, rb;
    const jage::test::TempDir a_dir = world("terrain-png-a", 3, 4, 2, ra), b_dir = world("terrain-png-b", 3, 0, 0, rb), out_dir("terrain-png-out", false);
    const std::string& a = a_dir.path();
    const std::string& b = b_dir.path();
    const std::string& out = out_dir.path();
    sc::Project pa, pb;
    std::string error;
    JAGE_CHECK(pa.open(a, error) && pb.open(b, error));
    // a soft border in one tile: its second layers travel as a picture of their own
    const std::string soft_key = sc::WorldGrid{}.key_of(1, 1);
    const std::uint32_t quads = [&] { sc::Document d; std::vector<sc::Issue> i; (void)d.load(scene_dir(pa, "world"), i); return d.terrain().samples - 1; }();
    std::vector<std::uint16_t> second(static_cast<std::size_t>(quads) * quads, 0);
    second[quads + 2] = 3u | (77u << 8);
    second.back() = 1u | (255u << 8);
    JAGE_CHECK(p::write_file(p::join(scene_dir(pa, "world/" + soft_key), std::string(sc::kBlendFile)), sc::blend_bytes(quads, second)));
    tr::TileReport r;
    JAGE_CHECK(tr::export_tiles(pa, "world", out, tr::TileFormat::Png16, 0, r, error) && r.tiles == 9 && r.paint == 9 && r.holes == 2 && r.hole_quads == 48);
    for (std::uint32_t k = 0; k < 9; ++k) { const std::string key = sc::WorldGrid{}.key_of(k % 3, k / 3); JAGE_CHECK(p::exists(p::join(out, key + ".blend.png")) == (key == soft_key)); }
    tr::ImportOptions o;
    o.format = tr::TileFormat::Png16;
    o.layers = 4;
    JAGE_CHECK(tr::import_tiles(pb, "world", out, o, r, error) && r.tiles == 9 && r.hole_quads == 48);
    const sc::WorldTerrain grid = [&] { sc::Document d; std::vector<sc::Issue> i; (void)d.load(scene_dir(pa, "world"), i); return d.terrain(); }();
    for (std::uint32_t k = 0; k < 9; ++k) {
        const std::string key = sc::WorldGrid{}.key_of(k % 3, k / 3);
        std::vector<std::uint8_t> x, y;
        JAGE_CHECK(p::read_file(heights_file(pa, key), x) && p::read_file(heights_file(pb, key), y) && x.size() == y.size());
        bool codes = true;
        for (std::size_t i = 64; i + 4 <= x.size() && x.size() == y.size(); i += 4) {
            float hx, hy;
            std::memcpy(&hx, x.data() + i, 4);
            std::memcpy(&hy, y.data() + i, 4);
            codes = codes && hy == tr::code_height(grid, tr::height_code(grid, hx));
        }
        JAGE_CHECK(codes);
        for (const std::string_view name : {sc::kPaintFile, sc::kHolesFile, sc::kBlendFile}) {
            std::vector<std::uint8_t> m, n;
            const bool hm = p::read_file(p::join(scene_dir(pa, "world/" + key), std::string(name)), m), hn = p::read_file(p::join(scene_dir(pb, "world/" + key), std::string(name)), n);
            JAGE_CHECK(hm == hn && m == n);
        }
    }
    for (const std::string& f : {a, b, out}) (void)p::remove_directory(f);
}

JAGE_TEST(tiles, an_import_into_cells_without_a_chunk_folder_writes_their_chunk_json) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = world("terrain-bare", 2, 0, 0, report), out_dir("terrain-bare-out", false);
    const std::string& folder = folder_dir.path();
    const std::string& out = out_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    tr::TileReport r;
    JAGE_CHECK(tr::export_tiles(project, "world", out, tr::TileFormat::Raw, 0, r, error) && r.tiles == 4);
    JAGE_CHECK(p::remove_directory(p::join(scene_dir(project, "world"), "chunks")));
    tr::ImportOptions o;
    JAGE_CHECK(tr::import_tiles(project, "world", out, o, r, error) && r.tiles == 4);
    for (std::uint32_t k = 0; k < 4; ++k) {
        sc::Document chunk;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(chunk.load(scene_dir(project, "world/" + sc::WorldGrid{}.key_of(k % 2, k / 2)), issues) && issues.empty() && chunk.kind() == sc::DocumentKind::Chunk);
    }
    for (const std::string& f : {folder, out}) (void)p::remove_directory(f);
}

// A chunk folder linked out gets no import write, and an export reads no tile file linked out.
JAGE_TEST(tiles, an_import_through_a_chunk_folder_link_out_writes_nothing_outside_and_an_export_reads_no_tile_link_out) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = world("terrain-link-out", 2, 0, 0, report), out_dir("terrain-link-out-tiles", false), away_dir("terrain-link-out-away", false);
    const std::string& folder = folder_dir.path();
    const std::string& out = out_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    tr::TileReport r;
    JAGE_CHECK(tr::export_tiles(project, "world", out, tr::TileFormat::Raw, 0, r, error) && r.tiles == 4);
    const std::string key = sc::WorldGrid{}.key_of(0, 0);
    const std::string chunk = p::join(p::join(scene_dir(project, "world"), "chunks"), key);
    const std::string away = p::join(away_dir.path(), "chunk");
    JAGE_CHECK(p::create_directories(away) && p::remove_directory(chunk) && p::create_directory_link(away, chunk));
    tr::ImportOptions o;
    JAGE_CHECK(!tr::import_tiles(project, "world", out, o, r, error) && error.find("outside its root") != std::string::npos);
    std::vector<p::FileInfo> listed;
    JAGE_CHECK(p::list_directory(away, listed) && listed.empty());
    // a tile file of another chunk that links to a file outside
    JAGE_CHECK(p::remove_link(chunk) && p::create_directories(chunk));
    const std::string other = p::join(p::join(p::join(scene_dir(project, "world"), "chunks"), sc::WorldGrid{}.key_of(1, 0)), std::string(sc::kTerrainFile));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(other, bytes) && p::write_file(p::join(away_dir.path(), "tile.heights"), bytes) && p::remove_file(other));
#if !defined(_WIN32)
    JAGE_CHECK(::symlink(p::join(away_dir.path(), "tile.heights").c_str(), other.c_str()) == 0);
    JAGE_CHECK(!tr::export_tiles(project, "world", out, tr::TileFormat::Raw, 0, r, error) && error.find("outside its root") != std::string::npos);
#endif
    for (const std::string& f : {folder, out}) (void)p::remove_directory(f);
}

// A tile file that links out of the project, with the very bytes it had: the validation and the seam check refuse it at the read.
#if !defined(_WIN32)
JAGE_TEST(validate, a_tile_file_linked_out_fails_the_validation_and_the_seam_check) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = world("terrain-validate-link-out", 2, 0, 0, report), away_dir("terrain-validate-link-out-away", false);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    tr::ValidateReport v;
    tr::SeamReport seams;
    JAGE_CHECK(tr::validate_world(project, "world", 0, v, error) && v.ok() && tr::check_seams(project, "world", 0, seams, error) && seams.ok());
    const std::string file = p::join(p::join(p::join(scene_dir(project, "world"), "chunks"), sc::WorldGrid{}.key_of(1, 0)), std::string(sc::kTerrainFile));
    const std::string away = p::join(away_dir.path(), "tile.heights");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::create_directories(away_dir.path()) && p::read_file(file, bytes) && p::write_file(away, bytes) && p::remove_file(file));
    JAGE_CHECK(::symlink(away.c_str(), file.c_str()) == 0);
    const auto names = [](const std::vector<std::string>& errors) { return std::any_of(errors.begin(), errors.end(), [](const std::string& e) { return e.find("outside its root") != std::string::npos; }); };
    JAGE_CHECK(tr::validate_world(project, "world", 0, v, error) && !v.ok() && names(v.errors));
    JAGE_CHECK(tr::check_seams(project, "world", 0, seams, error) && !seams.ok() && names(seams.errors));
    (void)p::remove_directory(folder);
}
#endif

JAGE_TEST(tiles, a_malformed_terrain_block_refuses_import_and_export_and_stays_on_disk) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = world("terrain-malformed", 2, 0, 0, report), out_dir("terrain-malformed-out", false);
    const std::string& folder = folder_dir.path();
    const std::string& out = out_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    tr::TileReport r;
    JAGE_CHECK(tr::export_tiles(project, "world", out, tr::TileFormat::Raw, 0, r, error) && r.tiles == 4);
    const std::string scene = p::join(scene_dir(project, "world"), "scene.json");
    std::string text;
    JAGE_CHECK(p::read_text(scene, text) && text.find("\"quantum\"") != std::string::npos);
    text.replace(text.find("\"quantum\""), 9, "\"quantun\"");
    JAGE_CHECK(p::write_text(scene, text));
    tr::ImportOptions o;
    o.quantum = 1.0 / 1024.0;
    JAGE_CHECK(!tr::import_tiles(project, "world", out, o, r, error) && error.find("malformed terrain block") != std::string::npos);
    JAGE_CHECK(!tr::export_tiles(project, "world", out, tr::TileFormat::Raw, 0, r, error) && error.find("malformed terrain block") != std::string::npos);
    std::string after;
    JAGE_CHECK(p::read_text(scene, after) && after == text);
    for (const std::string& f : {folder, out}) (void)p::remove_directory(f);
}

// Bug: one component of the game's own code, or one field of a newer engine, on an always-loaded object refused the import
JAGE_TEST(tiles, components_and_fields_no_loaded_code_knows_are_one_line_each_and_an_import_keeps_their_bytes) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = world("terrain-unknown", 2, 0, 0, report), out_dir("terrain-unknown-out", false);
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder_dir.path(), error));
    tr::TileReport r;
    JAGE_CHECK(tr::export_tiles(project, "world", out_dir.path(), tr::TileFormat::Raw, 0, r, error) && r.tiles == 4);
    const std::string dir = scene_dir(project, "world"), objects = p::join(dir, "objects");
    std::vector<sc::Issue> issues;
    {
        sc::Document doc;
        JAGE_CHECK(doc.load(dir, issues));
        // Bug: the import wrote the rotation and the scale these objects lack into their files
        const jage::core::json::Value zero(0.0);
        jage::core::json::Object at_origin{{"position", jage::core::json::Array{zero, zero, zero}}};
        at_origin.emplace_back("sway", jage::core::json::Value(0.5));
        for (int i = 0; i < 3; ++i) {
            sc::Entity& e = doc.create("Camera " + std::to_string(i), {});
            e.components["Transform"] = jage::core::json::Value(at_origin);
            e.components["Nobodys.View"] = jage::core::json::Value(jage::core::json::Object{{"number", jage::core::json::Value(0.1 + i)}});
        }
        JAGE_CHECK(doc.save(dir, issues, false));
    }
    const auto files = [&] {
        std::map<std::string, std::string> out;
        std::vector<p::FileInfo> list;
        JAGE_CHECK(p::list_directory(objects, list));
        for (const p::FileInfo& f : list) JAGE_CHECK(p::read_text(p::join(objects, f.name), out[f.name]));
        return out;
    };
    const std::map<std::string, std::string> before = files();
    std::vector<std::string> lines;
    void* user = nullptr;
    const jage::core::DiagnosticSink sink = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) {
        if (d.message.find("unknown component") != std::string_view::npos || d.message.find("unknown field") != std::string_view::npos) static_cast<std::vector<std::string>*>(to)->emplace_back(d.message);
    }, &lines);
    tr::ImportOptions o;
    o.layers = 2;
    const bool imported = tr::import_tiles(project, "world", out_dir.path(), o, r, error);
    jage::core::set_diagnostic_sink(sink, user);
    jage::test::install_sink();
    if (!imported) std::printf("    %s\n", error.c_str());
    for (const std::string& l : lines) std::printf("    %s\n", l.c_str());
    JAGE_CHECK(imported && r.tiles == 4 && lines.size() == 2 && lines[0].find("component Transform field sway") != std::string::npos && lines[0].ends_with("on this and 2 more objects") && lines[1].find("Nobodys.View on 3 objects") != std::string::npos);
    sc::Document after;
    JAGE_CHECK(after.load(dir, issues) && after.terrain().layers.size() == 2 && !before.empty() && files() == before);
}

JAGE_TEST(tiles, an_export_refuses_a_paint_index_past_the_layer_table) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = world("terrain-paint-range", 2, 4, 0, report), out_dir("terrain-paint-range-out", false);
    const std::string& folder = folder_dir.path();
    const std::string& out = out_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    std::vector<std::uint8_t> paint(64, 1);
    paint[10] = 9;
    JAGE_CHECK(p::write_file(p::join(scene_dir(project, "world/" + sc::WorldGrid{}.key_of(1, 0)), std::string(sc::kPaintFile)), sc::paint_bytes(8, paint)));
    tr::TileReport r;
    JAGE_CHECK(!tr::export_tiles(project, "world", out, tr::TileFormat::Raw, 0, r, error) && error.find("paints layer 9") != std::string::npos);
    for (const std::string& f : {folder, out}) (void)p::remove_directory(f);
}

JAGE_TEST(generate, paint_and_holes_follow_the_spec_and_the_world_names_its_terrain) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = world("terrain-generate", 4, 6, 3, report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    tr::ValidateReport r;
    JAGE_CHECK(tr::validate_world(project, "world", 0, r, error) && r.ok());
    std::printf("generated: %s\n", tr::summary(r).c_str());
    JAGE_CHECK(report.holes.size() == 3 && r.holes == 3 && r.hole_quads == 72 && r.paint == 16);
    sc::Document d;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(d.load(scene_dir(project, "world"), issues) && d.terrain().set && d.terrain().samples == 9 && d.terrain().layers.size() == 6 && d.terrain().quantum == 1.0 / 1024.0);
    sc::WorldSpec bad;
    bad.holes = 1;
    const jage::test::TempDir bad_dir("terrain-generate-bad", false);
    JAGE_CHECK(!sc::generate_synthetic_world(bad_dir.path(), bad, report, error) && error.find("need a terrain") != std::string::npos);
    (void)p::remove_directory(folder);
}

// The apron (manual 42, "Apron"): the samples beyond each edge are the neighbours' own, the world edge clamps, and the validator's digest
// is the one the bake's copy gives.
JAGE_TEST(apron, a_tiles_apron_holds_its_neighbours_samples_and_clamps_at_the_world_edge) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = world("terrain-apron", 3, 0, 0, report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    tr::ValidateReport r;
    JAGE_CHECK(tr::validate_world(project, "world", 0, r, error) && r.ok() && r.aprons.size() == 9);
    sc::WorldGrid g;
    g.count_x = g.count_z = 3;
    std::vector<float> tiles[9];
    for (std::uint32_t k = 0; k < 9; ++k) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(heights_file(project, g.key_of(k % 3, k / 3)), bytes));
        tiles[k].resize(81);
        std::memcpy(tiles[k].data(), bytes.data() + 64, 81 * 4);
    }
    // the world's sample at world sample coordinates, 8 quads per tile
    const auto world_at = [&](std::int64_t wx, std::int64_t wz) {
        wx = std::clamp<std::int64_t>(wx, 0, 24);
        wz = std::clamp<std::int64_t>(wz, 0, 24);
        const std::int64_t tx = std::min<std::int64_t>(wx / 8, 2), tz = std::min<std::int64_t>(wz / 8, 2);
        return tiles[tz * 3 + tx][static_cast<std::size_t>((wz - tz * 8) * 9 + (wx - tx * 8))];
    };
    const std::string chunks = p::join(scene_dir(project, "world"), "chunks");
    for (const std::uint32_t k : {4u, 0u, 8u}) {
        const std::uint32_t x = k % 3, z = k / 3;
        std::vector<float> field;
        jage::core::Sha256 digest;
        JAGE_CHECK(tr::apron_heights(chunks, g, x, z, tiles[k], 9, field, digest, error) && field.size() == 13 * 13);
        std::uint32_t differ = 0;
        for (std::int64_t j = 0; j < 13; ++j)
            for (std::int64_t i = 0; i < 13; ++i)
                if (field[static_cast<std::size_t>(j * 13 + i)] != world_at(x * 8 + i - 2, z * 8 + j - 2)) ++differ;
        JAGE_CHECK(differ == 0 && digest == r.aprons[k]);
    }
    // built as physics builds them, the shared samples decode alike in every tile
    tr::SeamReport seams;
    JAGE_CHECK(tr::check_seams(project, "world", 0, seams, error) && seams.ok() && seams.tiles == 9 && seams.borders_compared == 12 && seams.corners_compared == 4);
    (void)p::remove_directory(folder);
}

// Holes (manual 42, "Apron"): the validator's digest covers a shape's own and its neighbours' no-collision samples, and the seam
// check builds every tile with its holes: the borders still decode bit-equal.
JAGE_TEST(apron, the_no_collision_samples_of_a_hole_are_in_the_apron_digest_and_the_borders_decode_alike) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = world("terrain-apron-holes", 3, 0, 9, report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    // the middle tile without own holes: its digest covers its x neighbours' holes alone
    JAGE_CHECK(p::remove_file(p::join(scene_dir(project, "world/001_001"), std::string(sc::kHolesFile))));
    tr::ValidateReport r;
    JAGE_CHECK(tr::validate_world(project, "world", 0, r, error) && r.ok() && r.holes == 8 && r.aprons.size() == 9);
    sc::WorldGrid g;
    g.count_x = g.count_z = 3;
    const std::string chunks = p::join(scene_dir(project, "world"), "chunks");
    std::uint32_t covered = 0;
    for (std::uint32_t k = 0; k < 9; ++k) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(heights_file(project, g.key_of(k % 3, k / 3)), bytes));
        std::vector<float> own(81), field;
        std::memcpy(own.data(), bytes.data() + 64, 81 * 4);
        jage::core::Sha256 heights_only;
        std::vector<std::uint8_t> ring;
        JAGE_CHECK(tr::apron_heights(chunks, g, k % 3, k / 3, own, 9, field, heights_only, error) && tr::apron_holes(chunks, g, k % 3, k / 3, 9, ring, error) && !ring.empty());
        covered += heights_only == r.aprons[k] ? 0u : 1u;
    }
    tr::SeamReport seams;
    JAGE_CHECK(tr::check_seams(project, "world", 0, seams, error));
    std::printf("holes in 8 of 9 tiles: %u apron digests cover no-collision samples; seams: %u of 12 borders and %u of 4 corners bit-equal\n", covered, seams.borders_equal, seams.corners_equal);
    JAGE_CHECK(covered == 9 && seams.ok() && seams.borders_equal == 12 && seams.corners_equal == 4);
    (void)p::remove_directory(folder);
}

// a grid chunk without a tile beside three that have one: a sample some tile holds is that tile's in every apron, and what nobody holds
// is filled by the world position alone, so the two borders of the present tiles decode bit-equal
JAGE_TEST(apron, beside_a_missing_tile_every_apron_copies_what_a_tile_holds_and_the_borders_decode_alike) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = world("terrain-apron-missing", 2, 0, 0, report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    sc::WorldGrid g;
    g.count_x = g.count_z = 2;
    JAGE_CHECK(p::remove_file(heights_file(project, g.key_of(1, 1))));
    std::vector<float> tiles[3];
    for (std::uint32_t k = 0; k < 3; ++k) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(heights_file(project, g.key_of(k % 2, k / 2)), bytes));
        tiles[k].resize(81);
        std::memcpy(tiles[k].data(), bytes.data() + 64, 81 * 4);
    }
    const std::string chunks = p::join(scene_dir(project, "world"), "chunks");
    std::uint32_t differ = 0;
    for (std::uint32_t k = 0; k < 3; ++k) {
        const std::uint32_t x = k % 2, z = k / 2;
        std::vector<float> field;
        jage::core::Sha256 digest;
        JAGE_CHECK(tr::apron_heights(chunks, g, x, z, tiles[k], 9, field, digest, error) && field.size() == 13 * 13);
        for (std::int64_t j = 0; j < 13; ++j)
            for (std::int64_t i = 0; i < 13; ++i) {
                const std::int64_t wx = x * 8 + i - 2, wz = z * 8 + j - 2;
                for (std::uint32_t o = 0; o < 3; ++o) {
                    const std::int64_t lx = wx - (o % 2) * 8, lz = wz - (o / 2) * 8;
                    if (lx < 0 || lz < 0 || lx > 8 || lz > 8) continue;
                    if (field[static_cast<std::size_t>(j * 13 + i)] != tiles[o][static_cast<std::size_t>(lz * 9 + lx)]) ++differ;
                }
            }
    }
    tr::SeamReport seams;
    JAGE_CHECK(tr::check_seams(project, "world", 0, seams, error));
    std::printf("missing tile: %u apron samples differ from the tile that holds them; %s\n", differ, seams.errors.empty() ? "" : seams.errors.front().c_str());
    JAGE_CHECK(differ == 0 && seams.tiles == 3 && seams.borders_compared == 2 && seams.borders_equal == 2 && seams.samples_differing == 0 && !seams.ok());
    bool named = false;
    for (const std::string& e : seams.errors) named = named || e.find(g.key_of(1, 1) + ": no terrain.heights") != std::string::npos;
    JAGE_CHECK(named);
    (void)p::remove_directory(folder);
}
