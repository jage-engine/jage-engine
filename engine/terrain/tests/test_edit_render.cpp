// Edited tiles drawn, and their physics ground (manual 42, "Paint, holes, palette and ground objects").
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/package.hpp"
#include "jage/terrain/edit.hpp"
#include "jage/terrain/live_quads.hpp"
#include "jage/terrain/render.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "../src/render_internal.hpp"

namespace tr = jage::terrain;
namespace sc = jage::scene;
namespace st = jage::streaming;
namespace p = jage::platform;

namespace {

// A world on disk of `count` x `count` tiles over 1024 m with one height a metre; `hilly`: the generator's heights, else flat at 10 m.
struct DiskWorld {
    jage::test::TempDir temp;
    sc::Project project;
    sc::WorldGrid grid;
    sc::WorldTerrain terrain;
    std::string directory;

    DiskWorld(const char* tag, std::uint32_t count, bool hilly) : temp(tag) {
        std::string error;
        JAGE_CHECK(sc::Project::create(temp.path(), "edited", error) && project.open(temp.path(), error));
        JAGE_CHECK(project.add_document("world", "world") && project.save(error) && project.scene_path("world", "", directory, error));
        grid.cell = 1024.0 / count;
        grid.count_x = grid.count_z = count;
        terrain.set = true;
        terrain.samples = 1024 / count + 1;
        terrain.quantum = 1.0 / 1024.0;
        terrain.layers = {"a", "b", "c", "d"};
        sc::Document doc;
        std::vector<sc::Issue> issues;
        doc.set_kind(sc::DocumentKind::World); doc.set_name("world"); doc.set_grid(grid); doc.set_terrain(terrain);
        JAGE_CHECK(doc.save(directory, issues, false));
        const std::uint32_t s = terrain.samples, q = s - 1;
        for (std::uint32_t z = 0; z < count; ++z)
            for (std::uint32_t x = 0; x < count; ++x) {
                const std::string dir = p::join(p::join(directory, "chunks"), grid.key_of(x, z));
                sc::Document chunk;
                chunk.set_kind(sc::DocumentKind::Chunk); chunk.set_name(grid.key_of(x, z));
                JAGE_CHECK(chunk.save(dir, issues, false));
                sc::HeightsHead h;
                h.samples = s; h.spacing = 1;
                h.corner[0] = x * grid.cell; h.corner[2] = z * grid.cell;
                h.stable = (std::uint64_t{1} << 40) + z * count + x;
                std::vector<float> heights(static_cast<std::size_t>(s) * s, 10.0f);
                if (hilly)
                    for (std::uint32_t j = 0; j < s; ++j)
                        for (std::uint32_t i = 0; i < s; ++i) heights[static_cast<std::size_t>(j) * s + i] = sc::synthetic_terrain_height(x * q + i, z * q + j, 1);
                JAGE_CHECK(p::write_file(p::join(dir, sc::kTerrainFile), sc::heights_bytes(h, heights)));
            }
    }
    tr::StrokeEdit apply(const tr::Stroke& stroke) const {
        tr::StrokeEdit edit;
        std::string error;
        const bool ok = tr::prepare_stroke(directory, terrain, grid, stroke, edit, error, project.resolved_root().get()) && tr::write_edit(edit, true, error, project.resolved_root().get());
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok);
        return edit;
    }
};

tr::Stroke disc(tr::Brush brush, double x, double z, float radius) {
    tr::Stroke s;
    s.brush = brush; s.x = x; s.z = z; s.radius = radius; s.falloff = tr::Falloff::Constant;
    return s;
}

// Rays straight down through the centres of the quads of the box of `half` quads around (cx, cz): true where the ground is hit.
std::vector<std::uint8_t> ground_hits(const DiskWorld& w, std::uint32_t cx, std::uint32_t cz, std::uint32_t half) {
    std::string error;
    st::PackResult packed;
    const bool ok = st::pack_world(w.project, "world", st::PackageTarget::Server, 0, packed, error);
    if (!ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok);
    const std::uint32_t chunks = w.grid.count_x * w.grid.count_z;
    std::vector<jage::physics::PreparedBlock> blocks(chunks);
    std::vector<std::vector<std::uint8_t>> bytes(chunks);
    jage::ecs::World world;
    JAGE_CHECK(jage::physics::reserve_static_blocks(world, chunks, 1, error));
    for (std::uint32_t k = 0; k < chunks; ++k) {
        st::ServerPackage pkg;
        bool saved = false;
        JAGE_CHECK(p::read_file(st::packed_package_path(w.project, "world", st::PackageTarget::Server, w.grid.key_of(k % w.grid.count_x, k / w.grid.count_x)), bytes[k]) &&
                   st::decode_server_package(bytes[k], pkg, error) && st::prepare_package_block(pkg, k, blocks[k], saved, error));
    }
    JAGE_CHECK(jage::physics::commit_static_blocks(world, blocks, error));
    std::vector<std::uint8_t> out;
    for (std::uint32_t z = cz - half; z < cz + half; ++z)
        for (std::uint32_t x = cx - half; x < cx + half; ++x) {
            jage::physics::Hit hit;
            out.push_back(jage::physics::raycast(world, jage::physics::Vec3{static_cast<float>(x) + 0.4f, 100.0f, static_cast<float>(z) + 0.6f}, jage::physics::Vec3{0, -1, 0}, 200.0f, hit) ? 1 : 0);
        }
    return out;
}
std::uint32_t misses(const std::vector<std::uint8_t>& hits) {
    std::uint32_t n = 0;
    for (const std::uint8_t h : hits) n += h == 0 ? 1u : 0u;
    return n;
}
}  // namespace

JAGE_TEST(edited_twin, strokes_over_a_four_chunk_corner_draw_as_the_same_strokes_on_one_tile) {
    auto dev = jage::test::create_native_device("terrain-edited-twin");
    if (!dev) return;
    DiskWorld four("terrain-edited-four", 2, true), one("terrain-edited-one", 1, true);
    // in the twin's view around the corner at (512, 512): two layers side by side over both borders, and a raised shoulder
    tr::Stroke paint = disc(tr::Brush::Paint, 512, 512, 90), second = disc(tr::Brush::Paint, 540, 470, 40), raise = disc(tr::Brush::Raise, 505, 520, 60);
    paint.layer = 1; second.layer = 3;
    raise.strength = 6; raise.falloff = tr::Falloff::Smooth;
    for (const tr::Stroke& s : {paint, second, raise}) {
        const tr::StrokeEdit a = four.apply(s), b = one.apply(s);
        JAGE_CHECK(a.changed == b.changed && a.changed > 0 && a.tiles.size() >= 2 && b.tiles.size() == 1);
    }
    std::string error;
    tr::WorldTiles split, whole;
    JAGE_CHECK(split.open(four.project, "world", error) && whole.open(one.project, "world", error));
    tr::TwinReport t;
    JAGE_CHECK(tr::compare_twin_tiles(*dev, split, whole, 640, 360, t, error, 4, 1000));
    std::printf("    edited corner: largest difference %u of 255, %llu bytes differ%s%s\n", t.max_difference, static_cast<unsigned long long>(t.differing), error.empty() ? "" : ": ", error.c_str());
    JAGE_CHECK(t.max_difference <= 1u);
    // the strokes are in the picture: the unedited world draws another one
    DiskWorld plain("terrain-edited-plain", 2, true);
    tr::WorldTiles before;
    tr::TwinReport control;
    JAGE_CHECK(before.open(plain.project, "world", error));
    JAGE_CHECK(tr::compare_twin_tiles(*dev, before, whole, 640, 360, control, error, 4, 1000) && control.max_difference > 20u);
}

JAGE_TEST(edited_hole, a_hole_cut_across_a_border_opens_the_picture_and_the_ground_in_both_tiles_and_undo_closes_both) {
    auto dev = jage::test::create_native_device("terrain-edited-hole");
    if (!dev) return;
    jage::physics::link_physics_components();
    DiskWorld w("terrain-edited-hole", 2, false);
    JAGE_CHECK(misses(ground_hits(w, 512, 200, 8)) == 0);
    const tr::StrokeEdit cut = w.apply(disc(tr::Brush::Hole, 512, 200, 4));
    JAGE_CHECK(cut.tiles.size() == 2 && cut.changed > 8);
    const std::vector<std::uint8_t> hits = ground_hits(w, 512, 200, 8);
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open(w.project, "world", error));
    // every ray agrees with the quad the picture draws: open where the surface map is cut, ground where it is not
    std::uint32_t wrong = 0, open = 0;
    for (std::uint32_t z = 0; z < 16; ++z)
        for (std::uint32_t x = 0; x < 16; ++x) {
            const std::uint32_t gx = 504 + x, gz = 192 + z;
            const std::vector<std::uint8_t>* quads = tiles.quads(gx / 512, gz / 512);
            JAGE_CHECK(quads != nullptr);
            if (quads == nullptr) return;
            const bool drawn_open = (*quads)[static_cast<std::size_t>(gz % 512) * 512 + gx % 512] == tr::kCutQuad;
            open += drawn_open ? 1u : 0u;
            wrong += drawn_open == (hits[static_cast<std::size_t>(z) * 16 + x] == 0) ? 0u : 1u;
        }
    std::printf("    %u quads cut over the border, %u rays disagree with the drawn surface\n", open, wrong);
    JAGE_CHECK(open == cut.changed && wrong == 0);
    for (std::uint32_t cx = 0; cx < 2; ++cx) {
        tr::HolesReport h;
        JAGE_CHECK(tr::check_holes(*dev, tiles, cx, 0, 256, h, error));
        std::printf("    tile %u: %u cut quads, forward %llu of %llu open, %llu elsewhere, prepass %llu of %llu%s%s\n", cx, h.cut_quads, static_cast<unsigned long long>(h.open), static_cast<unsigned long long>(h.footprint),
                    static_cast<unsigned long long>(h.open_outside), static_cast<unsigned long long>(h.prepass_open), static_cast<unsigned long long>(h.prepass_footprint), error.empty() ? "" : ": ", error.c_str());
        JAGE_CHECK(h.cut_quads > 0 && h.footprint > 0 && h.open == h.footprint && h.open_outside == 0 && h.prepass_open == h.prepass_footprint);
    }
    JAGE_CHECK(tr::write_edit(cut, false, error, w.project.resolved_root().get()));
    JAGE_CHECK(misses(ground_hits(w, 512, 200, 8)) == 0);
    tr::WorldTiles closed;
    JAGE_CHECK(closed.open(w.project, "world", error));
    for (std::uint32_t cx = 0; cx < 2; ++cx) {
        const std::vector<std::uint8_t>* quads = closed.quads(cx, 0);
        JAGE_CHECK(quads != nullptr && std::find(quads->begin(), quads->end(), tr::kCutQuad) == quads->end());
    }
}

JAGE_TEST(edited_twin, a_surface_map_updated_in_its_slot_draws_as_a_tile_added_with_it) {
    auto dev = jage::test::create_native_device("terrain-surface-update");
    if (!dev) return;
    namespace rn = jage::renderer;
    DiskWorld w("terrain-surface-update", 2, true);
    std::string error;
    tr::WorldTiles before;
    JAGE_CHECK(before.open(w.project, "world", error));
    std::vector<tr::RenderTile> plain(4), edited(4);
    for (std::uint32_t k = 0; k < 4; ++k) JAGE_CHECK(before.bake(k % 2, k / 2, plain[k], error));
    tr::Stroke paint = disc(tr::Brush::Paint, 512, 512, 90), hole = disc(tr::Brush::Hole, 520, 470, 12);
    paint.layer = 2;
    (void)w.apply(paint);
    (void)w.apply(hole);
    tr::WorldTiles after;
    JAGE_CHECK(after.open(w.project, "world", error));
    for (std::uint32_t k = 0; k < 4; ++k) JAGE_CHECK(after.bake(k % 2, k / 2, edited[k], error));
    // frames of one renderer: the tiles it starts with, then each step's whole surface maps written into the slots
    const auto frames = [&](const std::vector<tr::RenderTile>& first, const std::vector<const std::vector<tr::RenderTile>*>& steps) {
        std::vector<std::vector<std::uint8_t>> out;
        rn::Renderer rnd(*dev);
        tr::TerrainMaterial m;
        m.layers = tr::synthetic_layers(4, 64);
        JAGE_CHECK(rnd.init(error));
        std::unique_ptr<tr::TerrainRenderer> t = tr::TerrainRenderer::create(rnd, w.terrain, w.grid, 4, m, error);
        JAGE_CHECK(t != nullptr);
        if (t == nullptr) return out;
        for (const tr::RenderTile& tile : first) { tr::RenderTile copy = tile; JAGE_CHECK(t->add(std::move(copy), error)); }
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, jage::schema::Color{0.35f, 0.45f, 0.6f, 1}, 40.0f, 3000.0f);
        tr::detail::aim(stage, {380, 190, 390}, {530, 20, 490});
        rn::RenderSettings s = tr::detail::check_settings(640, 360);
        const auto draw = [&] {
            std::vector<std::uint8_t> px;
            for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
            out.push_back(std::move(px));
        };
        draw();
        for (const std::vector<tr::RenderTile>* step : steps) {
            for (const tr::RenderTile& tile : *step) JAGE_CHECK(t->update_surface(tile.cx, tile.cz, tr::TileRect{380, 380, 512, 512}, tile.surface, error) && t->update_surface(tile.cx, tile.cz, tr::TileRect{-1, -1, 120, 512}, tile.surface, error) &&
                                                                        t->update_surface(tile.cx, tile.cz, tr::TileRect{121, -1, 512, 379}, tile.surface, error) && t->update_surface(tile.cx, tile.cz, tr::TileRect{121, 380, 379, 512}, tile.surface, error));
            draw();
        }
        return out;
    };
    const auto updated = frames(plain, {&edited, &plain}), fresh = frames(edited, {});
    JAGE_CHECK(updated.size() == 3 && fresh.size() == 1);
    if (updated.size() != 3 || fresh.size() != 1) return;
    std::size_t differ = 0, changed = 0;
    for (std::size_t i = 0; i < fresh[0].size() && i < updated[1].size(); ++i) { differ += fresh[0][i] != updated[1][i] ? 1u : 0u; changed += updated[0][i] != updated[1][i] ? 1u : 0u; }
    std::printf("    surface maps written in place: %zu bytes differ from the tiles added edited, %zu changed, gpu errors %llu\n", differ, changed, static_cast<unsigned long long>(dev->gpu_errors()));
    JAGE_CHECK(differ == 0 && changed > 10000 && updated[2] == updated[0] && dev->gpu_errors() == 0);
}
