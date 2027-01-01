#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>

#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/vegetation/stage.hpp"
#include "jage/vegetation/vegetation.hpp"
#include "jage/test/test.hpp"
#if JAGE_VEGETATION_GPU_TESTS
#include "gpu_stage.hpp"
#include "jage/test/rhi.hpp"
#endif

namespace vg = jage::vegetation;

#if !JAGE_VEGETATION_GPU_TESTS
namespace {

std::vector<std::uint32_t> pattern(std::uint32_t quads) {
    std::vector<std::uint32_t> cells(static_cast<std::size_t>(quads) * quads);
    for (std::size_t i = 0; i < cells.size(); ++i) cells[i] = vg::cell_word(vg::Cell{static_cast<std::uint8_t>(i % 4), static_cast<std::uint8_t>(i % 256), static_cast<std::uint8_t>(i % 7 * 36), static_cast<std::uint8_t>(i / quads % 2)});
    return cells;
}

}  // namespace

JAGE_TEST(cells, a_bad_file_is_refused_by_name) {
    const std::vector<std::uint32_t> cells = pattern(48);
    const std::vector<std::uint8_t> bytes = vg::cells_bytes(48, cells);
    std::vector<std::uint32_t> back;
    std::string error;
    JAGE_CHECK(vg::check_cells(bytes, 48, 3, back, error) && back == cells);
    JAGE_CHECK(std::memcmp(bytes.data(), "JAGEVEGC", 8) == 0 && bytes.size() < cells.size() * 4);
    // the same cells give the same bytes
    JAGE_CHECK(vg::cells_bytes(48, cells) == bytes);
    std::vector<std::uint8_t> bad = bytes;
    bad[3] = 'X';
    JAGE_CHECK(!vg::check_cells(bad, 48, 3, back, error) && error.find("magic JAGEVEGC") != std::string::npos);
    bad = bytes;
    bad[8] = 2;
    JAGE_CHECK(!vg::check_cells(bad, 48, 3, back, error) && error.find("cells version 2") != std::string::npos);
    JAGE_CHECK(!vg::check_cells(bytes, 64, 3, back, error) && error.find("48 quads per axis, the tile has 64") != std::string::npos);
    // a head naming a size the stream does not inflate to
    bad = bytes;
    const std::uint32_t wrong = 47;
    std::memcpy(bad.data() + 12, &wrong, 4);
    JAGE_CHECK(!vg::check_cells(bad, 0, 3, back, error) && error.find("8836 bytes expected for 47 quads per axis") != std::string::npos);
    std::printf("    size: %s\n", error.c_str());
    // a type past the table's covers and a bit past bit 0 name their cell
    JAGE_CHECK(!vg::check_cells(bytes, 48, 2, back, error) && error.find("cell 3 (x 3, z 0) names cover 3, the table has 2") != std::string::npos);
    std::vector<std::uint32_t> bits = cells;
    bits[48 * 5 + 7] |= 1u << 30;
    JAGE_CHECK(!vg::check_cells(vg::cells_bytes(48, bits), 48, 3, back, error) && error.find("cell 247 (x 7, z 5) sets bit 6") != std::string::npos);
    std::printf("    bit: %s\n", error.c_str());
    bad.assign(bytes.begin(), bytes.begin() + 12);
    JAGE_CHECK(!vg::check_cells(bad, 48, 3, back, error) && error.find("20-byte head") != std::string::npos);
}

JAGE_TEST(cells, plant_survey_trees_filters_and_writes_valid_cells) {
    jage::test::TempDir tmp("veg-survey-trees");
    jage::scene::Project proj;
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(tmp.path(), "veg_survey", error) && proj.open(tmp.path(), error));
    jage::scene::Document w;
    w.set_name("world");
    w.set_kind(jage::scene::DocumentKind::World);
    jage::scene::WorldGrid g;
    g.cell = 64.0; g.count_x = 1; g.count_z = 1; g.key = "{x:03}_{z:03}";
    w.set_grid(g);
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 17; wt.base = 0.0; wt.quantum = 0.01;
    w.set_terrain(wt);
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(proj.add_document("world", "world", false, false, &error, "scenes/world") && proj.save(error) &&
               proj.save_document("world", w, issues, error));

    std::string trees_path;
    JAGE_CHECK(proj.scene_path("world/000_000", jage::scene::kSurveyTreesFile, trees_path, error));
    JAGE_CHECK(jage::platform::create_directories(jage::platform::parent_path(trees_path)));
    // One high-confidence tall tree and one low-confidence tree filtered out by min_confidence.
    const jage::scene::SurveyTree trees[2] = {
        {16.0f, 20.0f, 100.0f, 15.0f, 8.0f, 0.90f},
        {40.0f, 40.0f, 100.0f, 12.0f, 6.0f, 0.20f},
    };
    JAGE_CHECK(jage::platform::write_file(trees_path, jage::scene::survey_trees_bytes(trees)));

    vg::SurveyPlantOptions opt;
    opt.cover_type = 1;
    opt.min_confidence = 0.5f;
    opt.min_height = 3.0f;
    opt.max_height = 30.0f;
    vg::SurveyPlantReport rep;
    JAGE_CHECK(vg::plant_survey_trees(proj, "world", opt, rep, error));
    JAGE_CHECK(rep.chunks_written == 1 && rep.trees_read == 2 && rep.trees_planted == 1 && rep.cells_covered >= 1);

    vg::WorldCells wc;
    std::vector<std::uint32_t> cells;
    bool present = false;
    JAGE_CHECK(vg::open_world(proj, "world", wc, error) && vg::read_chunk(proj, wc, 0, 0, cells, present, error) && present);
    // Center quad of (16, 20) over 64 m / 16 quads (= 4 m/quad) is (4, 5).
    const vg::Cell c_hit = vg::cell_of(cells[5u * 16u + 4u]);
    const vg::Cell c_skip = vg::cell_of(cells[10u * 16u + 10u]);
    JAGE_CHECK(c_hit.type == 1 && c_hit.density == 255 && c_hit.growth > 100 && c_skip.type == 0);
}

#endif

namespace {

// a 64-quad chunk: codes on a tilted wave, three layers, one cut quad; a table of two plants (one of two levels) in two covers
struct Fixture {
    static constexpr std::uint32_t kQuads = 64;
    std::vector<std::uint16_t> codes;
    std::vector<std::uint8_t> quads;
    vg::Table table;
    vg::Ground ground;
    Fixture() {
        const std::uint32_t side = kQuads + 1 + 4, qside = kQuads + 2;
        codes.resize(static_cast<std::size_t>(side) * side);
        for (std::uint32_t z = 0; z < side; ++z)
            for (std::uint32_t x = 0; x < side; ++x) codes[static_cast<std::size_t>(z) * side + x] = static_cast<std::uint16_t>(30000 + x * 37 + z * 11 + (x * z) % 23);
        quads.resize(static_cast<std::size_t>(qside) * qside);
        for (std::uint32_t z = 0; z < qside; ++z)
            for (std::uint32_t x = 0; x < qside; ++x) quads[static_cast<std::size_t>(z) * qside + x] = static_cast<std::uint8_t>((x + z) % 3);
        quads[static_cast<std::size_t>(5 + 1) * qside + 9 + 1] = 255;
        ground.codes = codes;
        ground.side = side;
        ground.apron = 2;
        ground.quads = quads;
        ground.quad_side = qside;
        vg::VegetationTable t;
        vg::VegetationClass k;
        k.material.id = 11;
        t.classes = {k};
        vg::VegetationPlant a, b;
        a.mesh.id = 21;
        a.full = 10;
        a.reach = 40;
        a.far_share = 0.25f;
        b.mesh.id = 22;
        b.levels = 2;
        b.full = 10;
        b.reach = 40;
        b.far_share = 0.25f;
        t.plants = {a, b};
        vg::VegetationCover c1, c2;
        c1.places = 3;
        c1.plants[0] = 0;
        c1.shares[0] = 0.6f;
        c1.plants[1] = 1;
        c1.shares[1] = 0.4f;
        c2.places = 2;
        c2.plants[0] = 1;
        c2.shares[0] = 1;
        t.covers = {c1, c2};
        std::string error;
        if (!vg::compile_table(t, 64, table, error)) std::printf("    table: %s\n", error.c_str());
    }
    [[nodiscard]] std::vector<std::uint32_t> cells() const {
        std::vector<std::uint32_t> out(static_cast<std::size_t>(kQuads) * kQuads);
        for (std::uint32_t z = 0; z < kQuads; ++z)
            for (std::uint32_t x = 0; x < kQuads; ++x)
                out[static_cast<std::size_t>(z) * kQuads + x] = vg::cell_word(vg::Cell{static_cast<std::uint8_t>((x / 8 + z / 8) % 3), static_cast<std::uint8_t>(128 + (x * 3 + z) % 128), static_cast<std::uint8_t>(64 + z * 3), static_cast<std::uint8_t>(x % 5 == 0 ? 1 : 0)});
        return out;
    }
};

#if JAGE_VEGETATION_GPU_TESTS || JAGE_VEGETATION_CPU_GROW
std::uint64_t fnv(std::span<const vg::Record> records) {
    std::uint64_t h = 1469598103934665603ull;
    for (const vg::Record& r : records)
        for (const std::uint32_t w : r.w)
            for (int b = 0; b < 4; ++b) { h ^= (w >> (8 * b)) & 0xFFu; h *= 1099511628211ull; }
    return h;
}

#endif
}  // namespace

#if JAGE_VEGETATION_GPU_TESTS || JAGE_VEGETATION_CPU_GROW
JAGE_TEST(grow, candidates_hash_alike_on_every_backend) {
    // fixed vectors of the hash, which vegetation_core.slang mirrors
    JAGE_CHECK(vg::hash(0, 0, 0, 0) == 0u);
    std::printf("    hash(1, 2, 3, live) = 0x%08X, hash(-5, 7, 15, pose) = 0x%08X\n", vg::hash(1, 2, 3, vg::kSaltLive), vg::hash(-5, 7, 15, vg::kSaltPose));
    JAGE_CHECK(vg::hash(1, 2, 3, vg::kSaltLive) == 0x05C8624Du && vg::hash(-5, 7, 15, vg::kSaltPose) == 0x2B28EB30u);
    Fixture fx;
    vg::Resident ring;
    ring.configure(Fixture::kQuads, 4, 4, 2);
    std::string error;
    JAGE_CHECK(ring.admit(2, 1, vg::deflate_cells(fx.cells()), error) && ring.centre(2, 1, error));
    vg::CpuStage stage;
    stage.reset(fx.table, Fixture::kQuads, vg::slope_shift(0.01526, 1.0));
    const auto slot = static_cast<std::uint32_t>(ring.slot_of(2, 1));
    stage.grow(ring, slot, {}, fx.ground);
    std::vector<vg::Record> all;
    std::uint32_t lives = 0, cut = 0, still = 0;
    for (std::uint32_t b = 0; b < ring.pages(); ++b) {
        const std::span<const vg::Record> c = stage.block(slot, b);
        all.insert(all.end(), c.begin(), c.end());
    }
    for (std::size_t i = 0; i < all.size(); ++i) {
        const vg::Record& r = all[i];
        if (!vg::record_lives(r)) continue;
        ++lives;
        still += vg::record_still(r) ? 1u : 0u;
        const std::uint32_t qx = vg::record_x(r) / 128, qz = vg::record_z(r) / 128;
        cut += qx == 9 && qz == 5 ? 1u : 0u;
        JAGE_CHECK(vg::record_slot(r) == slot && vg::record_plant(r) < 2 && vg::record_layer(r) == (qx + 1 + qz + 1) % 3);
    }
    JAGE_CHECK(all.size() == static_cast<std::size_t>(Fixture::kQuads) * Fixture::kQuads * 3 && cut == 0 && lives > 3000 && still > 0);
    const std::uint64_t h = fnv(all);
    std::printf("    %u of %zu places live, %u still; candidates hash 0x%016llX\n", lives, all.size(), still, static_cast<unsigned long long>(h));
    JAGE_CHECK(h == 0xA7D76C2AD26E66BBull);
#if JAGE_VEGETATION_GPU_TESTS
    // the GPU stage's kernels on the test device: the fixed vectors through veg_hash, the same candidates from the slot arrays
    if (std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("vegetation-grow"); jage::test::require_graphics_device(dev != nullptr, "the GPU stage's grow")) {
        if (!vg::gpu::capable(dev->capabilities())) {
            std::printf("    the device's compute writes no buffers that draws read: the CPU stage grows here\n");
        } else {
            const std::array<std::uint32_t, 4> entries[] = {{1u, 2u, 3u, vg::kSaltLive}, {static_cast<std::uint32_t>(-5), 7u, 15u, vg::kSaltPose}, {0u, 0u, 0u, 0u}};
            std::vector<std::uint32_t> hashes;
            JAGE_CHECK(vg::gpu::probe_on_device(*dev, entries, hashes, error));
            JAGE_CHECK(hashes.size() == 3 && hashes[0] == 0x05C8624Du && hashes[1] == 0x2B28EB30u && hashes[2] == 0u);
            std::vector<vg::Record> grown;
            JAGE_CHECK(vg::gpu::grow_on_device(*dev, vg::table_buffer(fx.table, Fixture::kQuads, vg::slope_shift(0.01526, 1.0)), fx.ground, ring.slot(slot).cells, Fixture::kQuads, vg::GrowBlock{2, 1, slot, 0}, grown, error));
            if (!error.empty()) std::printf("    %s\n", error.c_str());
            std::printf("    %s: candidates hash 0x%016llX\n", dev->capabilities().device_name.c_str(), static_cast<unsigned long long>(fnv(grown)));
            JAGE_CHECK(grown.size() == all.size() && fnv(grown) == 0xA7D76C2AD26E66BBull);
        }
    }
#endif
    // one changed cell grows its block alone and changes only that block's candidates
    const std::uint32_t one = vg::cell_word(vg::Cell{2, 255, 255, 0});
    std::vector<std::uint32_t> pages;
    ring.take_dirty(slot, pages);
    JAGE_CHECK(ring.set_cells(2, 1, vg::CellRect{40, 20, 1, 1}, std::span(&one, 1), error));
    ring.take_dirty(slot, pages);
    const std::uint64_t before = stage.grown_blocks();
    stage.grow(ring, slot, pages, fx.ground);
    JAGE_CHECK(pages.size() == 1 && stage.grown_blocks() == before + 1 && fnv(stage.block(slot, 0)) == fnv(std::span(all).subspan(0, 256 * 3)));
}
#endif

#if JAGE_VEGETATION_GPU_TESTS
JAGE_TEST(cullgpu, full_density_keeps_the_highest_ranks_tall_until_thinning) {
    vg::CullFrame frame;
    frame.quads = 256;
    frame.reach_q = 1000;
    frame.plants.resize(2);
    for (auto& p : frame.plants) {
        p.step2 = 10000;
        p.reach2 = 640000;
        p.keep[0] = p.keep[1] = 255;
        p.keep[2] = 250;
        p.keep[3] = 245;
        p.keep[4] = 244;
        p.keep[5] = p.keep[6] = 212;
    }
    auto& own = frame.plants[1];
    own.own = true;
    own.levels = 2;
    own.first_key = 1;
    own.ranks[0] = 127;
    own.band_d2[0] = own.level_d2[0] = 100;
    own.band_d2[1] = own.level_d2[1] = own.band_d2[2] = own.level_d2[2] = 0xFFFFFFFFu;

    struct Sample { std::uint32_t plant, rank, x, z; float height; };
    constexpr Sample samples[] = {
        {0, 255, 0, 0, 1}, {0, 245, 0, 0, 1}, {1, 127, 50, 0, 1},
        {0, 255, 100, 0, 1}, {0, 255, 100, 50, 0.75f}, {0, 255, 100, 99, 0.0199f}, {0, 255, 100, 100, 0},
        {0, 245, 100, 100, 6.0f / 11}, {0, 245, 150, 100, 0.75f / 11}, {0, 245, 200, 0, 0},
        {1, 127, 100, 50, 0.75f}, {0, 200, 200, 100, 13.0f / 25.6f}
    };
    std::vector<std::array<std::uint32_t, 4>> records;
    for (const auto& s : samples) {
        const vg::Record r{{s.x | (s.z << 16), 0, s.plant | (s.rank << 14), 255}};
        const auto& p = frame.plants[s.plant];
        const auto d2 = s.x * s.x + s.z * s.z;
        const auto at = vg::place_level(p, r, d2);
        const float h = std::min(vg::rank_fade(p, at.rank, d2), vg::level_growth(p, r, d2));
        std::printf("    rank %u relative %u d2 %u CPU %.6f expected %.6f\n", s.rank, at.rank, d2, static_cast<double>(h), static_cast<double>(s.height));
        JAGE_CHECK(std::fabs(h - s.height) < 0.00001f);
        JAGE_CHECK((vg::place_key(frame, r) != vg::kNoKey) == (at.rank <= p.keep[d2 / p.step2]));
        records.push_back(std::to_array(r.w));
    }
    auto dev = jage::test::try_create_native_device("vegetation-fade");
    if (!jage::test::require_graphics_device(dev != nullptr, "camera fade") || !vg::gpu::capable(dev->capabilities())) return;
    std::vector<std::uint32_t> result;
    std::string error;
    JAGE_CHECK(vg::gpu::probe_on_device(*dev, records, result, error, &frame));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(result.size() == records.size());
    for (std::size_t i = 0; i < result.size(); ++i) {
        const float h = std::bit_cast<float>(result[i]);
        std::printf("    rank %u shader %.6f expected %.6f\n", samples[i].rank, static_cast<double>(h), static_cast<double>(samples[i].height));
        JAGE_CHECK(std::fabs(h - samples[i].height) < 0.00001f);
    }
}
#endif

#if !JAGE_VEGETATION_GPU_TESTS
JAGE_TEST(cull, the_old_table_keeps_its_bytes_and_own_levels_count_one_key_each) {
    namespace j = jage::core::json;
    Fixture fx;
    std::string error;
    vg::VegetationTable t = fx.table.source;
    j::Value old = vg::table_to_json(t, true);
    for (auto& plant : old.find("plants")->as_array()) JAGE_CHECK(plant.erase("own_levels"));
    JAGE_CHECK(j::write(vg::table_to_json(t)) == j::write(old));
    JAGE_CHECK(fx.table.digest == jage::core::sha256(j::write(old)));
    vg::Table table;
    vg::VegetationTable back;
    JAGE_CHECK(vg::table_from_json(old, back, error) && vg::compile_table(back, 64, table, error) && table.digest == fx.table.digest);

    auto& levels = t.plants[0].own_levels;
    levels[0] = {{23}, 8, 1};
    levels[1] = {{24}, 20, 8};
    const auto json = vg::table_to_json(t);
    JAGE_CHECK(json.find("plants")->as_array()[0].find("own_levels")->as_array().size() == 2);
    JAGE_CHECK(vg::table_from_json(json, back, error) && vg::compile_table(back, 64, table, error));
    JAGE_CHECK(j::write(vg::table_to_json(back)) == j::write(json) && table.digest != fx.table.digest);
    JAGE_CHECK(table.keys == 5 && table.plants[0].own && table.plants[1].first_key == 3);
    JAGE_CHECK(vg::mesh_levels(table, 23) == 1 && vg::mesh_levels(table, 22) == 2);
    JAGE_CHECK(table.key_meshes.size() == 5 && table.key_meshes[2].mesh == 24 && table.key_meshes[2].level == 0 && table.key_meshes[4].level == 1);

    j::Value bad = json;
    auto& list = bad.find("plants")->as_array()[0].find("own_levels")->as_array();
    list.resize(4);
    JAGE_CHECK(!vg::table_from_json(bad, back, error) && error.find("5 levels") != std::string::npos);
    list.resize(2);
    list[1].set("material", j::Value("other"));
    JAGE_CHECK(!vg::table_from_json(bad, back, error) && error.find("material class") != std::string::npos);
    levels[1].from = 7;
    JAGE_CHECK(!vg::compile_table(t, 64, table, error));
    levels[1].from = 20;
    levels[0].share = 16;
    JAGE_CHECK(!vg::compile_table(t, 64, table, error));
    levels[0] = {};
    JAGE_CHECK(!vg::compile_table(t, 64, table, error));
    levels[0] = {{23}, 8, 1};
    const vg::VegetationPlant tuft = t.plants[0];
    t.plants.resize(1);
    while (t.plants.size() < 42) t.plants.push_back(tuft);
    t.plants.push_back(fx.table.source.plants[1]);
    JAGE_CHECK(vg::compile_table(t, 64, table, error) && table.keys == 128);
    t.plants[42] = tuft;
    JAGE_CHECK(!vg::compile_table(t, 64, table, error) && error.find("129") != std::string::npos);
}

JAGE_TEST(cull, a_short_switch_band_keeps_the_low_bits_of_its_span) {
    vg::PlantFrame p;
    p.own = true;
    p.levels = 2;
    p.band_d2[0] = 324;
    p.level_d2[0] = 576;
    vg::Record r;
    JAGE_CHECK(vg::place_level(p, r, 361).level == 1);
    r.w[2] = 255u << 22;
    JAGE_CHECK(vg::place_level(p, r, 361).level == 0);
    JAGE_CHECK(vg::place_level(p, r, 575).level == 0 && vg::place_level(p, r, 576).level == 1);
    JAGE_CHECK(vg::level_growth(p, r, 324) == 1 && vg::level_growth(p, r, 575) == 0);
}

JAGE_TEST(cull, the_rank_changes_only_at_the_places_own_switch_and_thinning_is_relative) {
    Fixture fx;
    vg::VegetationTable t = fx.table.source;
    auto& tuft = t.plants[0];
    tuft.full = 25;
    tuft.fade = 4;
    tuft.own_levels[0] = {{23}, 8, 1};
    tuft.own_levels[1] = {{24}, 20, 8};
    vg::Table table;
    std::string error;
    JAGE_CHECK(vg::compile_table(t, 64, table, error));
    vg::Resident ring;
    ring.configure(Fixture::kQuads, 1, 1, 2);
    vg::FrameInputs in;
    in.chunk_side = 64;
    const auto frame = vg::cull_frame(table, ring, in);
    if (frame.plants.empty()) return;
    const auto& p = frame.plants[0];
    const auto sq = [](std::uint32_t m) { return m * m * 512u * 512u; };
    JAGE_CHECK(p.band_d2[1] == sq(16) && p.level_d2[1] == sq(20) && p.ranks[1] == 31);
    const auto cheaper = vg::scaled_switches(p, 2);
    JAGE_CHECK(cheaper.level_d2[1] == sq(10) && cheaper.band_d2[1] == sq(8) && cheaper.level_d2[2] == 0xFFFFFFFFu);
    const auto words = vg::frame_words(frame);
    JAGE_CHECK(words[vg::kFrameHeadWords + 25] == sq(16) && ((words[vg::kFrameHeadWords + 27] >> 8) & 255) == 31);
    vg::Record r;
    r.w[3] = 255;
    std::uint32_t kept = 0, half = 0;
    for (std::uint32_t rank = 0; rank < 256; ++rank) {
        r.w[2] = rank << 14 | 128u << 22;
        JAGE_CHECK(vg::kept_level(cheaper, r, sq(11), sq(11)) == (rank < 32 ? 2u : vg::kNoLevel));
        const auto at = vg::place_level(p, r, sq(21));
        if (at.level == vg::kNoLevel) continue;
        JAGE_CHECK(at.level == 2 && at.rank == rank * 8);
        ++kept;
        half += at.rank < 128 ? 1u : 0u;
    }
    JAGE_CHECK(kept == 32 && half == 16);
    for (const std::uint32_t rank : {16u, 32u}) {
        r.w[2] = rank << 14 | 128u << 22;
        const auto mid = (sq(16) + sq(20)) / 2;
        JAGE_CHECK(vg::place_level(p, r, mid).level == 1 && vg::level_growth(p, r, mid) == 0);
        JAGE_CHECK(vg::place_level(p, r, mid + 1).level == (rank < 32 ? 2 : vg::kNoLevel));
        JAGE_CHECK(vg::level_growth(p, r, mid + 1) < 0.001f);
        r.w[2] = rank << 14 | 240u << 22;
        JAGE_CHECK(vg::place_level(p, r, mid + 1).level == 1);
    }
}

// Bug: every tree of a row switched where the row's tallest did, so a wood of low trees stood in its near mesh far past its size on screen.
JAGE_TEST(cull, each_tree_of_a_row_switches_and_ends_at_its_own_height_on_screen) {
    Fixture fx;
    std::string error;
    vg::Resident ring;
    ring.configure(Fixture::kQuads, 4, 4, 2);
    const std::vector<std::uint32_t> full(static_cast<std::size_t>(Fixture::kQuads) * Fixture::kQuads, vg::cell_word(vg::Cell{1, 255, 255, 0}));
    JAGE_CHECK(ring.admit(1, 1, vg::deflate_cells(full), error) && ring.centre(1, 1, error));
    const auto slot = static_cast<std::uint32_t>(ring.slot_of(1, 1));
    // the third switch lies past the reach for the tallest, the fourth plant's reach is that of two pixels
    constexpr std::array<float, 3> kAt{20, 40, 200};
    const std::array<std::array<float, 3>, 2> switches{{kAt, kAt}};
    const std::array<float, 2> far{1000, 1000}, near{1000, 48};
    for (const float least : {1.0f, 0.5f}) {
        vg::VegetationTable t = fx.table.source;
        vg::VegetationPlant& tree = t.plants[1];
        tree.levels = 4;
        tree.full = tree.reach = 58;
        tree.fade = 0;
        tree.max_height = 36;
        tree.min_height = 36 * least;
        vg::Table table;
        JAGE_CHECK(vg::compile_table(t, 64, table, error));
        const std::uint32_t first = table.plants[1].first_key;
        for (const std::array<float, 2>& limits : {far, near}) {
            vg::FrameInputs in;
            in.eye_x = in.eye_z = 64;
            in.chunk_side = 64;
            in.switches = switches;
            in.limits = limits;
            const vg::CullFrame f = vg::cull_frame(table, ring, in);
            std::uint32_t wrong = 0, seen = 0;
            for (const std::uint32_t growth : {64u, 128u, 255u})
                for (const std::uint32_t size : {0u, 100u, 255u}) {
                    const double share = (static_cast<double>(least) + (1 - static_cast<double>(least)) * size / 255) * growth / 255;
                    for (std::uint32_t x = 64; x < 57 * 128; x += 32) {
                        const double d = x / 128.0;
                        std::uint32_t level = 0;
                        bool beside = std::fabs(d - static_cast<double>(limits[1]) * share) < 0.02;
                        for (const float at : kAt) { level += d > static_cast<double>(at) * share ? 1u : 0u; beside = beside || std::fabs(d - static_cast<double>(at) * share) < 0.02; }
                        if (beside) continue;
                        vg::Record r;
                        r.w[0] = x;
                        r.w[2] = 1u | slot << 10 | size << 22;
                        r.w[3] = growth;
                        wrong += vg::place_key(f, r) != (d > static_cast<double>(limits[1]) * share ? vg::kNoKey : first + level) ? 1u : 0u;
                        ++seen;
                    }
                }
            std::printf("    least height %.0f %% of the greatest, two pixels at %.0f m: %u of %u places at another level than their size asks\n", static_cast<double>(least) * 100, static_cast<double>(limits[1]), wrong, seen);
            JAGE_CHECK(seen > 1000 && wrong == 0);
            // the greatest height keeps the row's own integers
            vg::Record r;
            r.w[2] = 1u | slot << 10 | 255u << 22;
            r.w[3] = 255;
            r.w[0] = 20 * 128;
            JAGE_CHECK(vg::place_key(f, r) == first && f.plants[1].level_d2[0] == 20u * 512 * 20 * 512);
            r.w[0] = 20 * 128 + 1;
            JAGE_CHECK(vg::place_key(f, r) == first + 1);
        }
    }
}

JAGE_TEST(cull, a_switch_by_height_comes_no_nearer_than_the_one_in_metres_before_it) {
    Fixture fx;
    vg::VegetationTable t = fx.table.source;
    auto& tuft = t.plants[0];
    tuft.full = tuft.reach;
    tuft.min_height = tuft.max_height;
    tuft.fade = 0;
    tuft.own_levels[0] = {{23}, 8, 1};
    tuft.own_levels[1] = {{24}, 0, 8};
    vg::Table table;
    std::string error;
    JAGE_CHECK(vg::compile_table(t, 64, table, error));
    vg::Resident ring;
    ring.configure(Fixture::kQuads, 1, 1, 2);
    const std::array<std::array<float, 3>, 2> switches{{{8, 30, 40}, {40, 40, 40}}};
    vg::FrameInputs in;
    in.chunk_side = 64;
    in.switches = switches;
    const vg::PlantFrame p = vg::cull_frame(table, ring, in).plants[0];
    const auto sq = [](double m) { return static_cast<std::uint64_t>(m * m * 512 * 512); };
    vg::Record r;
    r.w[2] = 255u << 22;
    // the tallest: its first mesh to 8 m, the second to 30 m; one of half the height to 15 m; one of a tenth has no place for the second
    r.w[3] = 255;
    JAGE_CHECK(vg::place_level(p, r, sq(7.9)).level == 0 && vg::place_level(p, r, sq(8.1)).level == 1 && vg::place_level(p, r, sq(29)).level == 1 && vg::place_level(p, r, sq(30.1)).level == 2);
    r.w[3] = 128;
    JAGE_CHECK(vg::place_level(p, r, sq(7.9)).level == 0 && vg::place_level(p, r, sq(14)).level == 1 && vg::place_level(p, r, sq(15.2)).level == 2);
    r.w[3] = 26;
    JAGE_CHECK(vg::place_level(p, r, sq(7.9)).level == 0 && vg::place_level(p, r, sq(8.1)).level == 2 && vg::level_growth(p, r, sq(3.06)) == 1);
    r.w[2] = 255u << 22 | 40u << 14;
    JAGE_CHECK(vg::place_level(p, r, sq(7.9)).level == 0 && vg::place_level(p, r, sq(8.1)).level == vg::kNoLevel);
}

JAGE_TEST(cull, rank_thinning_keeps_the_far_share) {
    Fixture fx;
    vg::VegetationTable one_height = fx.table.source;
    one_height.plants[1].min_height = one_height.plants[1].max_height;
    std::string error;
    JAGE_CHECK(vg::compile_table(one_height, 64, fx.table, error));
    vg::Resident ring;
    ring.configure(Fixture::kQuads, 4, 4, 2);
    std::vector<std::uint32_t> full(static_cast<std::size_t>(Fixture::kQuads) * Fixture::kQuads, vg::cell_word(vg::Cell{1, 255, 255, 0}));
    JAGE_CHECK(ring.admit(1, 1, vg::deflate_cells(full), error) && ring.centre(1, 1, error));
    vg::CpuStage stage;
    stage.reset(fx.table, Fixture::kQuads, 0);
    const auto slot = static_cast<std::uint32_t>(ring.slot_of(1, 1));
    stage.grow(ring, slot, {}, fx.ground);
    std::vector<vg::BlockRef> blocks;
    for (std::uint32_t b = 0; b < ring.pages(); ++b) blocks.push_back(vg::BlockRef{slot, b, stage.block(slot, b)});
    // the eye at the chunk's -x edge: the near quads hold every place, those where the fade starts the far share
    const std::array<std::array<float, 3>, 2> switches{{{40, 40, 40}, {20, 40, 40}}};
    vg::FrameInputs in;
    in.eye_x = 64.0;
    in.eye_z = 96.0;
    in.chunk_side = 64;
    in.switches = switches;
    const vg::CullFrame f = vg::cull_frame(fx.table, ring, in);
    vg::Lists lists;
    vg::cull(f, blocks, lists);
    std::uint32_t near_kept = 0, near_all = 0, far_kept = 0, far_all = 0, level1_near = 0, level1_far = 0;
    for (const vg::BlockRef& b : blocks)
        for (const vg::Record& r : b.candidates) {
            if (!vg::record_lives(r)) continue;
            const double x = vg::record_x(r) / 128.0, z = vg::record_z(r) / 128.0 - 32.0, d = std::sqrt(x * x + z * z);
            const std::uint32_t k = vg::place_key(f, r);
            if (d < 9) { ++near_all; near_kept += k != vg::kNoKey ? 1u : 0u; }
            if (d > 19 && d < 20) { ++far_all; far_kept += k != vg::kNoKey ? 1u : 0u; }
            if (k == 2 && d < 19) ++level1_near;
            if (k == 2 && d > 21) ++level1_far;
        }
    const double fade_share = static_cast<double>(far_kept) / far_all;
    std::printf("    near %u of %u, at the fade's start %u of %u (%.3f), level 1 of plant 1: %u before 20 m, %u after\n", near_kept, near_all, far_kept, far_all, fade_share, level1_near, level1_far);
    JAGE_CHECK(near_kept == near_all && near_all > 200 && fade_share > 0.2 && fade_share < 0.4 && level1_near == 0 && level1_far > 0);
    JAGE_CHECK(lists.counts.size() == 3 && lists.instances.size() == static_cast<std::size_t>(lists.counts[0]) + lists.counts[1] + lists.counts[2]);
    // nothing pops: an eye moved away keeps a subset of what it kept nearer
    vg::FrameInputs away = in;
    away.eye_x = 60.0;
    const vg::CullFrame g = vg::cull_frame(fx.table, ring, away);
    std::uint32_t popped = 0;
    for (const vg::BlockRef& b : blocks)
        for (const vg::Record& r : b.candidates) popped += vg::place_key(g, r) != vg::kNoKey && vg::place_key(f, r) == vg::kNoKey ? 1u : 0u;
    JAGE_CHECK(popped == 0);
    // the lists are the same on the jobs and on one thread
    const bool pool = jage::jobs::started();
    if (!pool) jage::jobs::start();
    vg::Lists on_jobs, one;
    vg::cull(f, blocks, on_jobs);
    jage::jobs::stop();
    vg::cull(f, blocks, one);
    if (pool) jage::jobs::start();
    std::printf("    %zu blocks, %zu instances on the jobs and %zu on one thread\n", blocks.size(), on_jobs.instances.size(), one.instances.size());
    JAGE_CHECK(blocks.size() > 8 && on_jobs.counts == one.counts && on_jobs.offsets == one.offsets && on_jobs.instances.size() == one.instances.size() &&
               std::memcmp(on_jobs.instances.data(), one.instances.data(), one.instances.size() * sizeof(vg::Record)) == 0);
}

// The casters' distances: every place lies in its block's span, so a block one keep byte covers whole needs no look at its places, and a place
// casts by the integers it draws by.
JAGE_TEST(cull, a_casters_block_spans_its_places_and_a_place_casts_by_the_integers_it_draws_by) {
    Fixture fx;
    vg::VegetationTable t = fx.table.source;
    for (vg::VegetationPlant& p : t.plants) p.caster_reach = p.reach;
    vg::Table table;
    std::string error;
    JAGE_CHECK(vg::compile_table(t, 64, table, error));
    vg::Resident ring;
    ring.configure(Fixture::kQuads, 4, 4, 2);
    std::vector<std::uint32_t> full(static_cast<std::size_t>(Fixture::kQuads) * Fixture::kQuads, vg::cell_word(vg::Cell{1, 255, 255, 0}));
    JAGE_CHECK(ring.admit(1, 1, vg::deflate_cells(full), error) && ring.centre(1, 1, error));
    vg::CpuStage stage;
    stage.reset(table, Fixture::kQuads, 0);
    const auto slot = static_cast<std::uint32_t>(ring.slot_of(1, 1));
    stage.grow(ring, slot, {}, fx.ground);
    std::uint32_t outside = 0, otherwise = 0, casts = 0, all = 0;
    const std::array<std::array<double, 2>, 4> eyes{{{64, 96}, {101.3, 77.9}, {130, 60}, {96, 127.99}}};
    for (const std::array<double, 2>& e : eyes) {
        vg::FrameInputs in;
        in.eye_x = e[0];
        in.eye_z = e[1];
        in.chunk_side = 64;
        const vg::CullFrame f = vg::cull_frame(table, ring, in);
        const vg::GridEye eye = vg::grid_eye(in.eye_x, in.eye_z, 0, 0, 64);
        for (std::uint32_t b = 0; b < ring.pages(); ++b) {
            const vg::SquaredSpan span = vg::block_distance2(eye, 1, 1, Fixture::kQuads, b);
            for (const vg::Record& r : stage.block(slot, b)) {
                if (!vg::record_lives(r)) continue;
                const std::uint64_t d2 = vg::place_distance2(eye, 1, 1, Fixture::kQuads, r);
                const std::uint32_t keep = vg::caster_keep(f.plants[vg::record_plant(r)], d2);
                const bool cast = keep != vg::kNoKeep && vg::record_rank(r) <= keep;
                outside += d2 < span.least || d2 > span.greatest ? 1u : 0u;
                otherwise += cast != (vg::place_key(f, r) != vg::kNoKey) ? 1u : 0u;
                casts += cast ? 1u : 0u;
                ++all;
            }
        }
    }
    std::printf("    %u of %u places cast; %u outside their block's span, %u cast otherwise than they draw\n", casts, all, outside, otherwise);
    JAGE_CHECK(casts > 0 && casts < all && outside == 0 && otherwise == 0);
}

JAGE_TEST(cull, the_held_eye_moves_only_the_level_switch_across_a_chunk_edge) {
    vg::CullFrame f;
    f.quads = 256;
    f.reach_q = 128;
    f.slot_dx[0] = 1;
    f.eye_x = vg::kEyeUnits - 1;
    auto& p = f.plants.emplace_back();
    p.reach2 = 128 * 128;
    p.levels = 2;
    p.level_d2[0] = 100 * 100;
    p.level_d2[1] = p.level_d2[2] = 0xFFFFFFFFu;
    vg::Record r;
    r.w[0] = 100;
    r.w[3] = 255;
    JAGE_CHECK(vg::place_key(f, r) == 1);
    f.level_dx = -2;
    JAGE_CHECK(vg::place_key(f, r) == 0);
    JAGE_CHECK(vg::frame_words(f)[25] == static_cast<std::uint32_t>(-2));
    p.own = true;
    p.band_d2[0] = p.level_d2[0];
    p.ranks[0] = 31;
    r.w[2] = 32u << 14;
    p.keep[63] = 32;
    JAGE_CHECK(vg::place_key(f, r) == 0);
    f.level_dx = 0;
    JAGE_CHECK(vg::place_key(f, r) == vg::kNoKey);
    f.level_dx = -2;
    r.w[2] = 0;
    r.w[0] = 128;
    JAGE_CHECK(vg::place_key(f, r) == vg::kNoKey);
}

JAGE_TEST(cull, a_plant_two_chunks_off_is_dropped_at_the_greatest_reach) {
    Fixture fx;
    vg::VegetationTable t = fx.table.source;
    for (vg::VegetationPlant& p : t.plants) { p.reach = 60; p.full = 60; p.fade = 0; }
    vg::Table table;
    std::string error;
    JAGE_CHECK(vg::compile_table(t, 64, table, error));
    vg::Resident ring;
    ring.configure(Fixture::kQuads, 4, 4, 2);
    std::vector<std::uint32_t> full(static_cast<std::size_t>(Fixture::kQuads) * Fixture::kQuads, vg::cell_word(vg::Cell{1, 255, 255, 0}));
    JAGE_CHECK(ring.admit(1, 1, vg::deflate_cells(full), error) && ring.admit(2, 2, vg::deflate_cells(full), error) && ring.centre(1, 1, error));
    vg::FrameInputs in;
    in.eye_x = 64.0;
    in.eye_z = 64.0;
    in.chunk_side = 64;
    const vg::CullFrame f = vg::cull_frame(table, ring, in);
    // the reach is 15/16 of a chunk: 30 720 units, so no squared distance in the ring passes 2^31
    JAGE_CHECK(f.reach_q == vg::kReachLimit && f.plants[0].reach2 == vg::kReachLimit * vg::kReachLimit && f.eye_x == 0 && f.eye_z == 0);
    // a place of the diagonal chunk 50 000 units off on both axes: 2 * 50 000^2 wraps a u32 to 705 032 704, under the reach, without the axis guard
    vg::Record r;
    r.w[0] = 4308u | 4308u << 16;
    r.w[2] = static_cast<std::uint32_t>(ring.slot_of(2, 2)) << 10;
    r.w[3] = 255;
    JAGE_CHECK(vg::place_key(f, r) == vg::kNoKey);
    // nor does it cast: its squared distance as the casters' lists hold it does not wrap
    const vg::GridEye eye = vg::grid_eye(in.eye_x, in.eye_z, 0, 0, 64);
    JAGE_CHECK(vg::caster_keep(f.plants[0], vg::place_distance2(eye, 2, 2, Fixture::kQuads, r)) == vg::kNoKeep);
    // and one just inside the reach is kept
    r.w[0] = (32u * 128u) | (32u * 128u) << 16;
    r.w[2] = static_cast<std::uint32_t>(ring.slot_of(1, 1)) << 10;
    JAGE_CHECK(vg::place_key(f, r) == 0u);
}

JAGE_TEST(cull, the_last_fade_metres_thin_to_nothing_and_shrink_the_ring) {
    Fixture fx;
    vg::Resident ring;
    ring.configure(Fixture::kQuads, 4, 4, 2);
    std::vector<std::uint32_t> full(static_cast<std::size_t>(Fixture::kQuads) * Fixture::kQuads, vg::cell_word(vg::Cell{1, 255, 255, 0}));
    std::string error;
    JAGE_CHECK(ring.admit(1, 1, vg::deflate_cells(full), error) && ring.centre(1, 1, error));
    vg::CpuStage stage;
    stage.reset(fx.table, Fixture::kQuads, 0);
    const auto slot = static_cast<std::uint32_t>(ring.slot_of(1, 1));
    stage.grow(ring, slot, {}, fx.ground);
    // plant 0: full 10 m, reach 40 m, fade 20 m, far share 0.25; the eye at the chunk's -x edge
    vg::FrameInputs in;
    in.eye_x = 64.0;
    in.eye_z = 96.0;
    in.chunk_side = 64;
    const vg::CullFrame f = vg::cull_frame(fx.table, ring, in);
    const vg::PlantFrame& p = f.plants[0];
    // a place of rank 0 one unit inside the reach shrinks: its keep byte is under the vertex stage's tenth (25.6)
    const std::uint32_t last = std::min(vg::kKeepSteps - 1, (p.reach2 - 1) / p.step2);
    std::printf("    keep byte one unit inside the reach %u, at the fade's start (20 m) %u\n", p.keep[last], p.keep[std::min(vg::kKeepSteps - 1, 20u * 512u * 20u * 512u / p.step2)]);
    JAGE_CHECK(p.keep[last] < 26);
    // the kept share falls band by band from the fade's start to the reach, and nothing kept in the last metre draws at full size
    std::array<std::uint32_t, 5> kept{}, all{};
    std::uint32_t ring_full = 0, ring_kept = 0;
    for (std::uint32_t b = 0; b < ring.pages(); ++b)
        for (const vg::Record& r : stage.block(slot, b)) {
            if (!vg::record_lives(r) || vg::record_plant(r) != 0) continue;
            const double x = vg::record_x(r) / 128.0, z = vg::record_z(r) / 128.0 - 32.0, d = std::sqrt(x * x + z * z);
            const bool k = vg::place_key(f, r) != vg::kNoKey;
            if (d >= 20 && d < 40) { const auto band = static_cast<std::size_t>((d - 20) / 4); ++all[band]; kept[band] += k ? 1u : 0u; }
            if (d >= 39 && k) {
                ++ring_kept;
                const std::uint32_t px = vg::record_x(r) * 256u / Fixture::kQuads, pz = vg::record_z(r) * 256u / Fixture::kQuads;
                const std::uint32_t dz = pz > f.eye_z ? pz - f.eye_z : f.eye_z - pz, d2 = px * px + dz * dz;
                ring_full += p.keep[std::min(vg::kKeepSteps - 1, d2 / p.step2)] + 1u >= vg::record_rank(r) + 26u ? 1u : 0u;
            }
        }
    double share[5];
    for (std::size_t i = 0; i < 5; ++i) share[i] = all[i] == 0 ? 0.0 : static_cast<double>(kept[i]) / all[i];
    std::printf("    kept share by 4 m band from 20 m: %.3f %.3f %.3f %.3f %.3f; past 39 m %u kept, %u of them at full size\n", share[0], share[1], share[2], share[3], share[4], ring_kept, ring_full);
    for (std::size_t i = 0; i < 5; ++i) JAGE_CHECK(all[i] > 100);
    for (std::size_t i = 1; i < 5; ++i) JAGE_CHECK(share[i] < share[i - 1]);
    JAGE_CHECK(share[0] > 0.15 && share[0] < 0.3 && share[4] < 0.05 && ring_full == 0);
}
#endif
