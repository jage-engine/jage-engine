// Areas of ground laid down elsewhere with their objects, one undo step over many files (manual 42, "Copying areas").
#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../src/terrain_copy_objects.hpp"
#include "../src/terrain_unsaved.hpp"
#include "edit_fixture.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/schema/schema.hpp"
#include "jage/terrain/copy.hpp"
#include "jage/test/timing.hpp"

struct TerrainCopyNames {
    jage::schema::EntityRef local{}, stable{}, outside{};
};
JAGE_COMPONENT(TerrainCopyNames, 1) {
    JAGE_FIELD(local);
    JAGE_FIELD(stable);
    JAGE_FIELD(outside);
}

namespace {
namespace ed = jage::editor;
namespace geo = jage::core::geo;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;
namespace tr = jage::terrain;

j::Value json(std::string_view text) {
    j::Value v;
    j::ParseError why;
    JAGE_CHECK(j::parse(text, v, why));
    return v;
}
j::Value numbers(std::initializer_list<double> values) {
    j::Array a;
    for (const double v : values) a.emplace_back(v);
    return j::Value(std::move(a));
}
j::Value text(std::string value) { return j::Value(std::move(value)); }

sc::Document loaded(const terrain_test::World& w, std::uint32_t x, std::uint32_t z) {
    sc::Document d;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(d.load(w.tile(x, z), issues) && issues.empty());
    return d;
}
void saved(const terrain_test::World& w, std::uint32_t x, std::uint32_t z, sc::Document& d) {
    std::vector<sc::Issue> issues;
    JAGE_CHECK(d.save(w.tile(x, z), issues, false) && issues.empty());
}
sc::LocalId made(sc::Document& d, std::string_view name, sc::LocalId parent, double x, double y, double z) {
    const sc::Result r = sc::apply(d, sc::cmd_create(name, parent));
    JAGE_CHECK(r.ok && sc::apply(d, sc::cmd_set_component(r.created, "Transform", j::Value(j::Object{{"position", numbers({x, y, z})}}))).ok);
    return r.created;
}

// 2 x 2 chunks of 16 quads of 4 m from (-128, 256), 10 m high, the last chunk a plateau of 20 m. In the first: Crate at sample (6, 6) with a child
// 1.5 m over the ground, a river's spline at (10, 10), both inside the square of samples 4 to 12, and Post at (1, 1) outside it.
struct Area {
    terrain_test::World w;
    sc::LocalId crate, river, post;
    std::uint64_t crate_id = 0, river_id = 0, post_id = 0;
    jage::core::Sha256 before;
    explicit Area(std::string_view tag) : w(tag, 17, 2) {
        tr::Stroke plateau;
        plateau.brush = tr::Brush::Flatten;
        plateau.x = plateau.z = 24; plateau.radius = 40; plateau.height = 20; plateau.strength = 1; plateau.falloff = tr::Falloff::Constant;
        (void)w.apply(plateau);
        sc::Document d = loaded(w, 0, 0);
        crate = made(d, "Crate", {}, -104, 11.5, 280);
        (void)made(d, "Lid", crate, 0, 2, 0);
        river = made(d, "River", {}, -88, 10.25, 296);
        post = made(d, "Post", {}, -124, 10, 260);
        crate_id = d.find(crate)->stable; river_id = d.find(river)->stable; post_id = d.find(post)->stable;
        JAGE_CHECK(sc::apply(d, sc::cmd_set_component(crate, "TerrainCopyNames", j::Value(j::Object{{"local", text(river.str())}, {"stable", text(sc::stable_ref_text(river_id))}, {"outside", text(post.str())}}))).ok);
        JAGE_CHECK(sc::apply(d, sc::cmd_set_component(post, "TerrainCopyNames", j::Value(j::Object{{"local", text(crate.str())}}))).ok);
        JAGE_CHECK(sc::apply(d, sc::cmd_set_component(river, "SplineCorridor", j::Value(j::Object{{"world", text("world")}}))).ok);
        saved(w, 0, 0, d);
        before = w.hash();
    }
};
constexpr std::string_view kTurned = R"({"region":{"outline":[[4,4],[12,4],[12,12],[4,12]]},"target_x":24,"target_z":24,"angle":30,"falloff":4,"height_offset":5,"objects":"copy"})";
constexpr std::string_view kMoved = R"({"rect":{"x":4,"z":4,"width":9,"depth":9},"target_x":24,"target_z":24,"angle":90,"paint":false,"holes":false,"objects":"move"})";

void open(ed::Session& s, const terrain_test::World& w, bool streamed) {
    std::string error;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(w.folder, error) && s.open_scene("world", error) != nullptr);
    if (streamed) (void)s.begin_world_editing("world");
}
jage::core::Sha256 on_disk(ed::Session& s, const terrain_test::World& w) {
    std::string error;
    const bool ok = s.save_all(error);
    if (!ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok);
    return w.hash();
}
const sc::Entity* named(const sc::Document& d, std::string_view name, std::uint64_t not_stable = 0) {
    for (const sc::LocalId id : d.all()) if (const sc::Entity* e = d.find(id); e->name == name && e->stable != not_stable) return e;
    return nullptr;
}
std::string name_in(const sc::Entity& e, const char* field) {
    const auto it = e.components.find("TerrainCopyNames");
    const j::Value* v = it != e.components.end() ? it->second.find(field) : nullptr;
    return v != nullptr && v->type() == j::Type::String ? v->as_string() : std::string();
}
double at(const j::Value& component, const char* field, std::size_t i) {
    const j::Value* v = component.find(field);
    JAGE_CHECK(v != nullptr && v->type() == j::Type::Array && v->as_array().size() > i);
    return v != nullptr && v->type() == j::Type::Array && v->as_array().size() > i ? v->as_array()[i].as_double() : 1e30;
}
bool near(double a, double b, double within = 1e-5) { return std::fabs(a - b) <= within; }

// A session as a window has it: long work goes on jobs, and the frames take it in.
struct Frames {
    ed::Session& s;
    bool started = jage::jobs::started();
    explicit Frames(ed::Session& session) : s(session) { if (!started) jage::jobs::start(); s.frame_loop = s.watch_in_background = true; }
    ~Frames() { s.finish_background(); s.frame_loop = s.watch_in_background = false; if (!started) jage::jobs::stop(); }
    void until_done() {
        for (const jage::test::HangDeadline end(60); !s.files_running().empty() && end.open(); p::sleep_ns(1'000'000)) s.tick(0.016f);
        JAGE_CHECK(s.files_running().empty());
    }
    ed::CommandResult ended(ed::CommandResult r) {
        if (r.later == nullptr) return r;
        ed::CommandResult out = ed::CommandResult::fail("no answer");
        for (const jage::test::HangDeadline end(60); !r.later(s, out) && end.open(); p::sleep_ns(1'000'000)) s.tick(0.016f);
        return out;
    }
};
}  // namespace

JAGE_TEST(terrain_copy, copied_objects_follow_the_ground_with_ids_and_names_of_their_own_and_undo_restores_every_file) {
    const Area area("terrain-copy-objects");
    const terrain_test::World& w = area.w;
    ed::Session s;
    open(s, w, false);
    const std::string log = p::join(w.folder, "copy.jsonl");
    s.set_command_log(log);
    const ed::CommandResult r = s.run("terrain.copy", json(kTurned));
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && r.later == nullptr && r.value.find("objects")->as_int() == 2 && r.value.find("heights")->as_int() > 0);
    s.set_command_log({});
    const auto after = on_disk(s, w);
    JAGE_CHECK(after != area.before);

    const sc::Document there = loaded(w, 1, 1);
    const sc::Entity *crate = named(there, "Crate"), *river = named(there, "River");
    JAGE_CHECK(crate != nullptr && river != nullptr && there.roots().size() == 2);
    if (crate == nullptr || river == nullptr) return;
    JAGE_CHECK(crate->stable != area.crate_id && river->stable != area.river_id && crate->children.size() == 1);
    // names inside the set follow the copies, the one of an object that stays is written for the whole world
    JAGE_CHECK(name_in(*crate, "local") == river->id.str() && name_in(*crate, "stable") == sc::stable_ref_text(river->stable) && name_in(*crate, "outside") == sc::stable_ref_text(area.post_id));
    // the copy keeps no ground of the corridor it was copied from
    const j::Value* corridor_world = river->components.at("SplineCorridor").find("world");
    JAGE_CHECK(corridor_world == nullptr || corridor_world->as_string().empty());
    // 10 m of ground and 5 more, and as far over it as before
    const j::Value& pose = crate->components.at("Transform");
    JAGE_CHECK(near(at(pose, "position", 1), 16.5, 0.13) && near(at(river->components.at("Transform"), "position", 1), 15.25, 0.13));
    JAGE_CHECK(near(at(pose, "position", 0), -32 + 4 * (-2 * std::cos(0.5235987755982988) + 2 * std::sin(0.5235987755982988))) && near(at(pose, "position", 2), 352 + 4 * (-2 * std::sin(0.5235987755982988) - 2 * std::cos(0.5235987755982988)), 1e-4));
    JAGE_CHECK(near(at(pose, "rotation", 1), -std::sin(0.2617993877991494)) && near(at(pose, "rotation", 3), std::cos(0.2617993877991494)));
    tr::ValidateReport report;
    tr::validate_tiles(w.directory, "world", w.terrain, w.grid, 0, report);
    JAGE_CHECK(report.ok() && report.samples_differing == 0 && report.borders_equal == 4 && report.corners_equal == 1);

    JAGE_CHECK(s.undo().ok && on_disk(s, w) == area.before);
    JAGE_CHECK(s.redo().ok && on_disk(s, w) == after);

    // the same copy again: every object of the world still has an id of its own
    JAGE_CHECK(s.run("terrain.copy", json(kTurned)).ok);
    (void)on_disk(s, w);
    std::set<std::uint64_t> ids;
    std::size_t objects = 0;
    for (std::uint32_t z = 0; z < 2; ++z) for (std::uint32_t x = 0; x < 2; ++x) { const sc::Document d = loaded(w, x, z); for (const sc::LocalId id : d.all()) { ids.insert(d.find(id)->stable); ++objects; } }
    JAGE_CHECK(objects == 4 + 2 * 3 && ids.size() == objects);

    // the log's line makes the same files in the same world elsewhere, ids included
    terrain_test::World other("terrain-copy-replay", 17, 2);
    JAGE_CHECK(s.undo().ok && s.undo().ok && on_disk(s, w) == area.before);
    for (std::uint32_t z = 0; z < 2; ++z)
        for (std::uint32_t x = 0; x < 2; ++x)
            for (const std::string& folder : {std::string(), std::string("objects")}) {
                const auto below = [&](const std::string& tile) { return folder.empty() ? tile : p::join(tile, folder); };
                const std::string from = below(w.tile(x, z)), to = below(other.tile(x, z));
                std::vector<p::FileInfo> files;
                std::vector<std::uint8_t> bytes;
                if (!p::exists(from)) continue;
                JAGE_CHECK(p::list_directory(from, files) && p::create_directories(to));
                for (const p::FileInfo& f : files) if (!f.directory) JAGE_CHECK(p::read_file(p::join(from, f.name), bytes) && p::write_file(p::join(to, f.name), bytes));
            }
    JAGE_CHECK(other.hash() == area.before);
    ed::Session again;
    open(again, other, false);
    std::size_t applied = 0;
    std::string error;
    JAGE_CHECK(again.replay(log, applied, error) && applied == 1 && on_disk(again, other) == after);
}

JAGE_TEST(terrain_copy, a_building_over_a_cliff_keeps_its_shape_and_the_plants_beside_it_follow_the_ground) {
    terrain_test::World w("terrain-copy-building", 17, 2);
    tr::Stroke cliff;
    cliff.brush = tr::Brush::Flatten;
    cliff.x = 11; cliff.z = 8; cliff.radius = 11; cliff.height = 18; cliff.strength = 1; cliff.falloff = tr::Falloff::Constant;
    (void)w.apply(cliff);
    // the deck and the wall start the building, the foot and the tree touch it, the fern touches the tree alone, the rock lies in the soft edge;
    // the stone and the slab have their origin 2 m below the ground, the slab in the soft edge
    struct Part { const char* name; double x, z, y; std::array<double, 3> center, size; };  // y: metres, or as deep below the ground as it says (0, -2)
    const std::array<Part, 8> parts{{{"Deck", 7.5, 8, 22, {0, 0, 0}, {8, 0.5, 8}}, {"Wall", 8.6, 8, 22.25, {0, 0.5, 0}, {1, 1, 8}}, {"Foot", 7, 8.5, 10, {0, 6, 0}, {1, 12, 1}},
        {"Tree", 8.3, 7.1, 0, {0, 5, 0}, {3, 14, 3}}, {"Fern", 8.4, 6.6, 0, {0, 0.2, 0}, {0.4, 0.4, 0.4}}, {"Rock", 4.3, 8, 10, {0, 6, 0}, {28, 12.5, 1}},
        {"Stone", 8.5, 9.6, -2, {0, 1, 0}, {0.4, 2, 0.4}}, {"Slab", 4.3, 6, -2, {0, 1, 0}, {0.4, 2, 0.4}}}};
    const tr::CopySpec spec = [] {
        tr::CopySpec c;
        c.polygon.outline = {{4, 4}, {12, 4}, {12, 12}, {4, 12}};
        c.target_x = c.target_z = 24; c.angle = 30; c.falloff = 4; c.height_offset = 5;
        return c;
    }();
    std::vector<tr::CopyPoint> points;
    for (const Part& part : parts) points.push_back({part.x, part.z});
    tr::CopyResult copy;
    std::string error;
    JAGE_CHECK(tr::prepare_copy(w.directory, w.terrain, w.grid, spec, copy, error, nullptr, points));
    sc::Document d = loaded(w, 0, 0);
    std::array<double, 8> stood{};
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const Part& part = parts[i];
        stood[i] = part.y > 0 ? part.y : static_cast<double>(points[i].before) + part.y;
        const sc::LocalId id = made(d, part.name, {}, -128 + 4 * part.x, stood[i], 256 + 4 * part.z);
        const auto triple = [](const std::array<double, 3>& v) { return numbers({v[0], v[1], v[2]}); };
        JAGE_CHECK(sc::apply(d, sc::cmd_set_component(id, "Collider", j::Value(j::Object{{"shape", text("Box")}, {"center", triple(part.center)}, {"size", triple(part.size)}}))).ok);
    }
    saved(w, 0, 0, d);
    // what each would move by with the ground under it: the turned samples cut the cliff differently, and the edge takes the rock down
    const auto shift = [&](std::size_t i) { return static_cast<double>(points[i].after) - static_cast<double>(points[i].before); };
    for (std::size_t i = 0; i < parts.size(); ++i) std::printf("    %s: %.2f m with its ground, %.2f of them by the edge\n", parts[i].name, shift(i), static_cast<double>(points[i].change));
    JAGE_CHECK(std::fabs(shift(1) - shift(0)) > 0.1 && std::fabs(shift(4) - 5) > 0.05 && std::fabs(shift(5) - 5) > 0.3 && std::fabs(shift(6) - 5) > 0.05 && std::fabs(shift(7) - 5) > 0.3);
    for (std::size_t i = 0; i < 5; ++i) JAGE_CHECK(near(static_cast<double>(points[i].change), 0, 1e-4));

    ed::Session s;
    open(s, w, false);
    const ed::CommandResult r = s.run("terrain.copy", json(kTurned));
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && r.value.find("objects")->as_int() == 8 && r.value.find("buildings")->as_int() == 1);
    (void)on_disk(s, w);
    const sc::Document there = loaded(w, 1, 1);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const sc::Entity* e = named(there, parts[i].name);
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) continue;
        const double moved = at(e->components.at("Transform"), "position", 1) - stood[i];
        std::printf("    %s moved %.4f m\n", parts[i].name, moved);
        JAGE_CHECK(near(moved, i < 4 || i == 6 ? 5 : shift(i), 1e-3));
    }
}

JAGE_TEST(terrain_copy, a_building_over_a_hole_shrinks_around_its_own_lowest_part) {
    terrain_test::World w("terrain-copy-entrance", 17, 2);
    tr::Stroke hole;
    hole.brush = tr::Brush::Hole;
    hole.x = hole.z = 8; hole.radius = 16; hole.strength = 1; hole.falloff = tr::Falloff::Constant;
    (void)w.apply(hole);
    // two pieces of a cave entrance that touch, the middle of the ground under both is gone
    sc::Document d = loaded(w, 0, 0);
    for (const auto& [name, y] : {std::pair{"Sill", 100.0}, std::pair{"Arch", 104.0}}) {
        const sc::LocalId id = made(d, name, {}, -96, y, 288);
        JAGE_CHECK(sc::apply(d, sc::cmd_set_component(id, "Collider", j::Value(j::Object{{"shape", text("Box")}, {"center", numbers({0, 2, 0})}, {"size", numbers({6, 4, 2})}}))).ok);
    }
    saved(w, 0, 0, d);
    ed::Session s;
    open(s, w, false);
    const ed::CommandResult r = s.run("terrain.copy", json(R"({"rect":{"x":4,"z":4,"width":9,"depth":9},"target_x":24,"target_z":24,"angle":0,"scale":0.5,"height_offset":5,"objects":"copy"})"));
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && r.value.find("buildings")->as_int() == 1 && r.value.find("objects_off_ground")->as_int() == 2);
    (void)on_disk(s, w);
    const sc::Document there = loaded(w, 1, 1);
    const sc::Entity *sill = named(there, "Sill"), *arch = named(there, "Arch");
    JAGE_CHECK(sill != nullptr && arch != nullptr);
    if (sill == nullptr || arch == nullptr) return;
    const double low = at(sill->components.at("Transform"), "position", 1), high = at(arch->components.at("Transform"), "position", 1);
    std::printf("    from 100 and 104 m to %.3f and %.3f m\n", low, high);
    JAGE_CHECK(near(low, 105) && near(high, 107));
}

JAGE_TEST(terrain_copy, a_trigger_volume_is_no_wall_and_a_shape_of_brushes_is_one) {
    terrain_test::World w("terrain-copy-zone", 17, 2);
    tr::Stroke cliff;
    cliff.brush = tr::Brush::Flatten;
    cliff.x = 11; cliff.z = 8; cliff.radius = 11; cliff.height = 18; cliff.strength = 1; cliff.falloff = tr::Falloff::Constant;
    (void)w.apply(cliff);
    tr::CopySpec spec;
    spec.polygon.outline = {{4, 4}, {12, 4}, {12, 12}, {4, 12}};
    spec.target_x = spec.target_z = 24; spec.angle = 30; spec.falloff = 4; spec.height_offset = 5;
    // a quest zone 60 m wide over the slope with a lantern and a fern in it; two cubes of the editor beside each other in the air, one over the slope
    std::vector<tr::CopyPoint> points{{8, 8}, {8.6, 7.4}, {8.4, 6.6}, {7.5, 9.5}, {7.75, 9.5}};
    tr::CopyResult copy;
    std::string error;
    JAGE_CHECK(tr::prepare_copy(w.directory, w.terrain, w.grid, spec, copy, error, nullptr, points));
    const char* const names[] = {"Zone", "Lantern", "Fern", "Cube", "Cube 2"};
    const double over[] = {5, 3, 0, 0, 0};
    double stood[5];
    sc::Document d = loaded(w, 0, 0);
    for (std::size_t i = 0; i < 5; ++i) {
        stood[i] = i < 3 ? static_cast<double>(points[i].before) + over[i] : 30;
        const sc::LocalId id = made(d, names[i], {}, -128 + 4 * points[i].x, stood[i], 256 + 4 * points[i].z);
        if (i < 3) {
            const double size = i == 0 ? 60 : 0.4, tall = i == 0 ? 20 : 0.4;
            JAGE_CHECK(sc::apply(d, sc::cmd_set_component(id, "Collider", j::Value(j::Object{{"shape", text("Box")}, {"size", numbers({size, tall, size})}, {"trigger", j::Value(i == 0)}}))).ok);
        } else {
            JAGE_CHECK(sc::apply(d, sc::cmd_set_component(id, "CsgCombine", j::Value(j::Object{}))).ok);
            const sc::LocalId brush = made(d, "Box", id, 0, 0.5, 0);
            JAGE_CHECK(sc::apply(d, sc::cmd_set_component(brush, "CsgBrush", j::Value(j::Object{{"shape", text("Box")}, {"size", numbers({1, 1, 1})}}))).ok);
        }
    }
    saved(w, 0, 0, d);
    const auto shift = [&](std::size_t i) { return static_cast<double>(points[i].after) - static_cast<double>(points[i].before); };
    for (std::size_t i = 0; i < 5; ++i) std::printf("    %s: %.2f m with its ground\n", names[i], shift(i));
    JAGE_CHECK(std::fabs(shift(2) - 5) > 0.05 && std::fabs(shift(3) - shift(4)) > 0.05);

    ed::Session s;
    open(s, w, false);
    const ed::CommandResult r = s.run("terrain.copy", json(kTurned));
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && r.value.find("objects")->as_int() == 5);
    std::printf("    %d buildings\n", static_cast<int>(r.value.find("buildings")->as_int()));
    JAGE_CHECK(r.value.find("buildings")->as_int() == 1);
    (void)on_disk(s, w);
    const sc::Document there = loaded(w, 1, 1);
    for (std::size_t i = 0; i < 5; ++i) {
        const sc::Entity* e = named(there, names[i]);
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) continue;
        const double moved = at(e->components.at("Transform"), "position", 1) - stood[i];
        std::printf("    %s moved %.4f m\n", names[i], moved);
        JAGE_CHECK(near(moved, i < 3 ? shift(i) : 5, 1e-3));
    }
}

JAGE_TEST(terrain_copy, a_project_whose_asset_list_does_not_read_is_copied_and_its_models_are_counted) {
    terrain_test::World w("terrain-copy-unlisted", 17, 2);
    sc::Document d = loaded(w, 0, 0);
    for (const auto& [name, x] : {std::pair{"Lamp", -100.0}, std::pair{"Sign", -92.0}})
        JAGE_CHECK(sc::apply(d, sc::cmd_set_component(made(d, name, {}, x, 14, 288), "MeshRenderer", j::Value(j::Object{{"mesh", text("a100000000000001")}}))).ok);
    saved(w, 0, 0, d);
    ed::Session s;
    open(s, w, false);
    std::string list, error;
    JAGE_CHECK(jage::assets::manifest_file(*w.project.resolved_root(), list, error) && p::create_directories(p::join(w.folder, "assets")) && p::write_text(list, "{\"entries\": ["));
    struct Said {
        std::string text;
        jage::core::DiagnosticSink sink;
        void* user;
    } said{{}, nullptr, nullptr};
    said.sink = jage::core::diagnostic_sink(&said.user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& what, void* to) {
        Said& out = *static_cast<Said*>(to);
        if (what.subsystem == "terrain") out.text += what.message;
        else if (out.sink != nullptr) out.sink(what, out.user);
    }, &said);
    const ed::CommandResult r = s.run("terrain.copy", json(kTurned));
    jage::core::set_diagnostic_sink(said.sink, said.user);
    std::printf("    %s%s\n", r.error.c_str(), said.text.c_str());
    JAGE_CHECK(r.ok && r.value.find("objects")->as_int() == 2 && r.value.find("buildings")->as_int() == 0 && r.value.find("objects_unmeasured")->as_int() == 2);
    JAGE_CHECK(said.text.find(p::file_name(list)) != std::string::npos);
    (void)on_disk(s, w);
    const sc::Document there = loaded(w, 1, 1);
    JAGE_CHECK(there.roots().size() == 2);
}

JAGE_TEST(terrain_copy, moved_objects_keep_their_ids_and_the_names_others_have_for_them_in_a_streamed_world) {
    const Area area("terrain-copy-move");
    const terrain_test::World& w = area.w;
    ed::Session s;
    open(s, w, true);
    const ed::CommandResult r = s.run("terrain.copy", json(kMoved));
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && r.value.find("objects")->as_int() == 2 && s.world_editing()->undo.size() == 1);
    JAGE_CHECK(on_disk(s, w) != area.before);
    const sc::Document here = loaded(w, 0, 0), there = loaded(w, 1, 1);
    const sc::Entity *post = here.find(area.post), *crate = named(there, "Crate"), *river = named(there, "River");
    JAGE_CHECK(here.entity_count() == 1 && there.entity_count() == 3 && post != nullptr && crate != nullptr && river != nullptr);
    if (post == nullptr || crate == nullptr || river == nullptr) return;
    JAGE_CHECK(crate->stable == area.crate_id && river->stable == area.river_id && name_in(*crate, "local") == river->id.str() && name_in(*crate, "outside") == sc::stable_ref_text(area.post_id));
    JAGE_CHECK(name_in(*post, "local") == sc::stable_ref_text(area.crate_id) && river->components.at("SplineCorridor").find("world") != nullptr);
    // a quarter turn takes sample (6, 6) to (26, 22), with no offset onto 10 m of copied ground
    const j::Value& pose = crate->components.at("Transform");
    JAGE_CHECK(at(pose, "position", 0) == -24 && at(pose, "position", 1) == 11.5 && at(pose, "position", 2) == 344);
    JAGE_CHECK(s.undo().ok && s.world_editing()->undo.empty() && on_disk(s, w) == area.before);
    JAGE_CHECK(s.redo().ok && loaded(w, 1, 1).entity_count() == 0 && on_disk(s, w) != area.before && loaded(w, 1, 1).entity_count() == 3);
    JAGE_CHECK(s.undo().ok && on_disk(s, w) == area.before);
}

JAGE_TEST(terrain_copy, every_kind_of_pose_turns_with_the_ground) {
    terrain_test::World w("terrain-copy-poses", 17, 2);
    std::string error;
    std::vector<sc::Issue> issues;
    const geo::LocalFrame frame = geo::enu_frame_at(jage::core::Vec3d{3678000, 1177000, 5055000});
    sc::Document world;
    JAGE_CHECK(world.load(w.directory, issues));
    const sc::Result origin = sc::apply(world, sc::cmd_create("Origin", {}));
    JAGE_CHECK(origin.ok && sc::apply(world, sc::cmd_set_component(origin.created, "WorldOrigin", j::Value(j::Object{{"frame_ecef", numbers({3678000, 1177000, 5055000})}}))).ok && world.save(w.directory, issues, false));
    JAGE_CHECK(w.project.add_document("crate", "prefab", false, false, &error));
    sc::Document model;
    model.set_kind(sc::DocumentKind::Prefab);
    (void)made(model, "Crate", {}, 0, 0, 0);
    JAGE_CHECK(w.project.save_document("crate", model, issues, error) && w.project.save(error));

    // all four over sample (6, 8), 2 m above the ground
    const jage::core::Vec3d stood = geo::from_local(frame, jage::core::Vec3d{-104, 12, 288});
    sc::Document d = loaded(w, 0, 0);
    const sc::LocalId station = sc::apply(d, sc::cmd_create("Station", {})).created, radar = made(d, "Radar", {}, -104, 12, 288), sheared = sc::apply(d, sc::cmd_create("Sheared", {})).created;
    for (const sc::LocalId id : {station, radar}) JAGE_CHECK(sc::apply(d, sc::cmd_set_component(id, "WorldPosition", j::Value(j::Object{{"ecef", numbers({stood.x, stood.y, stood.z})}, {"rotation", numbers({0, 0, 0, 1})}}))).ok);
    JAGE_CHECK(sc::apply(d, sc::cmd_set_component(sheared, "AffineTransform", j::Value(j::Object{{"matrix", numbers({1, 0, 0.5, 0, 1, 0, 0, 0, 1, -104, 12, 288})}}))).ok);
    const sc::Result crate = sc::apply(d, sc::cmd_instantiate_prefab("Instance", "prefabs/crate", {}));
    JAGE_CHECK(crate.ok && sc::apply(d, sc::cmd_set_override(crate.created, "Transform/position", numbers({-104, 12, 288}))).ok);
    saved(w, 0, 0, d);

    ed::Session s;
    open(s, w, true);
    ed::CommandResult r = s.run("terrain.copy", json(R"({"rect":{"x":4,"z":4,"width":9,"depth":9},"target_x":24,"target_z":24,"angle":90,"scale":1,"objects":"copy"})"));
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && r.value.find("objects")->as_int() == 4);
    (void)on_disk(s, w);
    const sc::Document there = loaded(w, 1, 1);
    const sc::Entity *a = named(there, "Station"), *b = named(there, "Sheared"), *c = named(there, "Instance"), *e = named(there, "Radar");
    JAGE_CHECK(a != nullptr && b != nullptr && c != nullptr && c->prefab != nullptr && e != nullptr);
    if (a == nullptr || b == nullptr || c == nullptr || c->prefab == nullptr || e == nullptr) return;
    // sample (24, 22): x -32, z 344
    const j::Value& earth = a->components.at("WorldPosition");
    const jage::core::Vec3d landed{at(earth, "ecef", 0), at(earth, "ecef", 1), at(earth, "ecef", 2)}, local = geo::to_local(frame, landed);
    JAGE_CHECK(near(local.x, -32, 1e-6) && near(local.y, 12, 1e-6) && near(local.z, 344, 1e-6));
    const auto in_world = [&](const jage::core::Vec3d& at_ecef, const jage::core::Quatd& q) { return geo::mul(geo::transfer_rotation(geo::enu_frame_at(at_ecef), frame), q); };
    const double h = std::sqrt(0.5);
    const jage::core::Quatd turned = in_world(landed, {at(earth, "rotation", 0), at(earth, "rotation", 1), at(earth, "rotation", 2), at(earth, "rotation", 3)}), wanted = geo::mul(jage::core::Quatd{0, -h, 0, h}, in_world(stood, {}));
    JAGE_CHECK(near(std::fabs(turned.x * wanted.x + turned.y * wanted.y + turned.z * wanted.z + turned.w * wanted.w), 1, 1e-12));
    // the one with a Transform keeps the pair: both say where it stands now
    JAGE_CHECK(!a->components.contains("Transform"));
    const j::Value &placed = e->components.at("Transform"), &beside = e->components.at("WorldPosition");
    for (std::size_t i = 0; i < 3; ++i) JAGE_CHECK(at(beside, "ecef", i) == at(earth, "ecef", i) && near(at(placed, "position", i), std::array<double, 3>{-32, 12, 344}[i], 1e-4));
    JAGE_CHECK(near(at(placed, "rotation", 1), -h, 1e-4) && near(at(placed, "rotation", 3), h, 1e-4));
    const std::array<double, 12> matrix{-0.5, 0, 1, 0, 1, 0, -1, 0, 0, -32, 12, 344};
    for (std::size_t i = 0; i < matrix.size(); ++i) JAGE_CHECK(at(b->components.at("AffineTransform"), "matrix", i) == matrix[i]);
    JAGE_CHECK(!c->components.contains("Transform"));
    for (const sc::Override& o : c->prefab->overrides) if (o.path == "Transform/position") JAGE_CHECK(o.value.as_array()[0].as_double() == -32 && o.value.as_array()[1].as_double() == 12 && o.value.as_array()[2].as_double() == 344);
    JAGE_CHECK(std::any_of(c->prefab->overrides.begin(), c->prefab->overrides.end(), [&](const sc::Override& o) { return o.path == "Transform/rotation" && near(o.value.as_array()[1].as_double(), -h, 1e-7); }));

    // an object that would leave the world stops the copy, by its name
    const auto stands = w.hash();
    r = s.run("terrain.copy", json(R"({"rect":{"x":4,"z":4,"width":9,"depth":9},"target_x":-1,"target_z":8,"objects":"move"})"));
    JAGE_CHECK(!r.ok && r.error.find("would land outside the world") != std::string::npos && on_disk(s, w) == stands);
}

JAGE_TEST(terrain_copy, a_write_that_fails_leaves_every_file_and_document_as_it_was) {
    const Area area("terrain-copy-fails");
    const terrain_test::World& w = area.w;
    ed::Session s;
    open(s, w, true);
    ed::TerrainUnsaved* const kept = ed::terrain_unsaved(s);
    JAGE_CHECK(kept != nullptr);
    kept->before_files = [](std::string& why) { why = "the disk is full"; return false; };
    ed::CommandResult r = s.run("terrain.copy", json(kMoved));
    JAGE_CHECK(!r.ok && r.error.find("the disk is full") != std::string::npos && s.world_editing()->undo.empty() && w.hash() == area.before);
    // another program writes one of the tiles between the reading and the writing
    const std::string tile = p::join(w.tile(1, 1), tr::kSculptFile);
    std::vector<std::uint8_t> own, theirs{1, 2, 3};
    const bool had = p::exists(tile);
    if (had) JAGE_CHECK(p::read_file(tile, own));
    kept->before_files = [&](std::string&) { return p::write_file(tile, theirs); };
    r = s.run("terrain.copy", json(kMoved));
    JAGE_CHECK(!r.ok && s.world_editing()->undo.empty());
    JAGE_CHECK(had ? p::write_file(tile, own) : p::remove_file(tile));
    JAGE_CHECK(w.hash() == area.before);
    kept->before_files = nullptr;
    // nothing of it stands in the way of the next one
    r = s.run("terrain.copy", json(kMoved));
    JAGE_CHECK(r.ok && on_disk(s, w) != area.before && s.undo().ok && on_disk(s, w) == area.before);
}

// Bug: without an open world an object file another program changed meanwhile was written over, and one it added was removed
JAGE_TEST(terrain_copy, object_files_another_program_changed_or_added_meanwhile_stay_and_the_copy_is_refused) {
    enum class Theirs { Changed, Added, Linked };
    for (const Theirs theirs : {Theirs::Changed, Theirs::Added, Theirs::Linked}) {
        const Area area("terrain-copy-others");
        const terrain_test::World& w = area.w;
        const std::string post = p::join(w.tile(0, 0), "objects/" + area.post.str() + ".json"), added = p::join(w.tile(1, 1), "objects/zzzzzz.json");
        std::string error, own;
        JAGE_CHECK(p::read_text(post, own));
        if (theirs == Theirs::Linked) {
            const std::string kept = p::join(w.folder, "post.json");
            JAGE_CHECK(p::write_text(kept, own) && p::remove_file(post));
            if (!p::create_symlink(kept, post)) { std::printf("    the link's part is skipped: this system makes no file link without a privilege\n"); continue; }
        }
        // the parts of a moving copy without an open world, up to its writing; Post names the crate that leaves its chunk, so its file changes
        sc::Project project;
        sc::Document world;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(project.open(w.folder, error) && world.load(w.directory, issues));
        ed::ObjectCopy objects;
        objects.mode = ed::CopyObjects::Move;
        objects.world_name = "world";
        objects.world = std::make_shared<const sc::Document>(std::move(world));
        tr::CopySpec spec;
        spec.rect = {4, 4, 9, 9};
        spec.target_x = spec.target_z = 24;
        spec.angle = 90;
        spec.paint = spec.holes = false;
        tr::CopyResult copy;
        const bool ready = objects.pick(project, spec, {}, error) && tr::prepare_copy(w.directory, w.terrain, w.grid, spec, copy, error, project.resolved_root().get(), objects.points) &&
            objects.place(project, spec, copy, {}, error);
        if (!ready) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ready && objects.points.size() == 2);
        if (theirs == Theirs::Changed) {
            const std::size_t at = own.find("Post");
            JAGE_CHECK(at != std::string::npos);
            if (at != std::string::npos) JAGE_CHECK(p::write_text(post, own.replace(at, 4, "Mast")));
        } else if (theirs == Theirs::Added) {
            JAGE_CHECK(p::create_directories(p::parent_path(added)) && p::write_text(added, "{\"id\": \"zzzzzz\", \"name\": \"Theirs\"}\n"));
        }
        const auto stands = w.hash();
        const bool goes_on = objects.write_files(project, copy.edit, error);
        if (goes_on) JAGE_CHECK(tr::write_edit(copy.edit, true, error));
        else std::printf("    %s\n", error.c_str());
        if (theirs == Theirs::Linked) { JAGE_CHECK(goes_on && w.hash() != stands); continue; }
        JAGE_CHECK(!goes_on && error.find(theirs == Theirs::Changed ? "another program changed objects/" : "another program added objects/") != std::string::npos && w.hash() == stands);
    }
}

// Bug: the first object of a chunk had no folder to be written into, and its undo left an empty one
JAGE_TEST(terrain_copy, an_objects_file_makes_and_takes_its_folder_and_a_crash_between_two_files_goes_back_whole) {
    terrain_test::World w("terrain-copy-folder");
    const std::string folder = p::join(w.tile(1, 1), "objects");
    if (p::exists(folder)) JAGE_CHECK(p::remove_directory(folder));  // as a clone has it: git keeps no empty folder
    const auto before = w.hash();
    std::string error;
    tr::CopySpec spec;
    spec.rect = {0, 0, 5, 5};
    spec.target_x = spec.target_z = 10;
    spec.height_offset = 3;
    tr::CopyResult copy;
    JAGE_CHECK(tr::prepare_copy(w.directory, w.terrain, w.grid, spec, copy, error, w.project.resolved_root().get()));
    tr::FileDiff object;
    object.path = p::join(folder, "00000a.json");
    object.has_file = true;
    object.after = {'{', '}', '\n'};
    copy.edit.files.push_back(object);
    {
        ed::TerrainUnsaved kept(w.project);
        JAGE_CHECK(!p::exists(folder) && kept.write("world", copy.edit, true, error) && p::exists(object.path));
        JAGE_CHECK(kept.write("world", copy.edit, false, error) && !p::exists(folder) && w.hash() == before);
        // a store that closes drops its record when nothing is unsaved, a crash does not: a first copy stands when the second one is cut off
        JAGE_CHECK(kept.write("world", copy.edit, true, error));
        const auto first = w.hash();
        spec.height_offset = 5;
        tr::CopyResult second;
        JAGE_CHECK(tr::prepare_copy(w.directory, w.terrain, w.grid, spec, second, error, w.project.resolved_root().get()) && second.edit.tiles.size() > 1);
        object.path = p::join(folder, "00000b.json");
        second.edit.files.push_back(object);
        kept.before_files = [&](std::string& why) {
            tr::StrokeEdit part = second.edit;
            part.tiles.resize(1);
            JAGE_CHECK(tr::write_edit(part, true, why) && p::exists(object.path));
            why = "cut off";
            return false;
        };
        JAGE_CHECK(!kept.write("world", second.edit, true, error) && w.hash() != first);
    }
    ed::TerrainUnsaved next(w.project);
    ed::FileTransactionHost host;
    host.root = w.project.resolved_root();
    JAGE_CHECK(w.project.cache_file(ed::KeptStore::kFolder, host.kept, error) && next.recoverable().size() == 1);
    JAGE_CHECK(next.recover(false, host, false, error) && w.hash() == before);
}

JAGE_TEST(terrain_copy, beside_the_frame_other_edits_wait_a_cancel_leaves_nothing_and_a_client_hears_the_end) {
    const Area area("terrain-copy-frames");
    const terrain_test::World& w = area.w;
    ed::Session s;
    open(s, w, true);
    const auto steps = [&] { return s.world_editing()->undo.size(); };
    const auto late = [&] { std::size_t n = 0; for (const auto& d : s.documents()) for (const sc::LocalId id : d->doc->all()) n += d->doc->find(id)->name == "Late" ? 1u : 0u; return n; };
    const j::Value create = json(R"({"name":"Late"})");
    {
        Frames frames(s);
        ed::CommandResult r = s.run("terrain.copy", json(kMoved)), end;
        JAGE_CHECK(r.ok && r.later != nullptr && !s.files_running().empty() && w.hash() == area.before);
        // what would come between the reading and the writing waits, whatever the end is
        ed::CommandResult waits = s.run("entity.create", create);
        JAGE_CHECK(waits.ok && waits.later != nullptr && late() == 0 && steps() == 0);
        const std::vector<jage::core::WorkState> work = jage::core::running_work();
        JAGE_CHECK(!work.empty() && work.front().title == "Copy Terrain Area" && work.front().cancellable && jage::core::cancel_work(work.front().id));
        frames.until_done();
        JAGE_CHECK(r.later(s, end) && !end.ok && end.error == "cancelled" && w.hash() == area.before);
        JAGE_CHECK(frames.ended(waits).ok && late() == 1 && steps() == 1 && s.undo().ok && late() == 0 && steps() == 0);

        // the edit that waited is the newer step: the first undo takes it back, the second one the copy
        r = s.run("terrain.copy", json(kMoved));
        waits = s.run("entity.create", create);
        JAGE_CHECK(r.ok && waits.ok && waits.later != nullptr && late() == 0);
        JAGE_CHECK(frames.ended(waits).ok && r.later(s, end) && end.ok && steps() == 2 && late() == 1 && w.hash() != area.before);
        JAGE_CHECK(s.undo().ok && steps() == 1 && late() == 0 && w.hash() != area.before);
        // the undo of a copy writes as many files, so it goes beside the frame too
        JAGE_CHECK(s.undo().running && steps() == 1);
        frames.until_done();
        JAGE_CHECK(steps() == 0 && w.hash() == area.before && s.redo().running);
        frames.until_done();
        JAGE_CHECK(steps() == 1 && s.undo().running);
        frames.until_done();

        // a client's call is answered at its end; a client that is gone by then leaves no half of a copy
        auto client = std::make_unique<ed::Seat>();
        client->name = "mcp-1";
        const auto call = [&] { const ed::SeatScope seat(s, client.get()); const ed::Session::Unattended unattended(s); return s.run("terrain.copy", json(kMoved)); };
        r = call();
        JAGE_CHECK(r.ok && r.later != nullptr && !r.later(s, end));
        frames.until_done();
        JAGE_CHECK(r.later(s, end) && end.ok && end.value.find("objects")->as_int() == 2 && steps() == 1);
        { const ed::SeatScope seat(s, client.get()); const ed::Session::Unattended unattended(s); r = s.run("edit.undo"); }
        JAGE_CHECK(r.ok && r.later != nullptr && frames.ended(r).ok && steps() == 0 && w.hash() == area.before);
        r = call();
        JAGE_CHECK(r.ok && r.later != nullptr);
        client.reset();
        frames.until_done();
        JAGE_CHECK(steps() == 1 && s.undo().running);
        frames.until_done();
    }
    JAGE_CHECK(on_disk(s, w) == area.before);
}

// Bug: an edit that had waited for a copy ran on what stood there after the scene it was meant for had closed
JAGE_TEST(terrain_copy, what_waited_for_a_copy_that_its_scene_ended_runs_on_no_later_scene) {
    const Area area("terrain-copy-ended");
    const terrain_test::World& w = area.w;
    for (const bool closes : {true, false}) {
        ed::Session s;
        open(s, w, false);
        Frames frames(s);
        const ed::CommandResult copy = s.run("terrain.copy", json(kMoved)), waits = s.run("entity.create", json(R"({"name":"Late"})"));
        JAGE_CHECK(copy.ok && copy.later != nullptr && waits.ok && waits.later != nullptr);
        std::string error;
        bool again = false;
        if (closes) { s.close_scene("world"); again = s.open_scene("world", error) != nullptr; }
        else again = s.reload_scene("world", error);
        if (!again) std::printf("    %s\n", error.c_str());
        const ed::CommandResult copied = frames.ended(copy), late = frames.ended(waits);
        std::printf("    %s\n", late.error.c_str());
        JAGE_CHECK(again && !copied.ok && copied.error == "cancelled" && !late.ok && late.error.starts_with("entity.create: Copy Terrain Area was stopped by a scene"));
        const ed::OpenDocument* const now = s.active();
        JAGE_CHECK(now != nullptr && now->name == "world" && now->undo->undo_count() == 0 && named(*now->doc, "Late") == nullptr && w.hash() == area.before);
    }
}

// The ground of an applied corridor follows its entity: that is a second edit of the same tiles, and the step stays one.
JAGE_TEST(terrain_copy, a_moved_river_takes_its_bed_along_in_one_step_that_turns_beside_the_frame_too) {
    terrain_test::World w("terrain-copy-river", 33, 2);
    ed::Session s;
    open(s, w, true);
    std::string error;
    JAGE_CHECK(s.load_scene("world/000_000", true, error) != nullptr);
    s.set_active("world/000_000");
    // 24 m along x through sample (14, 14), its bed 2 m below it
    JAGE_CHECK(s.run("spline.add", json(R"({"id":"aaaabc","stable":"0000000000000077","position":[-100,10.25,284],"points":[[-12,0,0],[12,0,0]]})")).ok);
    const ed::CommandResult carved = s.run("spline.corridor.apply", json(R"({"id":"aaaabc","terrain":true,"width":8,"shoulder":4,"step":1,"mode":"Carve","depth":2})"));
    if (!carved.ok) std::printf("    %s\n", carved.error.c_str());
    const auto bed = on_disk(s, w);
    const auto here = [&] { return w.read(0, 0).heights[14 * 33 + 14]; };
    const auto there = [&] { return w.read(1, 1).heights[16 * 33 + 16]; };
    const auto steps = [&] { return s.world_editing()->undo.size(); };
    const std::size_t made = steps();
    JAGE_CHECK(carved.ok && std::fabs(here() - 8.25f) < 0.01f && std::fabs(there() - 10) < 0.01f);
    const j::Value move = json(R"({"rect":{"x":4,"z":4,"width":21,"depth":21},"target_x":48,"target_z":48,"angle":90,"objects":"move"})");
    const ed::CommandResult r = s.run("terrain.copy", move);
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && r.value.find("objects")->as_int() == 1 && steps() == made + 1);
    const auto moved = on_disk(s, w);
    // the ground below the old bed is back, the river lies in the copied one
    JAGE_CHECK(moved != bed && std::fabs(here() - 10) < 0.01f && std::fabs(there() - 8.25f) < 0.01f && loaded(w, 1, 1).entity_count() == 1);
    JAGE_CHECK(s.undo().ok && steps() == made && on_disk(s, w) == bed && s.redo().ok && steps() == made + 1 && on_disk(s, w) == moved && s.undo().ok && on_disk(s, w) == bed);
    const auto river = [&] { for (const jage::test::HangDeadline end(60); s.background_running("corridor-ground") && end.open(); p::sleep_ns(1'000'000)) s.tick(0.016f); };
    {
        Frames frames(s);
        JAGE_CHECK(s.run("terrain.copy", move).ok);
        frames.until_done();
        river();  // its ground is built on a job of its own
        JAGE_CHECK(steps() == made + 1);
    }
    JAGE_CHECK(on_disk(s, w) == moved);
    {
        Frames frames(s);
        JAGE_CHECK(s.undo().running && steps() == made + 1);
        frames.until_done();
        JAGE_CHECK(steps() == made && s.redo().running);
        frames.until_done();
        JAGE_CHECK(steps() == made + 1);
    }
    JAGE_CHECK(on_disk(s, w) == moved && s.undo().ok && on_disk(s, w) == bed);
}

JAGE_TEST(terrain_copy, the_command_line_and_mcp_write_the_same_files) {
    terrain_test::World cli("terrain-copy-cli", 17, 2), mcp("terrain-copy-mcp", 17, 2);
    const auto plain = cli.hash();
    const std::string region = R"(region={"outline":[[4,4],[12,4],[12,12],[4,12]]})";
    const std::array<std::string_view, 13> args{"edit", "terrain.copy", "--project", cli.folder, "--scene", "world", region, "target_x=10", "target_z=10", "angle=30", "falloff=4", "height_offset=3", "blend=max"};
    p::ProcessResult process;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, process));
    if (process.exit_code != 0) std::printf("    %s\n", process.stderr_text.c_str());
    ed::Session s;
    open(s, mcp, false);
    ed::McpServer server(s);
    const std::string answer = server.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"terrain.copy","arguments":{"region":{"outline":[[4,4],[12,4],[12,12],[4,12]]},"target_x":10,"target_z":10,"angle":30,"falloff":4,"height_offset":3,"blend":"max"}}})");
    JAGE_CHECK(json(answer).find("error") == nullptr && on_disk(s, mcp) == cli.hash() && cli.hash() != plain);
    for (const std::string_view wrong : {R"({"target_x":10,"target_z":10})", R"({"rect":{"x":0,"z":0,"width":4,"depth":4},"target_x":10,"target_z":10,"fit_edge":true,"height_offset":1})",
             R"({"rect":{"x":0,"z":0,"width":4,"depth":4},"target_x":10,"target_z":10,"heights":false,"paint":false,"holes":false})", R"({"rect":{"x":0,"z":0,"width":4,"depth":4,"height":4},"target_x":10,"target_z":10})"})
        JAGE_CHECK(!s.run("terrain.copy", json(wrong)).ok);
}

JAGE_TEST(terrain_copy, the_gizmo_on_the_ground_has_the_arrows_one_plane_and_one_ring) {
    ed::Session s;
    s.tool = "terrain";
    s.camera = {};
    s.camera.x = 0; s.camera.y = 30; s.camera.z = 30;
    s.camera.yaw = 0; s.camera.pitch = -0.7f; s.camera.fov = 60;
    const float origin[3] = {0, 0, 0};
    ed::GizmoFrame f = ed::gizmo_frame_at(s, origin, nullptr, 600);
    f.ground = true;
    const auto view = [&](float x, float y, float z) { std::array<float, 2> at{}; float depth = 0; const float p3[3] = {x * f.size, y * f.size, z * f.size}; JAGE_CHECK(ed::world_to_view(s.camera, 800, 600, p3, at[0], at[1], depth)); return at; };
    const auto pick = [&](std::array<float, 2> at) { return ed::gizmo_pick(s, f, 800, 600, at[0], at[1]); };
    JAGE_CHECK(pick(view(0.6f, 0, 0)) == ed::GizmoHandle::MoveX && pick(view(0, 0.6f, 0)) == ed::GizmoHandle::MoveY && pick(view(0.3f, 0, 0.3f)) == ed::GizmoHandle::MoveXZ);
    JAGE_CHECK(pick(view(0.7071f, 0, 0.7071f)) == ed::GizmoHandle::RotateY && pick(view(0.7071f, 0.7071f, 0)) == ed::GizmoHandle::None && pick(view(0.3f, 0.3f, 0)) == ed::GizmoHandle::None);
    // the ring lies flat, so its far side is there to grab as well
    JAGE_CHECK(pick(view(0.7071f, 0, -0.7071f)) == ed::GizmoHandle::RotateY && pick(view(-0.7071f, 0, -0.7071f)) == ed::GizmoHandle::RotateY);
    // a pull along the ring from +x towards +z is a negative turn about y, and a step of 15 degrees snaps it
    const std::array<float, 2> from = view(1, 0, 0), to = view(0.9659f, 0, 0.2588f);
    float degrees = 0;
    std::string error;
    JAGE_CHECK(ed::gizmo_turn(s, f, ed::GizmoHandle::RotateY, 800, 600, from[0], from[1], to[0], to[1], false, degrees, error) && degrees < -3 && degrees > -30);
    s.snap.rotate = 15;
    JAGE_CHECK(ed::gizmo_turn(s, f, ed::GizmoHandle::RotateY, 800, 600, from[0], from[1], to[0], to[1], true, degrees, error) && near(std::remainder(static_cast<double>(degrees), 15.0), 0, 1e-3));
    JAGE_CHECK(!ed::gizmo_turn(s, f, ed::GizmoHandle::MoveX, 800, 600, 0, 0, 1, 1, false, degrees, error));
}
