#include <array>

#include "edit_fixture.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/terrain/region.hpp"
#include "jage/spline/spline.hpp"
#include "spline_tool.hpp"
#include "jage/spline/terrain.hpp"
#include "jage/vegetation/vegetation.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace tr = jage::terrain;

namespace {
j::Value parse(std::string_view text) {
    j::Value value;
    j::ParseError error;
    JAGE_CHECK(j::parse(text, value, error));
    return value;
}
void open(ed::Session& session, const terrain_test::World& world) {
    session.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(session.open_project(world.folder, error));
    JAGE_CHECK(session.open_scene("world", error) != nullptr);
}
std::size_t changed_chunks(ed::Session& session, const char* command) {
    const auto result = session.run(command);
    JAGE_CHECK(result.ok);
    const auto* terrain = result.value.find("terrain");
    JAGE_CHECK(terrain != nullptr);
    if (terrain == nullptr) return 0;
    for (const auto& chunk : terrain->as_array()) {
        const auto* layers = chunk.find("layers");
        JAGE_CHECK(layers != nullptr && j::write_line(*layers) == "[\"sculpt\"]\n");
    }
    return terrain->as_array().size();
}
}

JAGE_TEST(terrain_regions, corridor_at_four_chunk_corner_is_one_undo_and_the_overview_tracks_save_undo_and_redo) {
    terrain_test::World world("editor-terrain-corridor");
    ed::Session session;
    open(session, world);
    std::string error;
    JAGE_CHECK(session.run("spline.add", parse(R"({"id":"aaaaba","stable":"0000000000000042","position":[-64,20,320],"points":[[-32,0,-32],[32,0,32]]})")).ok);
    JAGE_CHECK(session.save_all(error));
    const auto before = world.hash();
    const auto edits = session.edit_count();
    const auto args = parse(R"({"id":"aaaaba","terrain":true,"width":16,"shoulder":8,"step":4})");
    const auto result = session.run("spline.corridor.apply", args);
    JAGE_CHECK(result.ok && session.edit_count() == edits + 1);
    const auto after = world.hash();
    JAGE_CHECK(after != before && world.read(1, 1).heights[0] == 20);
    JAGE_CHECK(changed_chunks(session, "terrain.changes") == 4 && changed_chunks(session, "scene.diff") == 4);
    tr::ValidateReport report;
    JAGE_CHECK(tr::validate_world(world.project, "world", 1, report, error));
    JAGE_CHECK(report.ok() && report.borders_equal == 4 && report.corners_equal == 1 && report.samples_differing == 0);
    const auto undone = session.undo();
    JAGE_CHECK(undone.ok && undone.warning.empty() && world.hash() == before);
    JAGE_CHECK(session.active()->doc->find(jage::scene::LocalId::parse("aaaaba"))->components.count("SplineCorridor") == 0);
    JAGE_CHECK(changed_chunks(session, "terrain.changes") == 0);
    const auto redone = session.redo();
    JAGE_CHECK(redone.ok && redone.warning.empty() && world.hash() == after);
    JAGE_CHECK(session.run("spline.corridor.apply", args).ok && world.hash() == after);
    JAGE_CHECK(session.edit_count() == edits + 3);
    JAGE_CHECK(session.save_all(error) && changed_chunks(session, "scene.diff") == 0);
    JAGE_CHECK(session.undo().ok && changed_chunks(session, "terrain.changes") == 4);
    JAGE_CHECK(session.redo().ok && changed_chunks(session, "terrain.changes") == 0);
    const auto saved = world.hash();
    JAGE_CHECK(!session.run("terrain.region.import", parse(R"({"path":"missing.r16","format":"raw"})")).ok && world.hash() == saved);
}

namespace {
std::vector<float> heights_of(const terrain_test::World& world) {
    tr::Stamp all;
    std::string error;
    JAGE_CHECK(tr::read_region(world.directory, world.terrain, world.grid, {0, 0, 65, 65}, all, error));
    return all.heights;
}
float worst_off(const std::vector<float>& a, const std::vector<float>& b) {
    float w = a.size() == b.size() ? 0.0f : 1e30f;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) w = std::max(w, std::fabs(a[i] - b[i]));
    return w;
}
}  // namespace

// A corridor keeps the ground it replaced: a river moved sideways leaves its old bed at the original heights, and deleting it gives all back.
JAGE_TEST(terrain_regions, a_corridor_moved_sideways_gives_its_old_bed_back_and_deleting_it_restores_the_ground) {
    terrain_test::World world("editor-terrain-corridor-base", 33, 2);
    ed::Session session;
    open(session, world);
    const std::vector<float> original = heights_of(world);
    JAGE_CHECK(session.run("spline.add", parse(R"({"id":"aaaaba","stable":"0000000000000043","points":[[-100,16,290],[-60,16,300],[-20,16,290]]})")).ok);
    const auto apply = parse(R"({"id":"aaaaba","terrain":true,"width":8,"shoulder":6,"step":1})");
    JAGE_CHECK(session.run("spline.corridor.apply", apply).ok);
    const std::vector<float> first = heights_of(world);
    const std::string ground = p::join(world.directory, "corridors.base");
    std::vector<std::uint8_t> bytes, again;
    JAGE_CHECK(first != original && p::read_file(ground, bytes) && !bytes.empty());
    // applying again changes nothing: no step, the same bytes
    const auto edits = session.edit_count();
    JAGE_CHECK(session.run("spline.corridor.apply", apply).ok && session.edit_count() == edits && heights_of(world) == first && p::read_file(ground, again) && again == bytes);
    // 40 m sideways: the ground follows in the same step
    JAGE_CHECK(session.run("spline.point.move", parse(R"({"id":"aaaaba","indices":[0,1,2],"positions":[[-100,16,330],[-60,16,340],[-20,16,330]]})")).ok);
    const std::vector<float> second = heights_of(world);
    const jage::spline::Vec3d pts[] = {{-100, 16, 330}, {-60, 16, 340}, {-20, 16, 330}};
    const jage::spline::Curve curve = jage::spline::Curve::build(pts, false, 0.5, 32);
    float worst = 0;
    std::size_t old_bed = 0, new_bed = 0;
    for (std::uint32_t z = 0; z < 65; ++z)
        for (std::uint32_t x = 0; x < 65; ++x) {
            const double wx = -128.0 + 2.0 * x, wz = 256.0 + 2.0 * z;
            double near = 1e300;
            for (double d = 0; d <= curve.length(); d += 0.5) { const auto q = curve.evaluate(d).position; near = std::min(near, std::hypot(q.x - wx, q.z - wz)); }
            const std::size_t i = std::size_t{z} * 65 + x;
            if (near <= 3.5) { ++new_bed; JAGE_CHECK(std::fabs(second[i] - 16.0f) < 1e-3f); continue; }
            if (near < 13) continue;
            if (first[i] != original[i]) ++old_bed;
            worst = std::max(worst, std::fabs(second[i] - original[i]));
        }
    std::printf("    %zu samples of the old bed and shoulders back, worst %.7f m from the original; %zu samples on the new bed\n", old_bed, static_cast<double>(worst), new_bed);
    JAGE_CHECK(old_bed > 100 && new_bed > 20 && worst == 0);
    JAGE_CHECK(session.undo().ok && heights_of(world) == first && session.redo().ok && heights_of(world) == second);
    // deleting the spline gives the whole ground back and drops the file, in one undo step
    JAGE_CHECK(session.run("entity.delete", parse(R"({"ids":["aaaaba"]})")).ok);
    JAGE_CHECK(worst_off(heights_of(world), original) == 0 && !p::exists(ground));
    JAGE_CHECK(session.undo().ok && heights_of(world) == second && p::exists(ground) && session.active()->doc->find(jage::scene::LocalId::parse("aaaaba")) != nullptr);
    // removing the corridor, or the Spline, gives it back too; spline.corridor.restore by itself keeps the corridor and clears its world
    JAGE_CHECK(session.run("component.remove", parse(R"({"id":"aaaaba","type":"SplineCorridor"})")).ok && worst_off(heights_of(world), original) == 0 && !p::exists(ground));
    JAGE_CHECK(session.undo().ok && heights_of(world) == second);
    JAGE_CHECK(session.run("component.remove", parse(R"({"id":"aaaaba","type":"Spline"})")).ok && worst_off(heights_of(world), original) == 0);
    JAGE_CHECK(session.undo().ok && heights_of(world) == second);
    JAGE_CHECK(session.run("spline.corridor.restore", parse(R"({"id":"aaaaba"})")).ok && worst_off(heights_of(world), original) == 0);
    const auto* kept = session.active()->doc->find(jage::scene::LocalId::parse("aaaaba"))->components.at("SplineCorridor").find("world");
    JAGE_CHECK(kept != nullptr && kept->as_string().empty());
    JAGE_CHECK(session.undo().ok && heights_of(world) == second);
    // a duplicate has its own stable id: applying it leaves the original's ground alone, deleting it gives back only its own
    JAGE_CHECK(session.run("spline.add", parse(R"({"id":"aaaabb","stable":"0000000000000044","points":[[-100,16,290],[-60,16,300],[-20,16,290]]})")).ok);
    JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaabb","terrain":true,"width":8,"shoulder":6,"step":1})")).ok);
    JAGE_CHECK(session.run("entity.delete", parse(R"({"ids":["aaaabb"]})")).ok && heights_of(world) == second);
}

// Two corridors that cross: each is clamped in the order of its first application, and deleting both in either order gives the original.
JAGE_TEST(terrain_regions, crossing_corridors_deleted_in_either_order_give_the_original_ground_back) {
    for (int order = 0; order < 2; ++order) {
        terrain_test::World world(order == 0 ? "editor-terrain-crossing-ab" : "editor-terrain-crossing-ba", 33, 2);
        ed::Session session;
        open(session, world);
        const std::vector<float> original = heights_of(world);
        JAGE_CHECK(session.run("spline.add", parse(R"({"id":"aaaaca","stable":"00000000000000a1","points":[[-110,10,320],[-20,10,320]]})")).ok);
        JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaca","terrain":true,"width":6,"shoulder":4,"step":1,"mode":"Carve","depth":2})")).ok);
        JAGE_CHECK(session.run("spline.add", parse(R"({"id":"aaaacb","stable":"00000000000000b2","points":[[-64,10,270],[-64,10,370]]})")).ok);
        JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaacb","terrain":true,"width":8,"shoulder":4,"step":1,"mode":"Carve","depth":5})")).ok);
        const auto at = [&](double x, double z) { const std::vector<float> h = heights_of(world); return h[static_cast<std::size_t>((z - 256) / 2) * 65 + static_cast<std::size_t>((x + 128) / 2)]; };
        JAGE_CHECK(at(-64, 320) == 5.0f && at(-90, 320) == 8.0f && at(-64, 290) == 5.0f);
        const char* first = order == 0 ? R"({"ids":["aaaaca"]})" : R"({"ids":["aaaacb"]})";
        const char* second = order == 0 ? R"({"ids":["aaaacb"]})" : R"({"ids":["aaaaca"]})";
        JAGE_CHECK(session.run("entity.delete", parse(first)).ok);
        // the other one's bed stands in the crossing
        JAGE_CHECK(order == 0 ? (at(-64, 320) == 5.0f && at(-90, 320) == 10.0f) : (at(-64, 320) == 8.0f && at(-64, 290) == 10.0f));
        JAGE_CHECK(session.run("entity.delete", parse(second)).ok);
        std::printf("    order %d: worst %.7f m from the original after both deletes\n", order, static_cast<double>(worst_off(heights_of(world), original)));
        JAGE_CHECK(worst_off(heights_of(world), original) == 0 && !p::exists(p::join(world.directory, "corridors.base")));
    }
}

// A delete that cannot give the ground back is refused and changes nothing: with the world closed, and when a later corridor refuses.
JAGE_TEST(terrain_regions, a_delete_that_cannot_give_the_ground_back_is_refused_and_changes_nothing) {
    terrain_test::World world("editor-terrain-corridor-refuse", 33, 2);
    ed::Session session;
    open(session, world);
    JAGE_CHECK(session.run("spline.add", parse(R"({"id":"aaaada","stable":"00000000000000c1","points":[[-110,12,300],[-20,12,300]]})")).ok);
    JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaada","terrain":true,"width":6,"shoulder":4,"step":1})")).ok);
    JAGE_CHECK(session.run("spline.add", parse(R"({"id":"aaaadb","stable":"00000000000000c2","points":[[-110,12,350],[-20,12,350]]})")).ok);
    JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaadb","terrain":true,"width":6,"shoulder":4,"step":1})")).ok);
    // the ground the second one keeps changed outside the editor (the world's file, or the corridor's own where an editor kept one per
    // corridor): the delete of both refuses, and nothing changes, the first one's ground included
    const std::string ground = p::join(world.directory, "corridors.base"), own = p::join(p::join(world.directory, "corridors"), "00000000000000c2.base");
    const std::string kept_file = p::exists(ground) ? ground : own;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(kept_file, bytes));
    const std::vector<float> before = heights_of(world);
    const auto edits = session.edit_count();
    std::vector<std::uint8_t> broken = bytes;
    broken.resize(broken.size() - 4);
    JAGE_CHECK(p::write_file(kept_file, broken));
    const auto refused = session.run("entity.delete", parse(R"({"ids":["aaaadb","aaaada"]})"));
    std::printf("    refused: %s\n", refused.error.c_str());
    JAGE_CHECK(!refused.ok && session.edit_count() == edits && session.active()->doc->find(jage::scene::LocalId::parse("aaaada")) != nullptr);
    JAGE_CHECK(heights_of(world) == before);
    JAGE_CHECK(p::write_file(kept_file, bytes));
    const auto hash = world.hash();
    // the world as the corridor names it is not the one open: refused, nothing changes
    const auto renamed = session.run("property.set", parse(R"({"id":"aaaada","type":"SplineCorridor","field":"world","value":"elsewhere"})"));
    JAGE_CHECK(renamed.ok);
    const auto closed = session.run("entity.delete", parse(R"({"ids":["aaaada"]})"));
    std::printf("    refused: %s\n", closed.error.c_str());
    JAGE_CHECK(!closed.ok && closed.error.find("elsewhere") != std::string::npos && world.hash() == hash && session.active()->doc->find(jage::scene::LocalId::parse("aaaada")) != nullptr);
}

namespace {
std::uint32_t word(const std::vector<std::uint8_t>& b, std::size_t at) { std::uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= std::uint32_t{b[at + static_cast<std::size_t>(i)]} << (8 * i); return v; }
void put_word(std::vector<std::uint8_t>& b, std::uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
constexpr std::size_t kEntry = 28;  // of a corridor in version 3; version 1 has no word on the adoption
// The ground file as an editor that wrote version 1 left it: only the samples a corridor changed, each with the height below.
std::vector<std::uint8_t> version_1(const std::vector<std::uint8_t>& b) {
    if (word(b, 4) == 1) return b;
    const std::size_t head = 12 + std::size_t{word(b, 8)} * kEntry, rows = word(b, head);
    std::vector<std::uint8_t> out(b.begin(), b.begin() + 12), samples;
    for (std::size_t at = 12; at < head; at += kEntry) out.insert(out.end(), b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + 24));
    out[4] = 1;
    std::size_t heights = head + 4 + rows * 12;
    std::uint32_t n = 0;
    for (std::size_t r = 0; r < rows; ++r)
        for (std::uint32_t k = 0; k < word(b, head + 12 + r * 12); ++k, heights += 8) {
            if (word(b, heights) == word(b, heights + 4)) continue;
            put_word(samples, word(b, head + 4 + r * 12) + k); put_word(samples, word(b, head + 8 + r * 12)); put_word(samples, word(b, heights));
            ++n;
        }
    put_word(out, n);
    out.insert(out.end(), samples.begin(), samples.end());
    return out;
}
constexpr std::size_t kInBed = 22 * 65 + 34, kInShoulder = 26 * 65 + 34;  // samples at (-60, 300) and (-60, 308)
void river_with_strokes(ed::Session& session) {
    JAGE_CHECK(session.run("spline.add", parse(R"({"id":"aaaaba","stable":"0000000000000043","points":[[-100,16,290],[-60,16,300],[-20,16,290]]})")).ok);
    JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true,"width":8,"shoulder":6,"step":1})")).ok);
    JAGE_CHECK(session.run("terrain.raise", parse(R"({"x":34,"z":22,"radius":1.5,"strength":2,"falloff":"constant"})")).ok);
    JAGE_CHECK(session.run("terrain.raise", parse(R"({"x":34,"z":26,"radius":1.5,"strength":40,"falloff":"constant"})")).ok);
}
}  // namespace

// The corridor is a layer below the strokes: it is built again, moved and deleted, and a stroke made in its band stays, one undo step each.
JAGE_TEST(terrain_regions, strokes_in_a_corridors_band_stay_on_top_when_it_is_built_again_moved_and_deleted) {
    terrain_test::World world("editor-terrain-corridor-strokes", 33, 2);
    ed::Session session;
    open(session, world);
    const std::vector<float> original = heights_of(world);
    river_with_strokes(session);
    const std::vector<float> stroked = heights_of(world);
    JAGE_CHECK(stroked[kInBed] == 18 && stroked[kInShoulder] == 50);
    auto edits = session.edit_count();
    JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true,"width":8,"shoulder":6,"step":1})")).ok);
    JAGE_CHECK(session.edit_count() == edits && heights_of(world) == stroked);
    // deeper: the bed goes down and the stroke with it
    JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true,"mode":"Raise","depth":1})")).ok && session.edit_count() == edits + 1);
    JAGE_CHECK(heights_of(world)[kInBed] == 19 && session.undo().ok && heights_of(world) == stroked);
    // aside: the old bed is the ground as it was with the strokes on it
    JAGE_CHECK(session.run("spline.point.move", parse(R"({"id":"aaaaba","indices":[0,1,2],"positions":[[-100,16,350],[-60,16,360],[-20,16,350]]})")).ok);
    const std::vector<float> aside = heights_of(world);
    edits = session.edit_count();
    JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true})")).ok && session.edit_count() == edits && heights_of(world) == aside);
    std::vector<float> expected = original;
    expected[kInBed] = 12;
    expected[kInShoulder] = 50;
    JAGE_CHECK(aside[kInBed] == 12 && aside[kInShoulder] == 50 && aside[20 * 65 + 24] == original[20 * 65 + 24] && aside != original);
    JAGE_CHECK(session.undo().ok && heights_of(world) == stroked);
    JAGE_CHECK(session.run("entity.delete", parse(R"({"ids":["aaaaba"]})")).ok && heights_of(world) == expected);
    JAGE_CHECK(session.undo().ok && heights_of(world) == stroked);
    // the strokes go only when the person says so
    JAGE_CHECK(!session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true,"strokes":"maybe"})")).ok && heights_of(world) == stroked);
    JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true,"strokes":"drop"})")).ok);
    JAGE_CHECK(heights_of(world)[kInBed] == 16 && heights_of(world)[kInShoulder] == original[kInShoulder]);
}

// The corridor's numbers at a control point: the ground between its neighbours follows in the same step, and the lists go along when points come and go.
JAGE_TEST(terrain_regions, a_corridor_edit_at_a_point_moves_its_ground_in_one_step_and_the_lists_follow_the_points) {
    terrain_test::World world("editor-terrain-corridor-points", 33, 2);
    ed::Session session;
    open(session, world);
    JAGE_CHECK(session.run("spline.add", parse(R"({"id":"aaaaba","stable":"0000000000000043","points":[[-100,16,290],[-60,16,300],[-20,16,290]]})")).ok);
    JAGE_CHECK(!session.run("spline.corridor.point", parse(R"({"id":"aaaaba","index":1,"depth":2})")).ok);
    JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true,"width":8,"shoulder":6,"step":1,"mode":"Carve"})")).ok);
    const std::vector<float> before = heights_of(world);
    const auto edits = session.undo_mark();
    const auto deeper = session.run("spline.corridor.point", parse(R"({"id":"aaaaba","index":1,"depth":3,"width":12})"));
    std::printf("    %s\n", deeper.ok ? j::write(deeper.value).substr(0, 200).c_str() : deeper.error.c_str());
    JAGE_CHECK(deeper.ok && session.undo_mark() == edits + 1);
    const std::vector<float> after = heights_of(world);
    JAGE_CHECK(before[kInBed] == 16 && after[kInBed] == 13);
    JAGE_CHECK(session.run("spline.corridor.point", parse(R"({"id":"aaaaba","index":1,"depth":9})")).ok && heights_of(world)[kInBed] == 7);
    JAGE_CHECK(session.undo().ok && session.undo().ok && heights_of(world) == before);
    JAGE_CHECK(session.redo().ok && session.run("spline.point.add", parse(R"({"id":"aaaaba","distance":20})")).ok);
    const auto info = session.run("spline.corridor.point", parse(R"({"id":"aaaaba","index":0,"lean":0.5})"));
    JAGE_CHECK(info.ok && info.value.find("leans")->as_array().size() == 4);
    JAGE_CHECK(session.run("spline.point.remove", parse(R"({"id":"aaaaba","index":1})")).ok);
    const auto back = session.run("spline.corridor.point", parse(R"({"id":"aaaaba","index":2,"depth":1})"));
    JAGE_CHECK(back.ok && back.value.find("depths")->as_array().size() == 3 && back.value.find("depths")->as_array()[1].as_double() == 3);
    JAGE_CHECK(!session.run("spline.corridor.point", parse(R"({"id":"aaaaba","index":1,"bowl":2})")).ok);
}

// A side river joins the main one: one water height, no ridge of its bed in the main bed, and moving the main river takes the end along.
JAGE_TEST(terrain_regions, a_side_river_joins_the_main_one_at_one_height_and_follows_it_in_one_step) {
    terrain_test::World world("editor-terrain-join", 33, 2);
    ed::Session session;
    open(session, world);
    const auto run = [&](const char* name, const char* args) { const auto r = session.run(name, parse(args)); if (!r.ok) std::printf("    %s: %s\n", name, r.error.c_str()); JAGE_CHECK(r.ok); return r; };
    const auto at = [&](double x, double z) { return heights_of(world)[static_cast<std::size_t>((z - 256) / 2) * 65 + static_cast<std::size_t>((x + 128) / 2)]; };
    const auto vector = [&](const char* field) { const j::Value* v = session.active()->doc->find(jage::scene::LocalId::parse("aaaadb"))->components.at("SplineMouth").find(field); return std::array<double, 3>{v->as_array()[0].as_double(), v->as_array()[1].as_double(), v->as_array()[2].as_double()}; };
    // the side river's ground first, so that the order of application is the wrong one
    run("spline.add", R"({"id":"aaaadb","stable":"00000000a00000c2","points":[[-118,9.6,320],[-96,9.4,320],[-72,9.2,320]]})");
    run("spline.sweep", R"({"id":"aaaadb","preset":"river","widths":[6,6,6]})");
    run("spline.corridor.apply", R"({"id":"aaaadb","terrain":true,"width":0,"shoulder":6,"step":1,"mode":"Carve","depth":1})");
    run("spline.add", R"({"id":"aaaada","stable":"00000000a00000c1","points":[[-64,9,262],[-64,9,320],[-64,9,378]]})");
    run("spline.sweep", R"({"id":"aaaada","preset":"river","widths":[12,12,12]})");
    run("spline.corridor.apply", R"({"id":"aaaada","terrain":true,"width":0,"shoulder":6,"step":1,"mode":"Carve","depth":3})");
    run("component.add", R"({"id":"aaaada","type":"Water","value":{"kind":"River"}})");
    const std::vector<float> apart = heights_of(world);
    auto edits = session.undo_mark();
    const auto joined = run("spline.mouth", R"({"id":"aaaadb"})");
    std::printf("    %s\n", j::write(joined.value).c_str());
    JAGE_CHECK(session.undo_mark() == edits + 1);
    const auto told = run("spline.info", R"({"id":"aaaadb"})");
    const j::Value* mouth = told.value.find("mouth");
    JAGE_CHECK(mouth != nullptr && mouth->find("kind")->as_string() == "River" && mouth->find("found")->as_bool() && std::fabs(mouth->find("level")->as_double() - 9) < 1e-3);
    const auto end = vector("end");
    JAGE_CHECK(std::fabs(end[0] + 70) < 1e-3 && std::fabs(end[1] - 9) < 1e-3 && std::fabs(end[2] - 320) < 1e-2);
    // the main bed goes through, and the way in lies under the common water all along
    JAGE_CHECK(at(-64, 320) == 6 && at(-64, 300) == 6 && at(-72, 320) < 9 && at(-70, 320) < 9 && at(-68, 320) < 9);
    // the main river moved: the side river ends on its new edge, with its ground, in the same step
    edits = session.undo_mark();
    const std::vector<float> together = heights_of(world);
    run("spline.point.move", R"({"id":"aaaada","indices":[0,1,2],"delta":[8,-0.5,0]})");
    const auto moved = vector("end");
    JAGE_CHECK(session.undo_mark() == edits + 1 && std::fabs(moved[0] + 62) < 1e-3 && std::fabs(moved[1] - 8.5) < 1e-3);
    JAGE_CHECK(at(-56, 320) == 5.5f && at(-64, 320) < 8.5f);
    JAGE_CHECK(session.undo().ok && heights_of(world) == together && std::fabs(vector("end")[0] + 70) < 1e-3);
    JAGE_CHECK(session.undo().ok && heights_of(world) == apart);
    // refused by name: itself, no water, two rivers into each other
    JAGE_CHECK(!session.run("spline.mouth", parse(R"({"id":"aaaadb","into":"aaaadb"})")).ok && session.redo().ok && !session.run("spline.mouth", parse(R"({"id":"aaaada","into":"aaaadb"})")).ok);
    JAGE_CHECK(session.run("spline.mouth", parse(R"({"id":"aaaadb","into":"none"})")).ok && !session.active()->doc->find(jage::scene::LocalId::parse("aaaadb"))->components.contains("SplineMouth"));
}
// A brook into a stream into a river: moving the river takes both ends along in its one step, and the river cannot end in the brook.
JAGE_TEST(terrain_regions, rivers_in_a_row_follow_in_one_step_and_never_end_in_a_ring) {
    terrain_test::World world("editor-terrain-row", 33, 2);
    ed::Session session;
    open(session, world);
    const auto run = [&](const char* name, const char* args) { const auto r = session.run(name, parse(args)); if (!r.ok) std::printf("    %s: %s\n", name, r.error.c_str()); JAGE_CHECK(r.ok); return r; };
    const auto level = [&](const char* id) { return session.active()->doc->find(jage::scene::LocalId::parse(id))->components.at("SplineMouth").find("level")->as_double(); };
    run("spline.add", R"({"id":"aaaadc","stable":"00000000a00000c3","points":[[-56,10,270],[-56,9.8,290],[-56,9.6,310]]})");
    run("spline.sweep", R"({"id":"aaaadc","preset":"river","widths":[4,4,4]})");
    run("spline.add", R"({"id":"aaaadb","stable":"00000000a00000c2","points":[[-118,9.6,320],[-90,9.4,320],[-60,9.2,320]]})");
    run("spline.sweep", R"({"id":"aaaadb","preset":"river","widths":[6,6,6]})");
    run("spline.add", R"({"id":"aaaada","stable":"00000000a00000c1","points":[[-40,9,262],[-40,9,320],[-40,9,378]]})");
    run("spline.sweep", R"({"id":"aaaada","preset":"river","widths":[12,12,12]})");
    run("spline.mouth", R"({"id":"aaaadb","into":"aaaada"})");
    run("spline.mouth", R"({"id":"aaaadc","into":"aaaadb"})");
    const double brook = level("aaaadc");
    const auto steps = session.undo_mark();
    run("spline.point.move", R"({"id":"aaaada","indices":[0,1,2],"delta":[8,-0.5,0]})");
    const double moved = level("aaaadc");
    std::printf("    the brook ends at %.3f m, after the river moved at %.3f m\n", brook, moved);
    JAGE_CHECK(session.undo_mark() == steps + 1 && std::fabs(level("aaaadb") - 8.5) < 1e-3 && moved < brook - 0.05);
    // asked for again it ends at the same height: nothing was left for the next edit
    JAGE_CHECK(std::fabs(run("spline.mouth", R"({"id":"aaaadc","into":"aaaadb"})").value.find("level")->as_double() - moved) < 1e-4);
    const auto ring = session.run("spline.mouth", parse(R"({"id":"aaaada","into":"aaaadc"})"));
    std::printf("    refused: %s\n", ring.error.c_str());
    JAGE_CHECK(!ring.ok && ring.error.find("already ends in this river, by way of others") != std::string::npos);
}

// Bug: a river whose last two points lay in the lake was told that there is no lake.
JAGE_TEST(terrain_regions, a_river_that_runs_too_far_into_a_lake_is_told_so_by_the_lakes_name) {
    terrain_test::World world("editor-terrain-lake", 33, 2);
    ed::Session session;
    open(session, world);
    JAGE_CHECK(session.run("spline.add", parse(R"({"id":"aaaadb","points":[[-110,9.6,320],[-86,9.4,320],[-78,9.2,320]]})")).ok);
    JAGE_CHECK(session.run("spline.sweep", parse(R"({"id":"aaaadb","preset":"river","widths":[4,4,4]})")).ok);
    const auto alone = session.run("spline.mouth", parse(R"({"id":"aaaadb"})"));
    JAGE_CHECK(!alone.ok && alone.error.find("name the water with into") != std::string::npos);
    JAGE_CHECK(session.run("water.add", parse(R"({"kind":"Lake","position":[-70,8,320],"size":[40,4,40]})")).ok);
    const auto refused = session.run("spline.mouth", parse(R"({"id":"aaaadb"})"));
    std::printf("    %s\n", refused.error.c_str());
    JAGE_CHECK(!refused.ok && refused.error.find("more than the river's last point") != std::string::npos);
    JAGE_CHECK(session.run("spline.point.remove", parse(R"({"id":"aaaadb","indices":[2]})")).ok);
    const auto joined = session.run("spline.mouth", parse(R"({"id":"aaaadb"})"));
    if (!joined.ok) std::printf("    %s\n", joined.error.c_str());
    JAGE_CHECK(joined.ok && joined.value.find("kind")->as_string() == "Lake" && std::fabs(joined.value.find("end")->as_array()[0].as_double() + 90) < 1e-3);
}
// Bug: a ring of ten rivers was accepted, because the walk along their mouths ended before it came back
JAGE_TEST(terrain_regions, a_ring_of_ten_rivers_is_refused) {
    terrain_test::World world("editor-terrain-ring", 33, 2);
    ed::Session session;
    open(session, world);
    std::vector<std::string> rivers;
    for (int i = 0; i < 10; ++i) {
        // down along z, then across to the one before
        const std::string x = std::to_string(-120 + 10 * i), z = std::to_string(270 + 2 * i), across = std::to_string(-128 + 10 * i);
        const auto made = session.run("spline.add", parse("{\"points\":[[" + x + ",10,320],[" + x + ",10," + z + "],[" + across + ",10," + z + "]]}"));
        JAGE_CHECK(made.ok);
        if (!made.ok) return;
        rivers.push_back(made.value.find("created")->as_string());
        JAGE_CHECK(session.run("spline.sweep", parse(R"({"id":")" + rivers.back() + R"(","preset":"river","widths":[2,2,2]})")).ok);
        if (i == 0) continue;
        const auto r = session.run("spline.mouth", parse(R"({"id":")" + rivers.back() + R"(","into":")" + rivers[rivers.size() - 2] + "\"}"));
        if (!r.ok) std::printf("    river %d: %s\n", i, r.error.c_str());
        JAGE_CHECK(r.ok);
    }
    const auto ring = session.run("spline.mouth", parse(R"({"id":")" + rivers.front() + R"(","into":")" + rivers.back() + "\"}"));
    std::printf("    refused: %s\n", ring.error.c_str());
    JAGE_CHECK(!ring.ok && ring.error.find("rivers in a row") != std::string::npos);
    JAGE_CHECK(!session.active()->doc->find(jage::scene::LocalId::parse(rivers.front()))->components.contains("SplineMouth"));
}

namespace {
std::vector<tr::QuadLayers> quads_of(const terrain_test::World& world, ed::Session& session) {
    tr::QuadPatch all;
    all.width = all.depth = 64;
    std::string error;
    JAGE_CHECK(tr::read_quads(world.directory, session.active()->doc->terrain(), world.grid, all, error));
    return all.quads;
}
// Metres from a quad's centre to the straight river of the paint tests, which runs along x.
double from_river(std::size_t quad, double river_z) { return std::fabs(256.0 + 2.0 * static_cast<double>(quad / 64) + 1.0 - river_z); }
bool over_river(std::size_t quad) { const double x = -128.0 + 2.0 * static_cast<double>(quad % 64) + 1.0; return x > -95 && x < -25; }
double share_of(const tr::QuadLayers& q, int layer) {
    const double second = (q.blend >> 8) / 510.0;
    return (q.first == layer ? 1 - second : 0) + ((q.blend & 0xFF) == layer ? second : 0);
}
void painted_river(ed::Session& session, terrain_test::World& world) {
    for (const char* name : {"mud", "gravel", "moss"}) JAGE_CHECK(session.run("terrain.layer.add", parse(std::string(R"({"name":")") + name + "\"}")).ok);
    world.terrain = session.active()->doc->terrain();
    JAGE_CHECK(session.run("spline.add", parse(R"({"id":"aaaaba","stable":"0000000000000043","points":[[-100,10,300],[-60,10,300],[-20,10,300]]})")).ok);
    const auto r = session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true,"mode":"Carve","depth":4,"width":12,"shoulder":14,"side_slope":0.4,"step":1,
        "bed_layer":"mud","shoulder_layer":"gravel","bank_layer":"moss","shoulder_strip":4,"bed_blend":3,"shoulder_blend":3,"bank_blend":3})"));
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok);
}
}  // namespace

// A corridor lays its layers over bed, strip and bank with soft borders, in the step that builds its ground: moved, it takes them back, a
// stroke painted on top stays, and deleting it leaves the paint as it was.
JAGE_TEST(terrain_regions, a_corridor_lays_its_ground_layers_and_takes_them_back_when_it_moves) {
    terrain_test::World world("editor-terrain-corridor-paint", 33, 2);
    ed::Session session;
    open(session, world);
    const std::vector<tr::QuadLayers> original = quads_of(world, session);
    painted_river(session, world);
    const std::vector<tr::QuadLayers> laid = quads_of(world, session);
    std::size_t bed = 0, bank = 0, soft = 0, wild = 0, hard = 0;
    for (std::size_t i = 0; i < laid.size(); ++i) {
        const double d = from_river(i, 300);
        if (d > 22) { JAGE_CHECK(laid[i] == original[i]); ++wild; }
        if (!over_river(i)) continue;
        if (d < 4) { ++bed; JAGE_CHECK(share_of(laid[i], 2) > 0.95); }
        if ((laid[i].blend >> 8) != 0) ++soft;
        if (share_of(laid[i], 4) > 0.5) ++bank;
        // neighbours across the river seldom go from all mud to none: a quad is 2 m, the border 3 m less what the noise tears off it
        if (d < 12 && i + 64 < laid.size() && std::fabs(share_of(laid[i], 2) - share_of(laid[i + 64], 2)) >= 0.95) ++hard;
    }
    std::printf("    %zu quads of the bed, %zu of the bank, %zu with two layers, %zu untouched; %zu of 70 crossings of the bed's edge fall between two quads\n", bed, bank, soft, wild, hard);
    JAGE_CHECK(bed > 100 && bank > 40 && soft > 100 && wild > 500 && hard <= 10);
    double gravel = 0;
    std::size_t beside = 0;
    for (std::size_t i = 0; i < laid.size(); ++i) if (over_river(i) && from_river(i, 300) > 8 && from_river(i, 300) < 10) { gravel += share_of(laid[i], 3); ++beside; }
    JAGE_CHECK(beside > 0 && gravel / static_cast<double>(beside) > 0.5);
    std::vector<std::uint8_t> file;
    JAGE_CHECK(p::read_file(p::join(world.directory, "corridors.base"), file) && word(file, 4) == 4);
    // built again: nothing to write
    const auto edits = session.edit_count();
    JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true})")).ok && session.edit_count() == edits && quads_of(world, session) == laid);
    // a stroke in the bed and one on the bank, then the river 44 m aside: its paint and its ground in one step, the strokes as they are
    JAGE_CHECK(session.run("terrain.paint", parse(R"({"x":34,"z":22,"radius":5,"layer":0,"falloff":"constant"})")).ok);
    const std::vector<tr::QuadLayers> stroked = quads_of(world, session);
    const std::vector<float> heights = heights_of(world);
    const std::size_t mark = session.undo_mark();
    JAGE_CHECK(session.run("spline.point.move", parse(R"({"id":"aaaaba","indices":[0,1,2],"positions":[[-100,10,344],[-60,10,344],[-20,10,344]]})")).ok && session.undo_mark() == mark + 1);
    const std::vector<tr::QuadLayers> aside = quads_of(world, session);
    std::size_t strokes = 0;
    for (std::size_t i = 0; i < aside.size(); ++i) {
        const bool person = !(stroked[i] == laid[i]);
        strokes += person ? 1u : 0u;
        if (from_river(i, 344) > 22) JAGE_CHECK(aside[i] == (person ? stroked[i] : original[i]));
        if (over_river(i) && from_river(i, 344) < 4 && !person) JAGE_CHECK(share_of(aside[i], 2) > 0.95);
    }
    JAGE_CHECK(strokes > 10 && heights_of(world) != heights);
    JAGE_CHECK(session.undo().ok && quads_of(world, session) == stroked && heights_of(world) == heights);
    // over the stroke again: it stays on top of the bed
    JAGE_CHECK(session.run("spline.point.move", parse(R"({"id":"aaaaba","indices":[1],"positions":[[-60,10,302]]})")).ok);
    const std::vector<tr::QuadLayers> near = quads_of(world, session);
    for (std::size_t i = 0; i < near.size(); ++i) if (!(stroked[i] == laid[i])) JAGE_CHECK(near[i] == stroked[i]);
    JAGE_CHECK(session.undo().ok);
    JAGE_CHECK(session.run("entity.delete", parse(R"({"ids":["aaaaba"]})")).ok);
    const std::vector<tr::QuadLayers> gone = quads_of(world, session);
    for (std::size_t i = 0; i < gone.size(); ++i) JAGE_CHECK(gone[i] == (stroked[i] == laid[i] ? original[i] : stroked[i]));
    JAGE_CHECK(!p::exists(p::join(world.directory, "corridors.base")));
}

// Layers per control point go over into each other between the points, a layer the world lacks is refused by name, a corridor without
// layers writes the older file, and the corridors keep up with the palette.
JAGE_TEST(terrain_regions, a_corridors_layers_per_point_go_over_and_follow_the_palette) {
    terrain_test::World world("editor-terrain-corridor-paint-points", 33, 2);
    ed::Session session;
    open(session, world);
    painted_river(session, world);
    JAGE_CHECK(session.run("spline.corridor.point", parse(R"({"id":"aaaaba","index":2,"bed_layer":"gravel"})")).ok);
    const std::vector<tr::QuadLayers> laid = quads_of(world, session);
    std::vector<double> along(64, 0);
    for (std::size_t x = 0; x < 64; ++x) for (std::size_t z = 21; z <= 22; ++z) along[x] += share_of(laid[z * 64 + x], 3) / 2;
    std::printf("    gravel in the bed at -80, -50, -40, -30, -20 m: %.2f %.2f %.2f %.2f %.2f\n", along[24], along[39], along[44], along[49], along[53]);
    JAGE_CHECK(along[24] < 0.01 && along[39] > 0.02 && along[39] < along[44] && along[44] < along[49] && along[53] > 0.95);
    const auto refused = session.run("spline.corridor.point", parse(R"({"id":"aaaaba","index":0,"bed_layer":"lava"})"));
    std::printf("    refused: %s\n", refused.error.c_str());
    JAGE_CHECK(!refused.ok && refused.error.find("lava") != std::string::npos && refused.error.find("gravel") != std::string::npos);
    // the palette in another order, then a layer under another name: the corridor's paint is no stroke afterwards
    JAGE_CHECK(session.run("terrain.layer.reorder", parse(R"({"order":[4,3,2,1,0]})")).ok);
    auto edits = session.edit_count();
    JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true})")).ok && session.edit_count() == edits);
    JAGE_CHECK(session.run("terrain.layer.rename", parse(R"({"index":2,"name":"wet mud"})")).ok);
    JAGE_CHECK(session.active()->doc->find(jage::scene::LocalId::parse("aaaaba"))->components.at("SplineCorridor").find("bed_layer")->as_string() == "wet mud");
    edits = session.edit_count();
    JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true})")).ok && session.edit_count() == edits);
    JAGE_CHECK(!session.run("terrain.layer.remove", parse(R"({"index":3})")).ok);
    // no layers: the paint goes and the file is version 3 again
    JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true,"bed_layer":"","shoulder_layer":"","bank_layer":"","bed_layers":[]})")).ok);
    for (const tr::QuadLayers& q : quads_of(world, session)) JAGE_CHECK(q == (tr::QuadLayers{3, 0}));
    std::vector<std::uint8_t> file;
    JAGE_CHECK(p::read_file(p::join(world.directory, "corridors.base"), file) && word(file, 4) == 3);
}

// The plants of a bed go with it and come back where it leaves, a plant set into the bed since stays, all in the edit's own step.
JAGE_TEST(terrain_regions, a_bed_clears_its_plants_and_gives_them_back_when_it_moves) {
    namespace vg = jage::vegetation;
    terrain_test::World world("editor-terrain-corridor-plants", 33, 2);
    vg::VegetationTable table;
    vg::VegetationClass kind;
    kind.material.id = 1;
    table.classes = {kind};
    vg::VegetationPlant plant;
    plant.mesh.id = 2;
    table.plants = {plant};
    vg::VegetationCover cover;
    cover.places = 2;
    cover.shares[0] = 1;
    table.covers = {cover};
    JAGE_CHECK(p::create_directories(p::join(world.directory, "vegetation")) && p::write_text(p::join(world.directory, "vegetation/t.vegtable.json"), j::write(vg::table_to_json(table))));
    {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(world.directory, issues));
        doc.set_vegetation_table("vegetation/t.vegtable.json");
        JAGE_CHECK(doc.save(world.directory, issues, false));
    }
    const std::uint32_t grass = vg::cell_word({1, 200, 180, 0}), reed = vg::cell_word({1, 90, 250, 0});
    const auto file = [&](std::uint32_t x, std::uint32_t z) { return p::join(world.tile(x, z), vg::kCellsFile); };
    for (std::uint32_t z = 0; z < 2; ++z) for (std::uint32_t x = 0; x < 2; ++x) JAGE_CHECK(p::write_file(file(x, z), vg::cells_bytes(32, std::vector<std::uint32_t>(32 * 32, grass))));
    const auto cells = [&] {
        std::vector<std::uint32_t> all(64 * 64, 0);
        for (std::uint32_t cz = 0; cz < 2; ++cz)
            for (std::uint32_t cx = 0; cx < 2; ++cx) {
                std::vector<std::uint8_t> bytes;
                std::vector<std::uint32_t> own;
                std::string error;
                JAGE_CHECK(p::read_file(file(cx, cz), bytes) && vg::check_cells(bytes, 32, 1, own, error));
                for (std::size_t i = 0; i < own.size(); ++i) all[(cz * 32 + i / 32) * 64 + cx * 32 + i % 32] = own[i];
            }
        return all;
    };
    ed::Session session;
    open(session, world);
    painted_river(session, world);
    JAGE_CHECK(cells() == std::vector<std::uint32_t>(64 * 64, grass));  // off by default
    const std::size_t mark = session.undo_mark();
    JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true,"clear_plants":true})")).ok && session.undo_mark() == mark + 1);
    std::vector<std::uint32_t> now = cells();
    std::size_t bare = 0;
    for (std::size_t i = 0; i < now.size(); ++i) {
        if (over_river(i) && from_river(i, 300) < 6) JAGE_CHECK(now[i] == 0);
        if (from_river(i, 300) > 21) JAGE_CHECK(now[i] == grass);
        bare += now[i] == 0 ? 1u : 0u;
    }
    std::printf("    %zu cells bare\n", bare);
    JAGE_CHECK(bare > 200);
    // reed set into the bed by hand
    std::vector<std::uint32_t> own(32 * 32, 0);
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(p::read_file(file(1, 0), bytes) && vg::check_cells(bytes, 32, 1, own, error));
    const std::size_t reed_at = 22 * 64 + 34;
    own[22 * 32 + 2] = reed;
    JAGE_CHECK(p::write_file(file(1, 0), vg::cells_bytes(32, own)));
    now = cells();
    JAGE_CHECK(session.run("spline.point.move", parse(R"({"id":"aaaaba","indices":[1],"positions":[[-60,10,301]]})")).ok && cells()[reed_at] == reed);
    JAGE_CHECK(session.undo().ok && cells() == now);
    JAGE_CHECK(session.run("spline.point.move", parse(R"({"id":"aaaaba","indices":[0,1,2],"positions":[[-100,10,344],[-60,10,344],[-20,10,344]]})")).ok);
    const std::vector<std::uint32_t> aside = cells();
    for (std::size_t i = 0; i < aside.size(); ++i) {
        if (over_river(i) && from_river(i, 344) < 6) JAGE_CHECK(aside[i] == 0);
        if (from_river(i, 344) > 21) JAGE_CHECK(aside[i] == (i == reed_at ? reed : grass));
    }
    JAGE_CHECK(session.undo().ok && cells() == now);
    JAGE_CHECK(session.run("entity.delete", parse(R"({"ids":["aaaaba"]})")).ok);
    const std::vector<std::uint32_t> gone = cells();
    for (std::size_t i = 0; i < gone.size(); ++i) JAGE_CHECK(gone[i] == (i == reed_at ? reed : grass));
    // a corridor whose document is gone for good gives its plants back too
    JAGE_CHECK(session.undo().ok && cells() == now && session.save_all(error));
    const std::string ground = p::join(world.directory, "corridors.base");
    JAGE_CHECK(p::read_file(ground, bytes) && bytes.size() > 12 && bytes[12] == 0x43);
    bytes[12] = 0x99;
    session.close_project();
    JAGE_CHECK(p::write_file(ground, bytes));
    ed::Session later;
    open(later, world);
    // a layer renamed meanwhile stays under its old name in a corridor of a closed document: the Console says so
    JAGE_CHECK(later.run("terrain.layer.rename", parse(R"({"index":2,"name":"silt"})")).ok && later.active()->doc->find(jage::scene::LocalId::parse("aaaaba"))->components.at("SplineCorridor").find("bed_layer")->as_string() == "silt");
    JAGE_CHECK(std::ranges::any_of(later.console(), [](const ed::ConsoleEntry& c) { return c.message.find("1 corridor of world is in no open document") != std::string::npos && c.message.find("silt") != std::string::npos; }));
    JAGE_CHECK(later.run("spline.corridor.restore", parse(R"({"lost":"0000000000000099"})")).ok && cells() == gone);
    JAGE_CHECK(later.undo().ok && cells() == now);
}

// The presets set every number of the corridor and its ground in one step, and refuse a name they do not know.
JAGE_TEST(terrain_regions, a_corridor_preset_builds_the_ground_in_one_step) {
    terrain_test::World world("editor-terrain-preset", 33, 2);
    ed::Session session;
    open(session, world);
    JAGE_CHECK(session.run("spline.add", parse(R"({"id":"aaaadb","stable":"00000000a00000c2","points":[[-118,9.6,300],[-96,9.4,310],[-72,6,320],[-50,5.8,330],[-20,5.6,320]]})")).ok);
    JAGE_CHECK(session.run("spline.sweep", parse(R"({"id":"aaaadb","preset":"river","widths":[6,6,6,6,6]})")).ok);
    for (const char* name : {"River Gravel", "Beach Sand"}) JAGE_CHECK(session.run("terrain.layer.add", parse(std::string(R"({"name":")") + name + "\"}")).ok);
    world.terrain = session.active()->doc->terrain();
    const std::vector<float> untouched = heights_of(world);
    const std::vector<tr::QuadLayers> unpainted = quads_of(world, session);
    std::vector<std::vector<float>> grounds;
    for (const char* name : {"mountain-stream", "swamp-stream", "beach-mouth"}) {
        const auto edits = session.undo_mark();
        const auto r = session.run("spline.corridor.preset", parse(std::string(R"({"id":"aaaadb","terrain":true,"preset":")") + name + "\"}"));
        std::printf("    %s\n", r.ok ? name : r.error.c_str());
        JAGE_CHECK(r.ok && session.undo_mark() == edits + 1);
        grounds.push_back(heights_of(world));
        // the zones take the layers the world has, by name; a swamp finds none here
        const auto* made = session.active()->doc->find(jage::scene::LocalId::parse("aaaadb"));
        const std::string bed = made->components.at("SplineCorridor").find("bed_layer")->as_string();
        JAGE_CHECK(bed == (std::string_view(name) == "mountain-stream" ? "River Gravel" : std::string_view(name) == "beach-mouth" ? "Beach Sand" : ""));
        JAGE_CHECK((quads_of(world, session) != unpainted) == !bed.empty());
        if (std::string_view(name) == "mountain-stream") JAGE_CHECK(session.active()->doc->find(jage::scene::LocalId::parse("aaaadb"))->components.at("SplineCorridor").find("drops")->as_array()[1].as_double() == 1);
        JAGE_CHECK(session.undo().ok && heights_of(world) == untouched && quads_of(world, session) == unpainted);
    }
    JAGE_CHECK(grounds[0] != untouched && grounds[1] != grounds[0] && grounds[2] != grounds[1]);
    JAGE_CHECK(!session.run("spline.corridor.preset", parse(R"({"id":"aaaadb","preset":"canal"})")).ok);
}

// A world an older editor made: the strokes in its bands are found and kept, the person is told, and a file newer than this editor is left alone.
JAGE_TEST(terrain_regions, a_corridor_ground_of_an_older_editor_keeps_its_strokes_and_a_newer_one_is_not_written) {
    terrain_test::World world("editor-terrain-corridor-old", 33, 2);
    const std::string ground = p::join(world.directory, "corridors.base");
    std::vector<std::uint8_t> bytes;
    std::string error;
    std::vector<float> stroked, kept;
    {
        ed::Session session;
        open(session, world);
        river_with_strokes(session);
        stroked = heights_of(world);
        JAGE_CHECK(session.save_all(error));
    }
    JAGE_CHECK(p::read_file(ground, bytes));
    const std::vector<std::uint8_t> old = version_1(bytes);
    JAGE_CHECK(p::write_file(ground, old));
    {
        // applied with no word on the strokes: refused by name, nothing written
        ed::Session session;
        open(session, world);
        const auto hash = world.hash();
        const auto refused = session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true})"));
        std::printf("    refused: %s\n", refused.error.c_str());
        JAGE_CHECK(!refused.ok && refused.error.find("strokes=keep") != std::string::npos && world.hash() == hash);
        JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true,"strokes":"keep"})")).ok);
        // the stroke on the bed stays on top; the one where the corridor had changed nothing is the ground below, and shows again beside it
        kept = heights_of(world);
        std::size_t under = 0;
        for (std::size_t i = 0; i < kept.size(); ++i) if (kept[i] != stroked[i]) { JAGE_CHECK(stroked[i] == 50 && kept[i] < 50); ++under; }
        std::printf("    %zu samples of a stroke beside the bed lie below the corridor\n", under);
        JAGE_CHECK(kept[kInBed] == 18 && kept[kInShoulder] < 50 && under < 10 && p::read_file(ground, bytes) && word(bytes, 4) == 3);
        JAGE_CHECK(session.undo().ok && heights_of(world) == stroked && p::read_file(ground, bytes) && bytes == old);
    }
    JAGE_CHECK(p::write_file(ground, old));
    {
        // a point moved: refused until the strokes are answered for, then what they added is known and stays
        ed::Session session;
        open(session, world);
        const auto move = parse(R"({"id":"aaaaba","indices":[0,1,2],"positions":[[-100,16,350],[-60,16,360],[-20,16,350]]})");
        const auto waits = session.run("spline.point.move", move);
        JAGE_CHECK(!waits.ok && waits.error.find("apply the corridor first") != std::string::npos && heights_of(world) == stroked);
        JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true,"strokes":"keep"})")).ok && session.run("spline.point.move", move).ok);
        JAGE_CHECK(p::read_file(ground, bytes) && word(bytes, 4) == 3);
        const std::vector<float> aside = heights_of(world);
        JAGE_CHECK(aside[kInBed] == 12 && aside[kInShoulder] == 50 && aside[20 * 65 + 24] == 10);
        std::vector<std::uint8_t> back;
        JAGE_CHECK(session.undo().ok && heights_of(world) == kept && p::read_file(ground, back) && word(back, 4) == 3);
        JAGE_CHECK(session.undo().ok && heights_of(world) == stroked && p::read_file(ground, back) && back == old);
        // with a person there the question comes once: No keeps the strokes, Yes takes them away in the edit's own step
        int asked = 0;
        bool yes = false;
        session.ask_drop_strokes = [&](const std::string& text) { ++asked; if (asked == 1) std::printf("    asked: %s\n", text.c_str()); return yes; };
        JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true})")).ok && asked == 1 && heights_of(world) == kept);
        JAGE_CHECK(session.run("spline.corridor.apply", parse(R"({"id":"aaaaba","terrain":true})")).ok && asked == 1);
        for (int i = 0; i < 2 && (!p::read_file(ground, back) || back != old); ++i) JAGE_CHECK(session.undo().ok);  // the second application may have changed nothing
        JAGE_CHECK(back == old || (p::read_file(ground, back) && back == old));
        yes = true;
        JAGE_CHECK(session.run("spline.point.move", parse(R"({"id":"aaaaba","indices":[0,1,2],"positions":[[-100,16,350],[-60,16,360],[-20,16,350]]})")).ok && asked == 2);
        const std::vector<float> dropped = heights_of(world);
        JAGE_CHECK(dropped[kInBed] != aside[kInBed] && dropped[kInShoulder] == 50);  // the stroke beside the old bed is the ground below
        JAGE_CHECK(session.undo().ok && heights_of(world) == stroked && p::read_file(ground, back) && back == old);
        session.ask_drop_strokes = nullptr;
        // a newer editor's file: every corridor edit is refused, the file and the ground stay
        bytes[4] = 5;
        JAGE_CHECK(p::write_file(ground, bytes));
        const auto hash = world.hash();
        for (const char* call : {"spline.corridor.apply", "spline.corridor.restore", "entity.delete"}) {
            const auto refused = session.run(call, parse(std::string_view(call) == "entity.delete" ? R"({"ids":["aaaaba"]})" : std::string_view(call) == "spline.corridor.restore" ? R"({"id":"aaaaba"})" : R"({"id":"aaaaba","terrain":true,"width":12})"));
            JAGE_CHECK(!refused.ok && refused.error.find("version 5") != std::string::npos && world.hash() == hash);
        }
    }
}

namespace {
// The ground file of `world` as version 1, and the corridor at `place` under another stable id: its document is not open.
void older_editor(const terrain_test::World& world, std::size_t place, std::uint32_t stable) {
    const std::string ground = p::join(world.directory, "corridors.base");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(ground, bytes));
    bytes = version_1(bytes);
    if (12 + place * 24 < bytes.size()) bytes[12 + place * 24] = static_cast<std::uint8_t>(stable);
    JAGE_CHECK(p::write_file(ground, bytes));
}
void rename_corridor(const terrain_test::World& world, std::size_t at, std::uint32_t stable) {
    const std::string ground = p::join(world.directory, "corridors.base");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(ground, bytes) && at < bytes.size());
    if (at < bytes.size()) bytes[at] = static_cast<std::uint8_t>(stable);
    JAGE_CHECK(p::write_file(ground, bytes));
}
// The width an older editor's Inspector left in the scene without applying it: with no ground file nothing follows the edit.
void width_not_applied(const terrain_test::World& world, std::string_view set) {
    const std::string ground = p::join(world.directory, "corridors.base");
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(p::read_file(ground, bytes) && p::remove_file(ground));
    {
        ed::Session session;
        open(session, world);
        JAGE_CHECK(session.run("property.set", parse(set)).ok && session.save_all(error));
    }
    JAGE_CHECK(p::write_file(ground, bytes));
}
bool runs(ed::Session& session, const char* command, std::string_view args) {
    const auto r = session.run(command, parse(args));
    if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str());
    return r.ok;
}
}  // namespace

// An older editor's river, narrowed in the Inspector and never applied: its bed looks like a stroke, so deleting asks and never leaves it in the ground unasked.
JAGE_TEST(terrain_regions, an_older_corridor_with_an_unapplied_change_gives_its_whole_ground_back) {
    terrain_test::World world("editor-terrain-corridor-unapplied", 33, 2);
    const std::vector<float> original = heights_of(world);
    std::string error;
    {
        ed::Session session;
        open(session, world);
        JAGE_CHECK(runs(session, "spline.add", R"({"id":"aaaaba","stable":"0000000000000043","points":[[-100,16,290],[-60,16,300],[-20,16,290]]})"));
        JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"width":12,"shoulder":6,"step":1})") && session.save_all(error));
    }
    older_editor(world, 0, 0x43);
    width_not_applied(world, R"({"id":"aaaaba","type":"SplineCorridor","field":"width","value":3})");
    ed::Session session;
    open(session, world);
    const std::vector<float> bed = heights_of(world);
    for (const char* call : {"entity.delete", "spline.corridor.restore"}) {
        const auto refused = session.run(call, parse(std::string_view(call) == "entity.delete" ? R"({"ids":["aaaaba"]})" : R"({"id":"aaaaba"})"));
        std::printf("    %s: %s\n", call, refused.error.c_str());
        JAGE_CHECK(!refused.ok && refused.error.find("strokes=drop") != std::string::npos && heights_of(world) == bed && session.active()->doc->find(jage::scene::LocalId::parse("aaaaba")) != nullptr);
    }
    JAGE_CHECK(runs(session, "spline.corridor.restore", R"({"id":"aaaaba","strokes":"drop"})") && heights_of(world) == original && !p::exists(p::join(world.directory, "corridors.base")));
    JAGE_CHECK(session.undo().ok && heights_of(world) == bed);
    // wider and not applied: the ground beside the old bed never was a bed, and stays the original for good
    JAGE_CHECK(runs(session, "property.set", R"({"id":"aaaaba","type":"SplineCorridor","field":"width","value":24})"));
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"strokes":"drop"})") && heights_of(world) != bed);
    JAGE_CHECK(runs(session, "entity.delete", R"({"ids":["aaaaba"]})"));
    std::printf("    worst %.6f m from the original\n", static_cast<double>(worst_off(heights_of(world), original)));
    JAGE_CHECK(heights_of(world) == original);
}

// Widened in the Inspector and then dragged at a point, the first thing a person does: the point waits for the application, and no ground is lost.
JAGE_TEST(terrain_regions, an_older_corridor_widened_and_not_applied_asks_for_that_before_a_point_moves) {
    terrain_test::World world("editor-terrain-corridor-widened", 33, 2);
    const std::vector<float> original = heights_of(world);
    std::string error;
    {
        ed::Session session;
        open(session, world);
        JAGE_CHECK(runs(session, "spline.add", R"({"id":"aaaaba","stable":"0000000000000043","points":[[-110,16,280],[-60,16,320],[-10,16,360]]})"));
        JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"width":6,"shoulder":4,"step":1})") && session.save_all(error));
    }
    older_editor(world, 0, 0x43);
    width_not_applied(world, R"({"id":"aaaaba","type":"SplineCorridor","field":"width","value":20})");
    ed::Session session;
    open(session, world);
    const std::vector<float> bed = heights_of(world);
    const std::string_view move = R"({"id":"aaaaba","index":1,"position":[-60,16,340]})";
    const auto edits = session.edit_count();
    const auto refused = session.run("spline.point.move", parse(move));
    std::printf("    refused: %s\n", refused.error.c_str());
    JAGE_CHECK(!refused.ok && refused.error.find("apply the corridor first") != std::string::npos && session.edit_count() == edits && heights_of(world) == bed);
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"strokes":"drop"})") && heights_of(world) != bed);
    JAGE_CHECK(runs(session, "spline.point.move", move));
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true})") && runs(session, "entity.delete", R"({"ids":["aaaaba"]})"));
    std::printf("    worst %.4f m from the original after the delete\n", static_cast<double>(worst_off(heights_of(world), original)));
    JAGE_CHECK(heights_of(world) == original);
}

// An older editor's world with two rivers 2 km apart, one in a closed document, and a tile without terrain between them: each is read by itself.
namespace {
// A river of an older editor, saved: its bed is 6 m wide.
void older_river(const terrain_test::World& world, const char* points) {
    std::string error;
    {
        ed::Session session;
        open(session, world);
        JAGE_CHECK(runs(session, "spline.add", std::string(R"({"id":"aaaaba","stable":"0000000000000043","points":)") + points + "}"));
        JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"width":6,"shoulder":4,"step":1})") && session.save_all(error));
    }
    older_editor(world, 0, 0x43);
}
std::vector<std::uint8_t> ground_file(const terrain_test::World& world) { std::vector<std::uint8_t> b; (void)p::read_file(p::join(world.directory, "corridors.base"), b); return b; }
}  // namespace
// The file says whether a corridor is read: after an undo it is an older editor's again, and the next point edit asks again.
JAGE_TEST(terrain_regions, an_undo_makes_an_older_corridor_ask_again) {
    terrain_test::World world("editor-terrain-corridor-ask-again", 33, 2);
    older_river(world, "[[-110,16,280],[-60,16,320],[-10,16,360]]");
    width_not_applied(world, R"({"id":"aaaaba","type":"SplineCorridor","field":"width","value":20})");
    ed::Session session;
    open(session, world);
    const std::vector<std::uint8_t> old = ground_file(world);
    const std::string_view move = R"({"id":"aaaaba","index":1,"position":[-60,16,340]})";
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"strokes":"keep"})") && runs(session, "spline.point.move", move));
    JAGE_CHECK(session.undo().ok && session.undo().ok && ground_file(world) == old);
    const auto refused = session.run("spline.point.move", parse(move));
    JAGE_CHECK(!refused.ok && refused.error.find("apply the corridor first") != std::string::npos && ground_file(world) == old);
}
// Reading an older ground is part of the edit's undo step, so every older step can still be undone.
JAGE_TEST(terrain_regions, reading_an_older_corridor_is_undone_with_the_edit_and_leaves_older_steps_undoable) {
    terrain_test::World world("editor-terrain-corridor-history", 33, 2);
    older_river(world, "[[-110,16,285],[-60,16,285],[-20,16,285]]");
    ed::Session session;
    open(session, world);
    const std::vector<float> bed = heights_of(world);
    const std::vector<std::uint8_t> old = ground_file(world);
    JAGE_CHECK(runs(session, "spline.add", R"({"id":"aaaabb","stable":"0000000000000044","points":[[-110,16,360],[-60,16,360],[-20,16,360]]})"));
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaabb","terrain":true,"width":4,"shoulder":2,"step":1})"));
    const std::vector<std::uint8_t> second = ground_file(world);
    JAGE_CHECK(second != old && runs(session, "spline.point.move", R"({"id":"aaaaba","index":1,"position":[-60,16,290]})") && ground_file(world) != second);
    const auto back = session.undo();
    if (!back.ok) std::printf("    %s\n", back.reason.c_str());
    JAGE_CHECK(back.ok && ground_file(world) == second);
    const auto further = session.undo();
    if (!further.ok) std::printf("    %s\n", further.reason.c_str());
    JAGE_CHECK(further.ok && ground_file(world) == old && heights_of(world) == bed && session.undo().ok);
    JAGE_CHECK(session.redo().ok && session.redo().ok && session.redo().ok);
}
// A bed widened in the Inspector and never applied: kept first and dropped later, the ground beside the old bed still comes back.
JAGE_TEST(terrain_regions, the_ground_beside_an_older_bed_comes_back_after_keep_and_then_drop) {
    terrain_test::World world("editor-terrain-corridor-keep-drop", 33, 2);
    const std::vector<float> original = heights_of(world);
    older_river(world, "[[-110,16,280],[-60,16,320],[-10,16,360]]");
    width_not_applied(world, R"({"id":"aaaaba","type":"SplineCorridor","field":"width","value":20})");
    ed::Session session;
    open(session, world);
    const std::vector<float> bed = heights_of(world);
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"strokes":"keep"})") && heights_of(world) != bed);
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"strokes":"drop"})") && runs(session, "entity.delete", R"({"ids":["aaaaba"]})"));
    std::printf("    worst %.4f m from the original after the delete\n", static_cast<double>(worst_off(heights_of(world), original)));
    JAGE_CHECK(heights_of(world) == original);
}
// The same for a river that crosses the one applied and was widened itself: its strip is never lost.
JAGE_TEST(terrain_regions, the_ground_beside_a_widened_neighbour_comes_back_after_keep_and_then_drop) {
    terrain_test::World world("editor-terrain-corridor-neighbour", 33, 2);
    const std::vector<float> original = heights_of(world);
    older_river(world, "[[-110,10,320],[-60,10,320],[-20,10,320]]");
    std::string error;
    {
        ed::Session session;
        open(session, world);
        JAGE_CHECK(runs(session, "spline.add", R"({"id":"aaaabb","stable":"0000000000000044","points":[[-64,10,270],[-64,10,370]]})"));
        JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaabb","terrain":true,"width":6,"shoulder":4,"step":1,"mode":"Carve","depth":5})") && session.save_all(error));
    }
    older_editor(world, 1, 0x44);
    width_not_applied(world, R"({"id":"aaaabb","type":"SplineCorridor","field":"width","value":18})");
    ed::Session session;
    open(session, world);
    const std::vector<float> beds = heights_of(world);
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"strokes":"keep"})"));
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaabb","terrain":true,"strokes":"drop"})") && heights_of(world) != beds);
    JAGE_CHECK(runs(session, "entity.delete", R"({"ids":["aaaaba","aaaabb"]})"));
    std::printf("    worst %.4f m from the original after the delete\n", static_cast<double>(worst_off(heights_of(world), original)));
    JAGE_CHECK(heights_of(world) == original);
}
// A river whose document is gone for good is named, gives its ground back by that name and no longer holds up the river it crosses.
JAGE_TEST(terrain_regions, a_corridor_without_its_document_gives_its_ground_back_by_its_id) {
    terrain_test::World world("editor-terrain-corridor-lost", 33, 2);
    const std::vector<float> original = heights_of(world);
    older_river(world, "[[-110,10,320],[-60,10,320],[-20,10,320]]");
    const std::vector<float> alone = heights_of(world);
    std::string error;
    {
        ed::Session session;
        open(session, world);
        JAGE_CHECK(runs(session, "spline.add", R"({"id":"aaaacb","stable":"0000000000000044","points":[[-64,10,270],[-64,10,370]]})"));
        JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaacb","terrain":true,"width":8,"shoulder":4,"step":1,"mode":"Carve","depth":5})") && session.save_all(error));
    }
    older_editor(world, 1, 0x99);
    ed::Session session;
    open(session, world);
    const std::string_view move = R"({"id":"aaaaba","index":0,"position":[-110,10,330]})";
    const auto refused = session.run("spline.point.move", parse(move));
    std::printf("    refused: %s\n", refused.error.c_str());
    JAGE_CHECK(!refused.ok && refused.error.find("spline.corridor.restore lost=0000000000000099") != std::string::npos);
    JAGE_CHECK(!session.run("spline.corridor.restore", parse(R"({"lost":"0000000000000043"})")).ok);
    const std::vector<float> crossed = heights_of(world);
    const auto restored = session.run("spline.corridor.restore", parse(R"({"lost":"0000000000000099"})"));
    // the answer counts what went with the bed: a brush stroke on it is not told apart
    JAGE_CHECK(restored.ok && restored.value.find("taken") != nullptr && restored.value.find("taken")->as_int() > 0 && restored.value.find("taken")->as_int() <= restored.value.find("changed")->as_int());
    JAGE_CHECK(session.undo().ok && heights_of(world) == crossed && session.redo().ok);
    // where the two crossed the deeper bed stays as a stroke until it is dropped
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"strokes":"drop"})") && heights_of(world) == alone);
    JAGE_CHECK(runs(session, "spline.point.move", move) && runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true})") && runs(session, "entity.delete", R"({"ids":["aaaaba"]})"));
    JAGE_CHECK(heights_of(world) == original);
}
// The first drag of an older editor's river reads its ground: still one undo step, and Escape leaves nothing behind.
JAGE_TEST(terrain_regions, the_first_drag_of_an_older_river_is_one_undo_step) {
    terrain_test::World world("editor-terrain-corridor-first-drag", 33, 2);
    older_river(world, "[[-110,16,285],[-60,16,285],[-20,16,285]]");
    ed::Session session;
    open(session, world);
    const std::vector<float> bed = heights_of(world);
    const std::vector<std::uint8_t> old = ground_file(world);
    JAGE_CHECK(runs(session, "selection.set", R"({"ids":["aaaaba"]})") && runs(session, "tool.spline", "{}") && runs(session, "view.camera", R"({"x":-60,"y":90,"z":286,"yaw":0,"pitch":-1.5,"fov":60})"));
    const float w = 1000, h = 700, from[3] = {-60, 16, 285}, to[3] = {-60, 16, 300};
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0, depth = 0;
    JAGE_CHECK(ed::world_to_view(session.camera, w, h, from, x0, y0, depth) && ed::world_to_view(session.camera, w, h, to, x1, y1, depth));
    const auto pointer = [&](const char* kind, float x, float y) { return ed::spline_tool_pointer(session, jage::ui::PointerEventRef{kind, x, y, 1, 0, 0, false, false, false}, x, y, w, h); };
    const std::size_t steps = session.undo_mark();
    for (const bool release : {false, true}) {
        JAGE_CHECK(pointer("down", x0, y0));
        for (int i = 1; i <= 4; ++i) JAGE_CHECK(pointer("move", x0 + (x1 - x0) * static_cast<float>(i) / 4, y0 + (y1 - y0) * static_cast<float>(i) / 4));
        JAGE_CHECK(ground_file(world) != old);
        if (!release) JAGE_CHECK(ed::spline_tool_key(session, p::Key::Escape) && session.undo_mark() == steps && ground_file(world) == old && heights_of(world) == bed);
        else JAGE_CHECK(pointer("up", x1, y1) && session.undo_mark() == steps + 1 && heights_of(world) != bed && session.undo().ok && ground_file(world) == old && heights_of(world) == bed);
    }
}
JAGE_TEST(terrain_regions, two_distant_corridors_of_an_older_editor_are_read_each_by_itself) {
    terrain_test::World world("editor-terrain-corridor-distant", 9, 24);
    const auto near_ground = [&] { tr::Stamp all; std::string e; JAGE_CHECK(tr::read_region(world.directory, world.terrain, world.grid, {0, 0, 17, 17}, all, e)); return all.heights; };
    const auto far_ground = [&] { tr::Stamp all; std::string e; JAGE_CHECK(tr::read_region(world.directory, world.terrain, world.grid, {172, 172, 21, 21}, all, e)); return all.heights; };
    const std::vector<float> near_original = near_ground(), far_original = far_ground();
    std::string error;
    {
        ed::Session session;
        open(session, world);
        JAGE_CHECK(runs(session, "spline.add", R"({"id":"aaaaba","stable":"0000000000000043","points":[[-100,16,290],[-60,16,320],[-20,16,310]]})"));
        JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"width":24,"shoulder":16,"step":1})"));
        JAGE_CHECK(runs(session, "spline.add", R"({"id":"aaaabb","stable":"0000000000000044","points":[[1290,16,1700],[1330,16,1730],[1370,16,1720]]})"));
        JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaabb","terrain":true,"width":24,"shoulder":16,"step":1})") && session.save_all(error));
    }
    const std::vector<float> far_bed = far_ground();
    JAGE_CHECK(near_ground() != near_original && far_bed != far_original);
    JAGE_CHECK(p::remove_file(p::join(world.tile(12, 12), jage::scene::kTerrainFile)));
    older_editor(world, 1, 0x99);
    ed::Session session;
    open(session, world);
    JAGE_CHECK(runs(session, "spline.point.move", R"({"id":"aaaaba","index":1,"position":[-60,16,330]})") && runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true})"));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(world.directory, "corridors.base"), bytes) && word(bytes, 4) == 3 && word(bytes, 8) == 2);
    if (bytes.size() > 12 + 2 * kEntry) JAGE_CHECK(word(bytes, 12 + 24) == 1 && word(bytes, 12 + kEntry + 24) == 0);
    JAGE_CHECK(runs(session, "entity.delete", R"({"ids":["aaaaba"]})") && near_ground() == near_original && far_ground() == far_bed);
    // its document opened: the other one is read now, and gives its own ground back
    rename_corridor(world, 12, 0x44);
    JAGE_CHECK(runs(session, "entity.delete", R"({"ids":["aaaabb"]})") && far_ground() == far_original && !p::exists(p::join(world.directory, "corridors.base")));
}

// A ground that cannot be read yet refuses the edit of the river, and is read at the next try.
JAGE_TEST(terrain_regions, a_point_edit_waits_until_an_older_corridors_ground_can_be_read) {
    terrain_test::World world("editor-terrain-corridor-again", 33, 2);
    const std::vector<float> original = heights_of(world);
    std::string error;
    {
        ed::Session session;
        open(session, world);
        JAGE_CHECK(runs(session, "spline.add", R"({"id":"aaaaca","stable":"0000000000000043","points":[[-110,10,320],[-20,10,320]]})"));
        JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaca","terrain":true,"width":6,"shoulder":4,"step":1,"mode":"Carve","depth":2})"));
        JAGE_CHECK(runs(session, "spline.add", R"({"id":"aaaacb","stable":"0000000000000044","points":[[-64,10,270],[-64,10,370]]})"));
        JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaacb","terrain":true,"width":8,"shoulder":4,"step":1,"mode":"Carve","depth":5})") && session.save_all(error));
    }
    older_editor(world, 1, 0x99);
    ed::Session session;
    open(session, world);
    const std::vector<float> bed = heights_of(world);
    const auto hash = world.hash();
    const auto edits = session.edit_count();
    for (int i = 0; i < 2; ++i) {
        const auto refused = session.run("spline.point.move", parse(R"({"id":"aaaaca","index":0,"position":[-110,10,340]})"));
        std::printf("    refused: %s\n", refused.error.c_str());
        JAGE_CHECK(!refused.ok && refused.error.find("open document") != std::string::npos && session.edit_count() == edits && world.hash() == hash);
    }
    rename_corridor(world, 12 + 24, 0x44);
    JAGE_CHECK(runs(session, "spline.point.move", R"({"id":"aaaaca","index":0,"position":[-110,10,340]})") && heights_of(world) != bed);
    // read before the move, so the old bed is the corridor's and no stroke: nothing is asked and everything comes back
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaca","terrain":true})") && runs(session, "entity.delete", R"({"ids":["aaaaca","aaaacb"]})") && heights_of(world) == original);
}

// strokes=drop takes the strokes of the corridor it is run on, and none of a road inside the river's box.
JAGE_TEST(terrain_regions, dropping_a_rivers_strokes_leaves_those_of_a_road_in_its_box) {
    terrain_test::World world("editor-terrain-corridor-drop", 33, 2);
    ed::Session session;
    open(session, world);
    JAGE_CHECK(runs(session, "spline.add", R"({"id":"aaaaba","stable":"0000000000000043","points":[[-118,16,266],[-10,16,374]]})"));
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"width":6,"shoulder":4,"step":1})"));
    JAGE_CHECK(runs(session, "spline.add", R"({"id":"aaaabb","stable":"0000000000000044","points":[[-116,16,364],[-70,16,364]]})"));
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaabb","terrain":true,"width":6,"shoulder":4,"step":1})"));
    constexpr std::size_t kRiver = 32 * 65 + 32, kRoad = 54 * 65 + 17;
    JAGE_CHECK(runs(session, "terrain.raise", R"({"x":32,"z":32,"radius":1.5,"strength":2,"falloff":"constant"})") && runs(session, "terrain.raise", R"({"x":17,"z":54,"radius":1.5,"strength":3,"falloff":"constant"})"));
    JAGE_CHECK(heights_of(world)[kRiver] == 18 && heights_of(world)[kRoad] == 19);
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"strokes":"drop"})"));
    std::printf("    river %.3f m, road %.3f m\n", static_cast<double>(heights_of(world)[kRiver]), static_cast<double>(heights_of(world)[kRoad]));
    JAGE_CHECK(heights_of(world)[kRiver] == 16 && heights_of(world)[kRoad] == 19);
}

// A wide point removed takes its whole old bed along: the reach of the old band comes from the lists before the edit.
JAGE_TEST(terrain_regions, a_removed_wide_point_leaves_no_bed_behind) {
    terrain_test::World world("editor-terrain-corridor-wide", 33, 2);
    ed::Session session;
    open(session, world);
    JAGE_CHECK(runs(session, "spline.add", R"({"id":"aaaaba","stable":"0000000000000043","points":[[-116,16,320],[-90,16,320],[-64,16,320],[-38,16,320],[-12,16,320]]})"));
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"widths":[4,4,30,4,4],"shoulder":6,"step":1})"));
    const std::vector<float> wide = heights_of(world);
    JAGE_CHECK(runs(session, "tool.spline", "{}") && runs(session, "spline.point.select", R"({"indices":[2],"mode":"replace"})") && ed::spline_tool_remove(session));
    const std::vector<float> after = heights_of(world);
    const auto edits = session.edit_count();
    JAGE_CHECK(after != wide && runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true})"));
    std::printf("    worst %.4f m from a whole application\n", static_cast<double>(worst_off(after, heights_of(world))));
    JAGE_CHECK(session.edit_count() == edits && heights_of(world) == after);
    JAGE_CHECK(session.undo().ok && heights_of(world) == wide);
}

// A bed that takes the river's width follows spline.point.width in the same undo step.
JAGE_TEST(terrain_regions, a_bed_follows_its_rivers_width_in_the_same_step) {
    terrain_test::World world("editor-terrain-corridor-river-width", 33, 2);
    ed::Session session;
    open(session, world);
    JAGE_CHECK(runs(session, "spline.add", R"({"id":"aaaaba","stable":"0000000000000043","points":[[-116,16,320],[-90,16,320],[-64,16,320],[-38,16,320],[-12,16,320]]})"));
    JAGE_CHECK(runs(session, "spline.sweep", R"({"id":"aaaaba","preset":"river"})") && runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"width":0,"shoulder":6,"step":1})"));
    const std::vector<float> before = heights_of(world);
    for (const char* call : {R"({"id":"aaaaba","index":2,"width":26})", R"({"id":"aaaaba","index":2,"width":5})"}) {
        JAGE_CHECK(runs(session, "spline.point.width", call));
        const std::vector<float> after = heights_of(world);
        const auto edits = session.edit_count();
        JAGE_CHECK(after != before && runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true})") && session.edit_count() == edits && heights_of(world) == after);
    }
    JAGE_CHECK(session.undo().ok && session.undo().ok && heights_of(world) == before);
}

// A pit dug into a raised bed ends at the world's lowest height when the bed goes, so the corridor can always be deleted.
JAGE_TEST(terrain_regions, a_stroke_beyond_the_worlds_heights_ends_at_them_and_the_corridor_deletes) {
    terrain_test::World world("editor-terrain-corridor-range", 33, 2);
    ed::Session session;
    open(session, world);
    JAGE_CHECK(runs(session, "spline.add", R"({"id":"aaaaba","stable":"0000000000000043","points":[[-100,16,290],[-60,16,300],[-20,16,290]]})"));
    JAGE_CHECK(runs(session, "spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"width":8,"shoulder":6,"step":1})"));
    JAGE_CHECK(runs(session, "terrain.lower", R"({"x":34,"z":22,"radius":1.5,"strength":15,"falloff":"constant"})") && heights_of(world)[kInBed] == 1);
    JAGE_CHECK(runs(session, "entity.delete", R"({"ids":["aaaaba"]})") && heights_of(world)[kInBed] == 0);
    JAGE_CHECK(session.undo().ok && heights_of(world)[kInBed] == 1);
}

JAGE_TEST(terrain_regions, region_and_stamp_commands_have_cli_help_mcp_twins_and_identical_files) {
    terrain_test::World cli("editor-region-cli"), mcp("editor-region-mcp");
    ed::Session session;
    open(session, mcp);
    ed::McpServer server(session);
    const std::string listed = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    struct Call { const char* name; const char* json; };
    const Call calls[] = {
        {"terrain.region.export", R"({"path":"region.r16","format":"raw","x":7,"z":7,"width":3,"depth":3})"},
        {"terrain.region.import", R"({"path":"region.r16","format":"raw","width":3,"depth":3})"},
        {"terrain.stamp.import", R"({"path":"region.r16","format":"raw","x":8,"z":8,"rotation":90,"scale":2,"strength":0.5,"blend":"replace"})"},
        {"terrain.changes", R"({})"},
        {"spline.add", R"({"id":"aaaaba","stable":"0000000000000042","position":[-64,24,320],"points":[[-32,0,-32],[32,0,32]]})"},
        {"spline.corridor.apply", R"({"id":"aaaaba","terrain":true,"width":16,"shoulder":8,"step":4})"},
    };
    std::string error;
    for (const Call& call : calls) {
        const auto* command = ed::find_editor_command(call.name);
        JAGE_CHECK(command != nullptr && command->needs_scene);
        JAGE_CHECK(listed.find(std::string("\"name\":\"") + call.name + "\"") != std::string::npos);
        p::ProcessResult help;
        const std::array<std::string_view, 3> help_args{"edit", "help", call.name};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, help_args, help));
        JAGE_CHECK(help.stdout_text.find(std::string("usage: jage edit ") + call.name) != std::string::npos);
        if (std::string_view(call.name) == "terrain.region.import") {
            for (const auto* world : {&cli, &mcp}) {
                const auto path = p::join(world->folder, "region.r16");
                tr::Heightmap map;
                JAGE_CHECK(tr::read_heightmap(path, tr::TileFormat::Raw, map, error));
                map.codes = {96, 104, 112, 120, 128, 136, 144, 152, 160};
                JAGE_CHECK(tr::write_heightmap(path, tr::TileFormat::Raw, map, error));
            }
            const auto hash = mcp.hash();
            const auto edits = session.edit_count();
            JAGE_CHECK(!session.run(call.name, parse(R"({"path":"region.r16","format":"raw","width":4})")).ok);
            JAGE_CHECK(mcp.hash() == hash && session.edit_count() == edits);
        }
        if (std::string_view(call.name).starts_with("terrain.") && std::string_view(call.name) != "terrain.changes")
            JAGE_CHECK(help.stdout_text.find("path (string, required)") != std::string::npos);
        if (std::string_view(call.name) == "spline.corridor.apply") JAGE_CHECK(help.stdout_text.find("terrain (bool") != std::string::npos);
        const auto before = mcp.hash();
        const auto edits = session.edit_count();
        const j::Value params = parse(call.json);
        std::vector<std::string> args{"edit", call.name, "--project", cli.folder, "--scene", "world"};
        for (const auto& [key, value] : params.as_object()) {
            std::string text = j::write_line(value);
            text.pop_back();
            args.push_back(key + "=" + text);
        }
        const std::vector<std::string_view> views(args.begin(), args.end());
        p::ProcessResult output;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, views, output));
        const std::string reply = server.handle(std::string(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":")") + call.name + R"(","arguments":)" + call.json + "}}");
        const j::Value response = parse(reply);
        const auto* content = response.find("result") != nullptr ? response.find("result")->find("content") : nullptr;
        JAGE_CHECK(content != nullptr && reply.find("\"isError\":false") != std::string::npos);
        if (content != nullptr && !content->as_array().empty()) {
            j::Value actual = parse(content->as_array()[0].find("text")->as_string());
            j::Value expected = parse(output.stdout_text);
            (void)actual.erase("edits"); (void)expected.erase("edits");
            JAGE_CHECK(j::write(actual) == j::write(expected));
        }
        if (std::string_view(call.name) == "terrain.region.import" || std::string_view(call.name) == "terrain.stamp.import") {
            const auto after = mcp.hash();
            JAGE_CHECK(after != before && session.edit_count() == edits + 1);
            JAGE_CHECK(session.undo().ok && mcp.hash() == before);
            JAGE_CHECK(session.redo().ok && mcp.hash() == after);
        }
        JAGE_CHECK(session.save_all(error) && cli.hash() == mcp.hash());
    }
    tr::ValidateReport report;
    JAGE_CHECK(tr::validate_world(mcp.project, "world", 1, report, error) && report.ok());
}
