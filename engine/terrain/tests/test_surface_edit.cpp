#include <algorithm>

#include "edit_fixture.hpp"
#include "jage/terrain/live_quads.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/transform.hpp"

namespace tr = jage::terrain;
namespace sc = jage::scene;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {
jage::core::Sha256 paint_hash(const terrain_test::World& world) {
    jage::core::Sha256Stream hash;
    for (std::uint32_t z = 0; z < 2; ++z)
        for (std::uint32_t x = 0; x < 2; ++x) {
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(p::join(world.tile(x, z), sc::kPaintFile), bytes));
            hash.update(bytes);
        }
    return hash.finish();
}
sc::Document load(const std::string& directory) {
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(directory, issues) && issues.empty());
    return doc;
}
}

JAGE_TEST(surface_edit, paint_owns_every_quad_at_a_four_chunk_corner_and_dither_has_a_fixed_hash) {
    terrain_test::World world("terrain-paint-corner");
    const auto before = world.hash();
    tr::Stroke stroke;
    stroke.brush = tr::Brush::Paint; stroke.x = stroke.z = 8; stroke.radius = 16;
    stroke.layer = 0; stroke.falloff = tr::Falloff::Constant; stroke.seed = 123;
    const auto edit = world.apply(stroke);
    JAGE_CHECK(edit.tiles.size() == 4 && edit.changed == 12);
    JAGE_CHECK(paint_hash(world).hex() == "b86dd4a7a00983b5032edcb99b0e9586c27a9927405150ff508946433956f7b5");
    for (std::uint32_t z = 0; z < 2; ++z)
        for (std::uint32_t x = 0; x < 2; ++x) {
            const auto tile = world.read(x, z);
            JAGE_CHECK(std::count(tile.paint.begin(), tile.paint.end(), std::uint8_t{0}) == 3);
            for (std::uint32_t iz = 0; iz < 8; ++iz)
                for (std::uint32_t ix = 0; ix < 8; ++ix) {
                    const int dx = static_cast<int>(2 * (x * 8 + ix) + 1) - 16;
                    const int dz = static_cast<int>(2 * (z * 8 + iz) + 1) - 16;
                    JAGE_CHECK(tile.paint[iz * 8 + ix] == (dx * dx + dz * dz <= 16 ? 0 : 1));
                }
        }
    const auto after = world.hash();
    std::string error;
    JAGE_CHECK(tr::write_edit(edit, false, error) && world.hash() == before);
    JAGE_CHECK(tr::write_edit(edit, true, error) && world.hash() == after);
    JAGE_CHECK(tr::write_edit(edit, false, error));
    stroke.strength = 0.5f;
    const auto partial = world.apply(stroke);
    JAGE_CHECK(partial.changed == 12 && partial.tiles.size() == 4 && partial.tiles.front().layer == tr::EditLayer::Blend);
    JAGE_CHECK(world.read(0, 0).blend[63] == 255u << 8 && world.read(0, 0).paint[63] == 1);
    JAGE_CHECK(tr::write_edit(partial, false, error) && world.hash() == before);
    stroke.falloff = tr::Falloff::Linear; stroke.strength = 1;
    JAGE_CHECK(!tr::brush_quad(stroke, 6, 7, 8));
    JAGE_CHECK(tr::brush_quad(stroke, 8, 7, 8));
    stroke.layer = 2;
    tr::StrokeEdit refused;
    JAGE_CHECK(!tr::prepare_stroke(world.directory, world.terrain, world.grid, stroke, refused, error) && refused.tiles.empty() && world.hash() == before);
    stroke.layer = 0; stroke.strength = 1.1f;
    JAGE_CHECK(!tr::check_stroke(stroke, error));
    const std::string absent = p::join(world.tile(1, 1), sc::kPaintFile);
    JAGE_CHECK(p::remove_file(absent));
    const auto implicit = world.hash();
    stroke.layer = 1; stroke.strength = 1; stroke.x = stroke.z = 8.5; stroke.radius = 1; stroke.falloff = tr::Falloff::Constant;
    const auto materialised = world.apply(stroke);
    JAGE_CHECK(materialised.changed == 1 && p::exists(absent));
    const auto explicit_hash = world.hash();
    JAGE_CHECK(tr::write_edit(materialised, false, error) && world.hash() == implicit && !p::exists(absent));
    JAGE_CHECK(tr::write_edit(materialised, true, error) && world.hash() == explicit_hash);
}

JAGE_TEST(surface_edit, holes_cut_six_quads_on_each_side_and_restore_file_absence_exactly) {
    terrain_test::World world("terrain-hole-border");
    for (std::uint32_t z = 0; z < 2; ++z)
        for (std::uint32_t x = 0; x < 2; ++x) JAGE_CHECK(p::remove_file(p::join(world.tile(x, z), sc::kHolesFile)));
    const auto before = world.hash();
    tr::Stroke stroke;
    stroke.brush = tr::Brush::Hole; stroke.x = 8; stroke.z = 4; stroke.radius = 16; stroke.falloff = tr::Falloff::Constant;
    const auto cut = world.apply(stroke);
    JAGE_CHECK(cut.changed == 12 && cut.tiles.size() == 2);
    for (std::uint32_t x = 0; x < 2; ++x) {
        const auto tile = world.read(x, 0);
        JAGE_CHECK(std::count(tile.holes.begin(), tile.holes.end(), std::uint8_t{1}) == 6);
        JAGE_CHECK(world.read(x, 1).holes.empty());
    }
    const auto after = world.hash();
    std::string error;
    JAGE_CHECK(tr::write_edit(cut, false, error) && world.hash() == before);
    JAGE_CHECK(tr::write_edit(cut, true, error) && world.hash() == after);
    stroke.cut = false;
    const auto restored = world.apply(stroke);
    JAGE_CHECK(restored.changed == 12 && world.hash() == before);
    JAGE_CHECK(tr::write_edit(restored, false, error) && world.hash() == after);
    JAGE_CHECK(tr::write_edit(restored, true, error) && world.hash() == before);
    stroke.cut = true;
    const auto again = world.apply(stroke);
    std::vector<std::uint8_t> bytes;
    const auto path = p::join(world.tile(1, 0), sc::kHolesFile);
    JAGE_CHECK(p::read_file(path, bytes)); bytes.back() ^= 1;
    JAGE_CHECK(p::write_file(path, bytes));
    const auto corrupt = world.hash();
    JAGE_CHECK(!tr::write_edit(again, false, error) && error.find("changed outside this undo step") != std::string::npos && world.hash() == corrupt);
}

JAGE_TEST(surface_edit, palette_remaps_all_tiles_and_refuses_used_entries_with_counts) {
    terrain_test::World world("terrain-palette");
    auto doc = load(world.directory);
    const auto before = world.hash();
    std::string error;
    tr::PaletteEdit palette;
    tr::StrokeEdit edit;
    palette.action = tr::PaletteAction::Remove; palette.index = 1;
    JAGE_CHECK(!tr::prepare_palette(doc, palette, edit, error));
    JAGE_CHECK(error == "layer 1 is used by 256 quads in 4 tiles" && edit.files.empty() && world.hash() == before);
    palette.action = tr::PaletteAction::Reorder; palette.order = {1, 0};
    JAGE_CHECK(tr::prepare_palette(doc, palette, edit, error) && edit.changed == 256 && edit.tiles.size() == 4);
    JAGE_CHECK(tr::write_edit(edit, true, error));
    const auto after = world.hash();
    auto reordered = load(world.directory);
    JAGE_CHECK(reordered.terrain().layers == std::vector<std::string>({"rock", "grass"}));
    for (std::uint32_t z = 0; z < 2; ++z)
        for (std::uint32_t x = 0; x < 2; ++x) {
            const auto tile = world.read(x, z);
            JAGE_CHECK(std::count(tile.paint.begin(), tile.paint.end(), std::uint8_t{0}) == 64);
        }
    JAGE_CHECK(tr::write_edit(edit, false, error) && world.hash() == before);
    JAGE_CHECK(tr::write_edit(edit, true, error) && world.hash() == after);
    JAGE_CHECK(tr::write_edit(edit, false, error));
    palette.action = tr::PaletteAction::Remove; palette.index = 0;
    JAGE_CHECK(tr::prepare_palette(doc, palette, edit, error) && edit.changed == 256);
    JAGE_CHECK(tr::write_edit(edit, true, error));
    const auto removed = load(world.directory);
    JAGE_CHECK(removed.terrain().layers == std::vector<std::string>({"rock"}));
    JAGE_CHECK(tr::write_edit(edit, false, error) && world.hash() == before);
    palette.action = tr::PaletteAction::Add; palette.name = "sand";
    JAGE_CHECK(tr::prepare_palette(doc, palette, edit, error) && tr::write_edit(edit, true, error));
    JAGE_CHECK(load(world.directory).terrain().layers.size() == 3);
    JAGE_CHECK(tr::write_edit(edit, false, error) && world.hash() == before);
    palette.action = tr::PaletteAction::Rename; palette.index = 1; palette.name = "stone";
    JAGE_CHECK(tr::prepare_palette(doc, palette, edit, error) && tr::write_edit(edit, true, error));
    JAGE_CHECK(load(world.directory).terrain().layers[1] == "stone");
    JAGE_CHECK(tr::write_edit(edit, false, error) && world.hash() == before);
    auto full = doc.terrain(); full.layers.resize(255, "layer"); doc.set_terrain(full);
    palette.action = tr::PaletteAction::Add;
    JAGE_CHECK(!tr::prepare_palette(doc, palette, edit, error) && error == "the terrain palette already has 255 entries");
}

JAGE_TEST(surface_edit, the_palette_moves_second_layers_and_refuses_to_remove_one_a_border_uses) {
    terrain_test::World world("terrain-palette-soft");
    std::string error;
    tr::PaletteEdit palette;
    tr::StrokeEdit edit;
    palette.action = tr::PaletteAction::Add; palette.name = "sand";
    JAGE_CHECK(tr::prepare_palette(load(world.directory), palette, edit, error) && tr::write_edit(edit, true, error));
    // every quad of the fixture is rock (1); one goes over into grass (0), one into sand (2)
    std::vector<std::uint16_t> second(64, 0);
    second[9] = 0u | (120u << 8);
    second[20] = 2u | (40u << 8);
    JAGE_CHECK(p::write_file(p::join(world.tile(1, 0), std::string(sc::kBlendFile)), sc::blend_bytes(8, second)));
    const auto before = world.hash();
    const auto doc = load(world.directory);
    world.terrain = doc.terrain();
    palette.action = tr::PaletteAction::Remove; palette.index = 2;
    JAGE_CHECK(!tr::prepare_palette(doc, palette, edit, error) && error == "layer 2 is used by 1 quads in 1 tiles" && world.hash() == before);
    palette.action = tr::PaletteAction::Reorder; palette.order = {2, 0, 1};
    JAGE_CHECK(tr::prepare_palette(doc, palette, edit, error) && tr::write_edit(edit, true, error));
    const auto moved = world.read(1, 0);
    JAGE_CHECK(moved.paint[9] == 2 && moved.blend.size() == 64 && moved.blend[9] == (1u | (120u << 8)) && moved.blend[20] == (0u | (40u << 8)) && moved.blend[0] == 0);
    JAGE_CHECK(tr::write_edit(edit, false, error) && world.hash() == before);
    // without the border into grass the first layer goes, and what stands behind it moves up
    second[9] = 0;
    JAGE_CHECK(p::write_file(p::join(world.tile(1, 0), std::string(sc::kBlendFile)), sc::blend_bytes(8, second)));
    const auto free_of_grass = world.hash();
    palette.action = tr::PaletteAction::Remove; palette.index = 0;
    JAGE_CHECK(tr::prepare_palette(doc, palette, edit, error) && tr::write_edit(edit, true, error));
    const auto removed = world.read(1, 0);
    JAGE_CHECK(removed.paint[20] == 0 && removed.blend.size() == 64 && removed.blend[20] == (1u | (40u << 8)));
    JAGE_CHECK(tr::write_edit(edit, false, error) && world.hash() == free_of_grass);
}

// Bug: a drop wrote the defaults of missing fields into the dropped object and into every one below it
JAGE_TEST(ground_edit, a_drop_changes_the_height_of_the_dropped_object_alone) {
    terrain_test::World world("terrain-drop-text");
    const auto doc = load(world.directory);
    auto chunk = load(world.tile(0, 0));
    chunk.create("centre", {}, sc::LocalId{1}, sc::kFirstStableRef + 1);
    chunk.create("rim", sc::LocalId{1}, sc::LocalId{2}, sc::kFirstStableRef + 2);
    const auto at = [](double x, double y, double z) { return j::Value(j::Object{{"position", j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)})}}); };
    chunk.find(sc::LocalId{1})->components["Transform"] = at(-96, 30, 288);
    chunk.find(sc::LocalId{2})->components["Transform"] = at(16, 4, 0);
    JAGE_CHECK(chunk.save());
    const std::string file = p::join(world.tile(0, 0), "objects/" + sc::LocalId{1}.str() + ".json");
    std::string was, now, error;
    j::Value want;
    j::ParseError e;
    JAGE_CHECK(p::read_text(file, was) && was.find("rotation") == std::string::npos && j::parse(was, want, e));
    const tr::ObjectSelection selection[] = {{"000_000", sc::LocalId{1}}};
    tr::StrokeEdit dropped;
    JAGE_CHECK(tr::prepare_drop(doc, selection, dropped, error) && dropped.changed == 1 && dropped.files.size() == 1 && tr::write_edit(dropped, true, error));
    want.find("components")->set("Transform", at(-96, 10, 288));
    JAGE_CHECK(p::read_text(file, now) && now == j::write(want) + "\n");
    if (now != j::write(want) + "\n") std::printf("    %s\n", now.c_str());
    JAGE_CHECK(tr::write_edit(dropped, false, error) && p::read_text(file, now) && now == was);
}

JAGE_TEST(ground_edit, a_raised_disc_lists_two_of_three_entities_and_drop_is_one_exact_file_edit) {
    terrain_test::World world("terrain-ground");
    auto doc = load(world.directory), chunk = load(world.tile(0, 0));
    chunk.create("centre", {}, sc::LocalId{1}, sc::kFirstStableRef + 1);
    chunk.create("rim", sc::LocalId{1}, sc::LocalId{2}, sc::kFirstStableRef + 2);
    chunk.create("outside", {}, sc::LocalId{3}, sc::kFirstStableRef + 3);
    const auto transform = [&](sc::LocalId id, double x, double y, double z) {
        const auto result = sc::apply(chunk, sc::cmd_set_component(id, "Transform", j::Value(j::Object{{"position", j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)})}})));
        JAGE_CHECK(result.ok);
    };
    transform(sc::LocalId{1}, -96, 30, 288);
    transform(sc::LocalId{2}, 16, 4, 0);
    transform(sc::LocalId{3}, -72, 18, 288);
    JAGE_CHECK(chunk.save());
    const auto before = world.hash();
    tr::Stroke stroke;
    stroke.x = stroke.z = 4; stroke.radius = 16; stroke.strength = 2; stroke.falloff = tr::Falloff::Constant;
    tr::StrokeEdit raised;
    std::string error;
    JAGE_CHECK(tr::prepare_stroke(world.directory, world.terrain, world.grid, stroke, raised, error));
    tr::GroundBaseline baseline;
    JAGE_CHECK(tr::capture_ground(doc, raised, baseline, error) && baseline.size() == 1);
    JAGE_CHECK(tr::write_edit(raised, true, error));
    std::vector<tr::GroundObject> moved;
    JAGE_CHECK(tr::moved_objects(doc, baseline, 1, moved, error) && moved.size() == 2);
    if (moved.size() == 2) {
        JAGE_CHECK(moved[0].id == sc::LocalId{1} && moved[1].id == sc::LocalId{2});
        for (const auto& object : moved) JAGE_CHECK(object.chunk == "000_000" && object.had_ground && object.has_ground && object.before == 10 && object.after == 12);
    }
    JAGE_CHECK(tr::moved_objects(doc, baseline, 2, moved, error) && moved.empty());
    // the half for a job counts the root objects, and a cancel leaves no list
    tr::GroundCheck check;
    std::vector<std::uint64_t> counts;
    JAGE_CHECK(check.prepare(doc, baseline, 1, error) && check.run(moved, error, [&](std::uint64_t done, std::uint64_t total) { counts.push_back(done); return total == 2; }));
    JAGE_CHECK(moved.size() == 2 && !counts.empty() && counts.front() == 0 && counts.back() == 2);
    JAGE_CHECK(!check.run(moved, error, [](std::uint64_t done, std::uint64_t) { return done == 0; }) && error == "cancelled" && moved.empty());
    const auto sculpted = world.hash();
    const tr::ObjectSelection selection[] = {{"000_000", sc::LocalId{2}}, {"000_000", sc::LocalId{1}}};
    tr::StrokeEdit dropped;
    JAGE_CHECK(tr::prepare_drop(doc, selection, dropped, error) && dropped.changed == 2 && dropped.files.size() == 1);
    JAGE_CHECK(tr::write_edit(dropped, true, error));
    auto placed = load(world.tile(0, 0));
    JAGE_CHECK(sc::document_world_matrix(placed, sc::LocalId{1}).m[13] == 12);
    JAGE_CHECK(sc::document_world_matrix(placed, sc::LocalId{2}).m[13] == 12);
    JAGE_CHECK(sc::document_world_matrix(placed, sc::LocalId{3}).m[13] == 18);
    const auto after = world.hash();
    JAGE_CHECK(tr::write_edit(dropped, false, error) && world.hash() == sculpted);
    JAGE_CHECK(tr::write_edit(dropped, true, error) && world.hash() == after);
    JAGE_CHECK(tr::write_edit(dropped, false, error));
    JAGE_CHECK(tr::write_edit(raised, false, error) && world.hash() == before);
    JAGE_CHECK(tr::moved_objects(doc, baseline, 0, moved, error) && moved.empty());
    stroke.brush = tr::Brush::Hole; stroke.x = stroke.z = 4.5; stroke.radius = 1; stroke.strength = 1;
    const auto hole = world.apply(stroke);
    JAGE_CHECK(hole.changed == 1);
    JAGE_CHECK(tr::moved_objects(doc, baseline, 0, moved, error) && moved.size() == 1);
    if (!moved.empty()) JAGE_CHECK(moved[0].id == sc::LocalId{1} && moved[0].had_ground && !moved[0].has_ground);
    const auto cut = world.hash();
    JAGE_CHECK(!tr::prepare_drop(doc, selection, dropped, error) && dropped.files.empty() && world.hash() == cut);
}

JAGE_TEST(surface_edit, a_palette_remap_moves_the_texture_tables_entries_with_the_layers) {
    terrain_test::World world("terrain-palette-table");
    const std::string table = p::join(world.folder, "layers.json");
    const std::string text = R"({"compression":"bc7","layers":[{"index":0,"albedo":"grass.png"},{"index":1,"albedo":"rock.png"}]})";
    JAGE_CHECK(p::write_text(table, text));
    sc::Document doc;
    std::vector<sc::Issue> issues;
    std::string error, after;
    JAGE_CHECK(world.project.load_document("world", doc, issues, error));
    const auto root = world.project.resolved_root();
    const std::vector<std::string> tables{table};
    tr::PaletteEdit palette;
    palette.action = tr::PaletteAction::Reorder;
    palette.order = {1, 0};
    tr::StrokeEdit edit;
    JAGE_CHECK(tr::prepare_palette(doc, palette, edit, error, root.get(), tables) && tr::write_edit(edit, true, error, root.get()));
    jage::core::json::Value v;
    jage::core::json::ParseError pe;
    JAGE_CHECK(p::read_text(table, after) && jage::core::json::parse(after, v, pe));
    const auto& layers = v.find("layers")->as_array();
    JAGE_CHECK(layers.size() == 2 && layers[0].find("index")->as_int() == 1 && layers[0].find("albedo")->as_string() == "grass.png" && layers[1].find("index")->as_int() == 0);
    JAGE_CHECK(v.find("compression")->as_string() == "bc7");
    JAGE_CHECK(tr::write_edit(edit, false, error, root.get()) && p::read_text(table, after) && after == text);
}

JAGE_TEST(surface_edit, a_quad_stroke_of_many_dabs_is_the_same_files_as_its_dabs_one_after_another) {
    terrain_test::World held("terrain-live-quads"), single("terrain-live-quads-single");
    const auto before = held.hash();
    std::string error;
    for (const tr::Brush brush : {tr::Brush::Paint, tr::Brush::Hole}) {
        tr::LiveQuads live(held.directory, held.terrain, held.grid, held.project.resolved_root());
        tr::Stroke dab;
        dab.brush = brush; dab.radius = 16; dab.strength = 0.6f; dab.falloff = tr::Falloff::Linear; dab.seed = 5; dab.layer = 0;
        const bool paint = brush == tr::Brush::Paint;
        std::vector<float> heaviest(256, 0.0f);
        for (const double x : {4.0, 6.5, 9.0, 12.0}) {
            dab.x = x; dab.z = 8;
            JAGE_CHECK(live.add(dab, error));
            for (std::uint32_t i = 0; i < 256; ++i) heaviest[i] = std::max(heaviest[i], tr::quad_weight(dab, i % 16, i / 16, 8));
            if (!paint) (void)single.apply(dab);
        }
        if (paint) {
            tr::LiveQuads twin(single.directory, single.terrain, single.grid, single.project.resolved_root());
            for (const double x : {4.0, 6.5, 9.0, 12.0}) { dab.x = x; JAGE_CHECK(twin.add(dab, error)); }
            tr::StrokeEdit same;
            JAGE_CHECK(twin.finish(same, error));
            // both files come back with one undo
            JAGE_CHECK(tr::write_edit(same, true, error) && p::exists(p::join(single.tile(0, 0), sc::kBlendFile)) && tr::write_edit(same, false, error) && single.hash() == before);
            JAGE_CHECK(tr::write_edit(same, true, error));
        }
        // paint: each quad takes the heaviest dab over the ground before the stroke, so a slow drag keeps the falloff
        if (paint) {
            std::uint32_t soft = 0;
            for (std::uint32_t i = 0; i < 256; ++i) {
                const tr::QuadLayers want = tr::lay_over(tr::QuadLayers{1, 0}, 0, heaviest[i]);
                std::uint8_t q = 0;
                std::uint16_t b = 0;
                JAGE_CHECK(live.quad(i % 16, i / 16, q, error) && live.blend(i % 16, i / 16, b, error));
                JAGE_CHECK((q == want.first || q == tr::kCutQuad) && b == want.blend);
                soft += b != 0 ? 1u : 0u;
            }
            JAGE_CHECK(soft > 20);
        }
        tr::StrokeEdit edit;
        JAGE_CHECK(live.finish(edit, error) && edit.changed > 0 && edit.tiles.size() >= 4 && held.hash() != single.hash());
        // the live view reads every quad as the files will hold it
        const tr::GlobalRect dirty = live.take_dirty();
        JAGE_CHECK(!dirty.empty() && live.take_dirty().empty());
        std::uint32_t wrong = 0;
        for (std::uint32_t z = 0; z < 16; ++z)
            for (std::uint32_t x = 0; x < 16; ++x) {
                const tr::EditTile t = single.read(x / 8, z / 8);
                const std::size_t i = (z % 8) * 8 + x % 8;
                std::uint8_t q = 0;
                JAGE_CHECK(live.quad(x, z, q, error));
                wrong += q == (!t.holes.empty() && t.holes[i] != 0 ? tr::kCutQuad : t.paint[i]) ? 0u : 1u;
            }
        JAGE_CHECK(wrong == 0 && tr::write_edit(edit, true, error) && held.hash() == single.hash());
        // a cancelled stroke leaves nothing and shows the files again
        tr::LiveQuads cancelled(held.directory, held.terrain, held.grid, held.project.resolved_root());
        tr::StrokeEdit none;
        dab.x = 2; dab.strength = 1; dab.layer = 1; dab.cut = false;
        JAGE_CHECK(cancelled.add(dab, error));
        cancelled.reset();
        JAGE_CHECK(!cancelled.take_dirty().empty() && cancelled.finish(none, error) && none.tiles.empty());
        tr::Stroke other = dab;
        other.brush = brush == tr::Brush::Paint ? tr::Brush::Hole : tr::Brush::Paint;
        JAGE_CHECK(!cancelled.add(other, error) && error == "one stroke paints or cuts, not both");
    }
    JAGE_CHECK(held.hash() != before);
}

JAGE_TEST(surface_edit, a_layer_laid_over_a_quad_holds_its_weight_and_the_dominant_layer_stays_in_the_paint) {
    // over one layer: the share is the weight to half a step, and the paint turns over at one half
    for (std::uint32_t i = 0; i <= 100; ++i) {
        const float w = static_cast<float>(i) / 100.0f;
        const tr::QuadLayers q = tr::lay_over(tr::QuadLayers{1, 0}, 2, w);
        const float second = static_cast<float>(q.blend >> 8) / 510.0f, held = q.first == 2 ? 1.0f - second : (q.blend & 0xFFu) == 2 ? second : 0.0f;
        JAGE_CHECK(std::abs(held - w) <= 0.51f / 510.0f + 1e-6f);
        JAGE_CHECK(q.first == (w > 0.5f ? 2 : 1));
    }
    // a third layer over a border drops the weakest of the three
    const tr::QuadLayers border = tr::lay_over(tr::QuadLayers{1, 0}, 2, 0.3f), third = tr::lay_over(border, 3, 0.5f);
    JAGE_CHECK(third.first == 3 && (third.blend & 0xFFu) == 1);
    JAGE_CHECK(tr::lay_over(border, 3, 1.0f) == (tr::QuadLayers{3, 0}) && tr::lay_over(border, 1, 1.0f) == (tr::QuadLayers{1, 0}) && tr::lay_over(border, 3, 0.0f) == border);
}
