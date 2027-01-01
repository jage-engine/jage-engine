// Water, weather and sky in the editor (manuals 37 and 38, "Editor"): the ocean, a lake, a river, a buoyant crate, the weather, a
// weather zone and the sky as undoable edits, the water and weather queries, and every command as an MCP tool and a `jage edit` command.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>

#include "edit_fixture.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/weather.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

j::Value parse(const std::string& text) { j::Value v; j::ParseError e; (void)j::parse(text, v, e); return v; }

struct Open {
    jage::test::TempDir root_dir;
    std::string root;
    ed::Session s;
    explicit Open(const char* tag) : root_dir(std::string("water-") + tag, false), root(root_dir.path()) {
        std::string error;
        if (!jage::scene::Project::create(root, "demo", error)) std::printf("    %s\n", error.c_str());
        s.autosave_enabled = false;
        (void)s.open_project(root, error);
        (void)s.run("scene.open", parse(R"({"name": "main"})"));
    }
    ed::CommandResult run(const char* name, const std::string& json) { return s.run(name, parse(json)); }
    double num(const ed::CommandResult& r, const char* key) { const j::Value* v = r.value.find(key); return v != nullptr && v->is_number() ? v->as_double() : -1e9; }
    std::string str(const ed::CommandResult& r, const char* key) { const j::Value* v = r.value.find(key); return v != nullptr && v->type() == j::Type::String ? v->as_string() : std::string(); }
};

}  // namespace

JAGE_TEST(water, a_real_place_shows_the_day_and_preserves_the_free_arc) {
    Open o("solar-day");
    const auto initial = o.run("sky.set", R"({"time_of_day":12,"sun_peak_elevation":37,"sun_azimuth":42})");
    JAGE_CHECK(initial.ok && o.num(initial, "sunrise") == 6 && o.num(initial, "sunset") == 18);
    const auto id = jage::scene::LocalId::parse(o.str(initial, "id"));
    const auto place = o.run("sky.set", R"({"sun_by_location":true,"latitude":47.3,"day_of_year":172,"north_degrees":90,"mirror_east":true})");
    JAGE_CHECK(place.ok && o.str(place, "daylight") == "normal" && std::abs(o.num(place, "noon_height") - 66.15205) < 0.001);
    JAGE_CHECK(o.num(place, "sunrise") < 4.14 && o.num(place, "sunset") > 19.86);
    JAGE_CHECK(place.value.find("sun_direction")->as_array()[0].as_double() < -0.4);
    const auto info = o.run("water.info", "{}");
    const auto* sky = info.value.find("sky");
    JAGE_CHECK(sky != nullptr && sky->find("mirror_east")->as_bool() && sky->find("sun_by_location")->as_bool() &&
               sky->find("day_of_year")->as_int() == 172 && sky->find("north_degrees")->as_double() == 90);
    jage::ui::Document doc;
    const auto inspect = [&] {
        doc.root().clear_children();
        const auto& data = o.s.active()->doc->find(id)->components.at("Sky");
        ed::build_component_widgets(doc.root(), *jage::schema::find_type("Sky"), "Sky", data, nullptr, [](const ed::FieldRef&, const j::Value&, bool) {});
    };
    inspect();
    JAGE_CHECK(doc.root().find("field-Sky-sun_by_location")->child(0)->text() == "Real Place");
    JAGE_CHECK(doc.root().find("field-Sky-north_degrees")->child(0)->text() == "North");
    JAGE_CHECK(doc.root().find("field-Sky-mirror_east")->child(0)->text() == "East is Left");
    JAGE_CHECK(doc.root().find("sky-date")->text() == "21 June" && doc.root().find("sky-free-arc") != nullptr);
    const auto text = doc.root().find("sky-daylight")->text();
    JAGE_CHECK(text.find("Sunrise 04:08") != std::string::npos && text.find("Noon 66.2") != std::string::npos && text.find("Sunset 19:52") != std::string::npos);
    for (const char* row : {"field-Sky-sun_peak_elevation", "field-Sky-sun_azimuth"}) {
        const auto* field = doc.root().find(row);
        JAGE_CHECK(!field->child(1)->enabled() && !field->child(2)->enabled());
    }
    JAGE_CHECK(!o.run("sky.set", R"({"day_of_year":0.5})").ok);
    JAGE_CHECK(o.str(o.run("sky.set", R"({"latitude":90,"sun_azimuth":10})"), "daylight") == "polar_day");
    inspect();
    JAGE_CHECK(doc.root().find("sky-daylight")->text().starts_with("Polar day"));
    JAGE_CHECK(o.str(o.run("sky.set", R"({"day_of_year":355,"sun_peak_elevation":5})"), "daylight") == "polar_night");
    inspect();
    JAGE_CHECK(doc.root().find("sky-daylight")->text().starts_with("Polar night"));
    const auto back = o.run("sky.set", R"({"sun_by_location":false})");
    JAGE_CHECK(back.ok && j::write(*back.value.find("sun_direction")) == j::write(*initial.value.find("sun_direction")));
    inspect();
    JAGE_CHECK(doc.root().find("sky-free-arc") == nullptr && doc.root().find("field-Sky-sun_azimuth")->child(1)->enabled());
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    inspect();
    JAGE_CHECK(doc.root().find("sky-daylight")->text().starts_with("Polar night"));
}

JAGE_TEST(water, the_lake_tool_edits_one_ring_at_water_level_and_undo_restores_the_box) {
    Open o("outline");
    ed::McpServer mcp(o.s);
    JAGE_CHECK(mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})").find("water.outline") != std::string::npos);
    JAGE_CHECK(o.run("water.add", R"({"entity":"aaaeaa","position":[0,0,30],"size":[100,2,20]})").ok);
    const auto get = [&]() -> const j::Value* {
        const auto* entity = o.s.active()->doc->find(jage::scene::LocalId::parse("aaaeaa"));
        if (!entity || !entity->components.contains("LakeOutline")) return nullptr;
        return &entity->components.at("LakeOutline");
    };
    JAGE_CHECK(o.run("water.outline", "{}").ok && get() && o.s.tool == "spline");
    JAGE_CHECK(o.run("edit.undo", "{}").ok && !get());
    JAGE_CHECK(!o.run("water.outline", R"({"rings":[[[0,0],[1,1],[0,2],[2,0]]]})").ok && !get());
    const auto laid = o.run("water.outline", R"({"rings":[[[-10,-10],[10,-10],[10,10],[-10,10]], [[-2,-2],[2,-2],[2,2],[-2,2]]],"smooth":[false,true],"chord_error":0.02,"ring":1})");
    JAGE_CHECK(laid.ok && o.num(laid, "segments") > 8);
    JAGE_CHECK(o.run("spline.point.select", R"({"indices":[1]})").ok);
    JAGE_CHECK(o.run("spline.point.move", R"({"index":1,"position":[3,80,-2]})").ok);
    const auto point = [&](std::size_t n) {
        const auto* points = get() ? get()->find("points") : nullptr;
        return points && n < points->as_array().size() ? points->as_array()[n].as_array()[0].as_double() : 0.0;
    };
    JAGE_CHECK(point(1) == 10 && point(5) == 3);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && point(5) == 2);
    JAGE_CHECK(o.run("water.outline", R"({"ring":0})").ok);
    JAGE_CHECK(o.run("spline.point.add", R"({"index":1,"position":[0,1,-12]})").ok && point(6) == 2);
    JAGE_CHECK(o.run("spline.point.remove", R"({"index":1})").ok && point(5) == 2);
    JAGE_CHECK(o.run("water.outline", R"({"box":true})").ok && !get());
    JAGE_CHECK(o.run("edit.undo", "{}").ok && get());
}

JAGE_TEST(water, a_river_ends_at_the_concave_shore_instead_of_the_extent) {
    Open o("mouth-outline");
    const auto river = o.run("spline.add", R"({"points":[[2,1,0],[2,1,10],[2,1,34]]})");
    const std::string start = R"({"id":")" + o.str(river, "id") + '"';
    JAGE_CHECK(river.ok && o.run("water.add", start + R"(,"kind":"River","width":2})").ok);
    JAGE_CHECK(o.run("water.add", R"({"entity":"aaaeaa","position":[0,0,30],"size":[100,2,20]})").ok);
    JAGE_CHECK(o.run("water.outline", R"({"rings":[[[-12,-10],[-3,-10],[-3,0],[12,0],[12,10],[-12,10]]]})").ok);
    const auto join = o.run("spline.mouth", start + R"(,"into":"aaaeaa"})");
    const auto* end = join.value.find("end");
    JAGE_CHECK(join.ok && end && std::abs(end->as_array()[2].as_double() - 30) < 1e-6);
}

JAGE_TEST(water, a_baked_outlet_meets_the_lake_edge_at_an_angle) {
    namespace wa = jage::water;
    const jage::jobs::ScopedStart own_jobs;
    Open o("lake-edge");
    const auto spline = o.run("spline.add", R"({"points":[[-10,1,0],[-5,1,10],[2,1,24]]})");
    const std::string start = R"({"id":")" + o.str(spline, "id") + '"';
    JAGE_CHECK(spline.ok && o.run("water.add", start + R"(,"kind":"River","width":6,"depth":2,"flow_speed":2})").ok);
    JAGE_CHECK(o.run("component.add", start + R"(,"type":"SplineCorridor","value":{"mode":"Carve","width":0,"depth":2}})").ok);
    JAGE_CHECK(o.run("water.add", R"({"entity":"aaaeaa","position":[0,0,30],"size":[100,2,20],"flow":[0.5,0]})").ok);
    const auto join = o.run("spline.mouth", start + R"(,"into":"aaaeaa"})");
    JAGE_CHECK(join.ok);
    const auto result = o.run("water.flow.bake", start + R"(,"cell":0.25})");
    std::printf("    outlet %s bake %s\n", join.error.c_str(), result.error.c_str());
    if (!result.ok) { JAGE_CHECK(false); return; }
    wa::FlowField field;
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(p::read_file(p::join(o.root, "assets/" + o.str(result, "path")), bytes) && wa::decode_flow_field(bytes, field, error));
    if (field.sheet.empty()) { JAGE_CHECK(false); return; }
    const auto& end = field.sheet.back();
    JAGE_CHECK(std::fabs(end.left.z - 20) < 0.001f && std::fabs(end.right.z - 20) < 0.001f);
    JAGE_CHECK(end.left.y == 1 && end.right.y == 1 && std::fabs(end.left.x - end.right.x) > 6);
}

JAGE_TEST(water, the_corridor_sets_the_height_and_the_complete_list_of_steps) {
    namespace wa = jage::water;
    const jage::jobs::ScopedStart own_jobs;
    Open o("marked-step");
    for (const bool marked : {false, true}) {
        const auto spline = o.run("spline.add", R"({"points":[[0,6,0],[0,6,10],[0,2,14],[0,2,30]]})");
        const auto id = o.str(spline, "id");
        const std::string start = R"({"id":")" + id + '"';
        JAGE_CHECK(spline.ok && o.run("water.add", start + R"(,"kind":"River","width":6,"depth":2,"flow_speed":2})").ok);
        const auto corridor = o.run("component.add", start +
            R"(,"type":"SplineCorridor","value":{"mode":"Carve","width":0,"depths":[1,1,3,3],"drops":[0,)" + (marked ? "1" : "0") + ",0]}}");
        JAGE_CHECK(corridor.ok);
        const auto result = o.run("water.flow.bake", start + R"(,"cell":0.25})");
        std::printf("    marked %d, drops %.0f %s\n", int(marked), o.num(result, "drops"), result.error.c_str());
        JAGE_CHECK(result.ok && o.num(result, "drops") == (marked ? 1 : 0));
        if (!result.ok) continue;
        wa::FlowField field;
        std::vector<std::uint8_t> bytes;
        std::string error;
        JAGE_CHECK(p::read_file(p::join(o.root, "assets/" + o.str(result, "path")), bytes) && wa::decode_flow_field(bytes, field, error));
        JAGE_CHECK(field.drops.size() == (marked ? 1u : 0u));
        JAGE_CHECK(field.white_water.empty() != marked);
        if (!field.drops.empty()) {
            const auto& d = field.drops.front();
            JAGE_CHECK(d.foot.y == 2 && d.lip.y == 6 && d.height == 4 && d.discharge > 0);
            JAGE_CHECK(d.width > 5.99f && d.width < 6.01f && d.foot.x == 0 && d.foot.z > 10 && d.foot.z < 14);
        }
        // the river's own fall stands where the baked drop is: one of each, its edge at the drop's lip
        const ed::CommandResult info = o.run("water.fall.info", start + "}");
        const j::Value* falls = info.ok ? info.value.find("falls") : nullptr;
        const std::size_t count = falls != nullptr && falls->type() == j::Type::Array ? falls->as_array().size() : 0;
        std::printf("    marked %d, falls %zu\n", int(marked), count);
        if (marked && !field.drops.empty()) {
            JAGE_CHECK(count == 1);
            const j::Value* edge = count == 1 ? falls->as_array()[0].find("edge") : nullptr;
            JAGE_CHECK(edge != nullptr && edge->type() == j::Type::Array && edge->as_array().size() == 3);
            if (edge == nullptr || edge->type() != j::Type::Array || edge->as_array().size() != 3) continue;
            const auto& d = field.drops.front();
            const auto apart = [&](std::size_t axis, float lip) { return std::fabs(edge->as_array()[axis].as_double() - static_cast<double>(lip)); };
            JAGE_CHECK(apart(0, d.lip.x) < 0.5 && apart(1, d.lip.y) < 0.1 && apart(2, d.lip.z) < 0.5);
        }
    }
}


JAGE_TEST(water, bed_steps_keep_both_depths_and_only_a_falling_surface_feeds_the_drop_list) {
    namespace wa = jage::water;
    const jage::jobs::ScopedStart own_jobs;
    Open o("bed-step");
    const auto spline = o.run("spline.add", R"({"points":[[0,2,0],[0,2,10],[0,2,20],[0,2,30],[0,4,40],[0,1,50],[0,1,60]]})");
    const std::string start = R"({"id":")" + o.str(spline, "id") + '"';
    JAGE_CHECK(spline.ok && o.run("water.add", start + R"(,"kind":"River","width":6,"depth":2,"flow_speed":2})").ok);
    JAGE_CHECK(o.run("component.add", start +
        R"(,"type":"SplineCorridor","value":{"mode":"Carve","width":18,"step":20,"depths":[1,1,3,3,3,3,3],"drops":[0,1,1,1,1,0]}})").ok);
    const auto result = o.run("water.flow.bake", start + R"(,"cell":0.25})");
    JAGE_CHECK(result.ok && o.num(result, "drops") == 1);
    if (!result.ok) return;
    wa::FlowField field;
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(p::read_file(p::join(o.root, "assets/" + o.str(result, "path")), bytes) && wa::decode_flow_field(bytes, field, error));
    // the point at 4 m lies over the water before it, which keeps its level of 2 m up to the edge
    JAGE_CHECK(field.drops.size() == 1 && field.drops.front().height == 1 && field.drops.front().lip.y == 2 && field.drops.front().foot.y == 1);
    JAGE_CHECK(field.drops.size() == 1 && std::fabs(field.drops.front().width - 6) < 0.01f);
    const auto speed = [&](float z) {
        const auto x = static_cast<std::size_t>(-field.min.x / 0.25f);
        const auto y = static_cast<std::size_t>((z - field.min.y) / 0.25f);
        const auto index = y * field.width + x;
        if (index >= field.cells.size()) return 0.0f;
        JAGE_CHECK(index < field.white_water.size() && field.white_water[index] == 0);
        return field.cells[index].vz;
    };
    const float shallow = speed(14), deep = speed(16);
    std::printf("    current across the bed step %.3f to %.3f m/s\n", static_cast<double>(shallow), static_cast<double>(deep));
    JAGE_CHECK(deep > 0 && shallow > 1.6f * deep && std::fabs(deep - speed(19)) < 0.01f);
    JAGE_CHECK(speed(36) > 0);
}

JAGE_TEST(water, a_supplied_current_and_its_assignment_are_one_edit) {
    namespace wa = jage::water;
    const jage::jobs::ScopedStart own_jobs;
    Open o("supplied-flow");
    const auto spline = o.run("spline.add", R"({"points":[[0,2,0],[0,2,12],[0,2,24]]})");
    const auto id = o.str(spline, "id");
    const std::string start = R"({"id":")" + id + '"';
    JAGE_CHECK(spline.ok && o.run("water.add", start + R"(,"kind":"River","width":8,"depth":2})").ok);
    const std::string grid = start + R"(,"min":[-4,0],"max":[4,24],"width":2,"height":1,"cells":[[1,2],[0,3,0.5]])";
    const auto put = [&](const char* mask) { return o.run("water.flow.write", grid + mask); };
    const auto first = put(R"(,"white_water":[0,210]})");
    if (!first.ok) { JAGE_CHECK(false); return; }
    const auto path = p::join(o.root, "assets/" + o.str(first, "path"));
    const auto assigned = [&] {
        const auto* river = o.s.active()->doc->find(jage::scene::LocalId::parse(id));
        const auto* asset = river->components.at("Water").find("flow_field");
        return asset && asset->type() == j::Type::String && asset->as_string() == o.str(first, "asset");
    };
    wa::FlowField f;
    std::string error;
    std::vector<std::uint8_t> bytes, again;
    JAGE_CHECK(assigned() && p::read_file(path, bytes) && wa::decode_flow_field(bytes, f, error));
    JAGE_CHECK(f.cells.size() == 2 && f.cells[0].vx == 1 && f.cells[0].vz == 2 && f.cells[1].vz == 3 && f.cells[1].turbulence == 0.5f);
    JAGE_CHECK(f.white_water.size() == 2 && f.white_water[1] == 210 && f.drops.empty() && f.source == 0);
    JAGE_CHECK(o.s.undo().ok && !p::exists(path) && !assigned());
    JAGE_CHECK(o.s.redo().ok && assigned() && p::read_file(path, again) && again == bytes);
    const auto mark = o.s.undo_mark();
    const auto short_mask = put(R"(,"white_water":[42]})");
    JAGE_CHECK(!short_mask.ok && short_mask.error == "JAGEFLOW white water count is 1, expected 2");
    const auto range = put(R"(,"white_water":[0,256]})");
    JAGE_CHECK(!range.ok && range.error == "white_water[1] is 256, expected an integer from 0 to 255");
    JAGE_CHECK(o.s.undo_mark() == mark && p::read_file(path, again) && again == bytes);
    JAGE_CHECK(put("}").ok && p::read_file(path, again) && wa::decode_flow_field(again, f, error) && f.white_water.empty());
    JAGE_CHECK(o.s.undo().ok && assigned() && p::read_file(path, again) && again == bytes);
}

JAGE_TEST(water, the_river_bake_replays_edits_and_tracks_its_source) {
    namespace wa = jage::water;
    const jage::jobs::ScopedStart own_jobs;
    Open o("painted-current");
    ed::McpServer mcp(o.s);
    const auto tools = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    for (const char* name : {"water.flow.bake", "water.flow.paint", "water.flow.write"}) JAGE_CHECK(tools.find(name) != std::string::npos);
    const auto spline = o.run("spline.add", R"({"points":[[0,2,0],[0,2,12],[0,0,13],[0,0,32]]})");
    const auto id = o.str(spline, "id");
    const std::string start = R"({"id":")" + id + '"';
    JAGE_CHECK(spline.ok && o.run("water.add", start + R"(,"kind":"River","width":8,"depth":2,"flow_speed":2})").ok);
    const auto key = jage::scene::LocalId::parse(id);
    auto& mirror = ed::edit_mirror(o.s);
    std::string error;
    const auto button = [&](std::string_view action) {
        if (!mirror.sync(error)) return false;
        for (const ed::InspectorAction& b : ed::inspector_action_registry.all()) {
            j::Value params;
            if (b.id == action && b.command == "water.flow.bake" && b.params(o.s, id, {}, params)) return true;
        }
        return false;
    };
    JAGE_CHECK(button("river-flow"));
    const auto bake = [&] { return o.run("water.flow.bake", start + R"(,"cell":0.5})"); };
    auto begin = p::thread_cpu_ns();
    const auto first = bake();
    std::printf("    bake on caller %.3f ms, %.0f cells, %.0f bytes, %s\n", static_cast<double>(p::thread_cpu_ns() - begin) / 1e6,
                o.num(first, "cells"), o.num(first, "bytes"), first.error.c_str());
    JAGE_CHECK(first.ok && o.num(first, "cells") > 100 && o.num(first, "drops") == 1);
    if (!first.ok) return;
    const std::string path = p::join(o.root, "assets/" + o.str(first, "path"));
    std::vector<std::uint8_t> original, edited, found;
    JAGE_CHECK(p::read_file(path, original));
    // one undo takes the first bake back whole: the file, its asset entry and its place on the Water, which stays
    const auto assigned = [&]() -> std::string {
        const auto* river = o.s.active()->doc->find(key);
        if (river == nullptr || !river->components.contains("Water")) return "no Water";
        const j::Value* v = river->components.at("Water").find("flow_field");
        return v != nullptr && v->type() == j::Type::String ? v->as_string() : std::string();
    };
    const auto listed = [&] { return o.s.assets()->manifest_snapshot()->find_path(o.str(first, "path")) != nullptr; };
    JAGE_CHECK(assigned() == o.str(first, "asset") && listed());
    JAGE_CHECK(o.s.undo().ok && !p::exists(path) && !listed() && assigned() != o.str(first, "asset") && assigned() != "no Water");
    JAGE_CHECK(o.s.redo().ok && p::read_file(path, found) && original == found && listed() && assigned() == o.str(first, "asset"));
    // the same after the scene was saved with the field on it
    JAGE_CHECK(o.run("scene.save", "{}").ok && o.s.undo().ok && !p::exists(path) && !listed() && assigned() != o.str(first, "asset") && assigned() != "no Water");
    JAGE_CHECK(o.s.redo().ok && p::read_file(path, found) && original == found && listed() && assigned() == o.str(first, "asset"));
    JAGE_CHECK(bake().ok && p::read_file(path, found) && original == found);
    const auto brush = start + R"(,"centre":[0,5],"radius":3,"velocity":[5,1],"turbulence":0.7})";
    const auto paint = o.run("water.flow.paint", brush);
    JAGE_CHECK(paint.ok && o.num(paint, "strokes") == 1 && p::read_file(path, edited) && edited != original);
    JAGE_CHECK(o.s.undo().ok && p::read_file(path, found) && found == original && assigned() == o.str(first, "asset"));
    JAGE_CHECK(o.s.redo().ok && p::read_file(path, found) && found == edited);
    JAGE_CHECK(o.run("scene.save", "{}").ok && o.s.undo().ok && p::read_file(path, found) && found == original && assigned() == o.str(first, "asset"));
    JAGE_CHECK(o.s.redo().ok && p::read_file(path, found) && found == edited);
    JAGE_CHECK(bake().ok && p::read_file(path, found) && found == edited);
    JAGE_CHECK(mirror.sync(error));
    bool ready = false;
    for (int i = 0; i < 2000; ++i) {
        const auto f = wa::flow_field(*mirror.world(), mirror.entity(key));
        if (f && !f->field.paint.empty()) { ready = true; break; }
        p::sleep_ns(1000000);
    }
    JAGE_CHECK(ready && button("river-flow"));
    JAGE_CHECK(o.run("spline.point.move", start + R"(,"index":3,"position":[1,0,36]})").ok);
    JAGE_CHECK(button("river-flow-stale"));
    // a stroke that is refused leaves the file and the history as they were
    const std::size_t steps = o.s.undo_mark();
    JAGE_CHECK(!o.run("water.flow.paint", brush).ok && o.s.undo_mark() == steps && p::read_file(path, found) && found == edited);
    const auto new_bake = bake();
    JAGE_CHECK(new_bake.ok && o.num(new_bake, "strokes") == 1 && p::read_file(path, found) && found != edited);
    wa::FlowField field;
    JAGE_CHECK(wa::decode_flow_field(found, field, error));
    JAGE_CHECK(field.paint.size() == 1 && field.paint[0].centre.y == 5 && field.paint[0].current.vx == 5);
    JAGE_CHECK(std::any_of(field.cells.begin(), field.cells.end(), [](const wa::FlowCell& c) { return c.vx > 4.5f; }));
}

JAGE_TEST(water, the_scene_view_loads_a_current_when_the_artist_assigns_it_and_after_redo) {
    namespace wa = jage::water;
    const jage::jobs::ScopedStart own_jobs;
    Open o("field");
    const auto lake = o.run("water.add", R"({"position":[0,0,0],"size":[8,2,8]})");
    const auto id = o.str(lake, "id");
    JAGE_CHECK(lake.ok);
    ed::EditMirror& mirror = ed::edit_mirror(o.s);
    std::string error;
    JAGE_CHECK(mirror.sync(error));
    const auto point = jage::scene::LocalId::parse(id);
    std::vector<std::uint8_t> file{'J', 'A', 'G', 'E', 'F', 'L', 'O', 'W'};
    const auto append = [&](auto value) {
        const auto* data = reinterpret_cast<const std::uint8_t*>(&value);
        file.insert(file.end(), data, data + sizeof value);
    };
    for (const auto u : {1u, 1u, 1u}) append(u);
    for (const float v : {-4.f, -4.f, 4.f, 4.f, 2.f, -1.f, 0.75f}) append(v);
    JAGE_CHECK(p::write_file(p::join(o.root, "assets/eddy.jageflow"), file));
    jage::assets::Manifest manifest;
    JAGE_CHECK(manifest.load(p::join(o.root, "assets.manifest.json")));
    jage::assets::ManifestEntry entry;
    entry.path = "eddy.jageflow";
    entry.id = jage::assets::AssetId{307};
    entry.licence = "original";
    manifest.add(entry);
    JAGE_CHECK(manifest.save(o.s.resolved_root().get()));
    const auto previous = wa::water_asset_revision();
    const auto assign = o.run("component.add", R"({"id":")" + id + R"(","type":"Water","value":{"flow_field":")" + entry.id.str() + R"("}})");
    JAGE_CHECK(assign.ok);
    if (!assign.ok) return;
    const auto loaded = [&] {
        if (!mirror.sync(error) || !mirror.world()) return false;
        for (int i = 0; i < 2000; ++i) {
            if (wa::water_asset_revision() == previous) { p::sleep_ns(1000000); continue; }
            if (const auto f = wa::flow_field(*mirror.world(), mirror.entity(point)))
                return f->field.cells.size() == 1 && f->field.cells[0].vx == 2 && f->field.cells[0].vz == -1;
            p::sleep_ns(1000000);
        }
        return false;
    };
    JAGE_CHECK(loaded());
    const auto query = o.run("water.sample", R"({"position":[0,0,0]})");
    const auto* v = query.value.find("velocity");
    JAGE_CHECK(query.ok && v && v->as_array()[0].as_double() == 2 && v->as_array()[2].as_double() == -1);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && mirror.sync(error));
    JAGE_CHECK(!wa::flow_field(*mirror.world(), mirror.entity(point)));
    JAGE_CHECK(o.run("edit.redo", "{}").ok && loaded());
}

// Acceptance: the ocean, a lake, a river on a spline, a buoyant crate, the weather and the sky are each one undoable edit, and the
// water query answers what play mode sees: the lake's surface, the river's flow, the ocean's waves.
JAGE_TEST(water, the_ocean_lakes_rivers_buoyancy_weather_and_sky_are_undoable_edits) {
    Open o("edit");
    const std::uint64_t e0 = o.s.edit_count();
    const ed::CommandResult ocean = o.run("ocean.add", R"({"preset": "Swell", "level": -2, "tier": "Medium"})");
    JAGE_CHECK(ocean.ok && !o.str(ocean, "created").empty() && o.num(ocean, "significant_wave_height") > 0.5);
    JAGE_CHECK(o.s.edit_count() == e0 + 1);
    // a second ocean.add edits the same entity
    const ed::CommandResult again = o.run("ocean.add", R"({"preset": "Calm"})");
    JAGE_CHECK(again.ok && o.str(again, "id") == o.str(ocean, "id") && o.str(again, "created").empty() && o.num(again, "level") == -2);
    const ed::CommandResult lake = o.run("water.add", R"({"position": [100, 3, 0], "size": [20, 2, 20]})");
    JAGE_CHECK(lake.ok && o.str(lake, "kind") == "Lake");
    const ed::CommandResult in_lake = o.run("water.sample", R"({"position": [104, 1, 2]})");
    JAGE_CHECK(in_lake.ok && in_lake.value.find("water")->as_bool() && o.str(in_lake, "surface") == o.str(lake, "id") && std::fabs(o.num(in_lake, "height") - 4) < 1e-4);
    // a river on a spline: the flow runs along the curve
    const ed::CommandResult spline = o.run("spline.add", R"({"points": [[200, 0, 0], [200, 0, 40]]})");
    JAGE_CHECK(spline.ok);
    const ed::CommandResult river = o.run("water.add", R"({"id": ")" + o.str(spline, "id") + R"(", "kind": "River", "flow_speed": 3, "width": 6})");
    JAGE_CHECK(river.ok && o.str(river, "kind") == "River");
    const ed::CommandResult in_river = o.run("water.sample", R"({"position": [201, -0.5, 20]})");
    const j::Value* flow = in_river.value.find("velocity");
    JAGE_CHECK(in_river.ok && o.str(in_river, "surface") == o.str(spline, "id") && flow != nullptr && std::fabs(flow->as_array()[2].as_double() - 3) < 0.05);
    JAGE_CHECK(!o.run("water.add", R"({"id": ")" + o.str(lake, "id") + R"(", "kind": "River"})").ok);  // a river needs a spline
    // the open sea answers the ocean's waves, a crate floats on six points
    const ed::CommandResult sea = o.run("water.sample", R"({"position": [-50, -10, 30], "seconds": 4})");
    JAGE_CHECK(sea.ok && o.str(sea, "surface") == o.str(ocean, "id") && std::fabs(o.num(sea, "height") + 2) < 2);
    const ed::CommandResult crate = o.run("entity.create", R"({"name": "Crate"})");
    const std::string cid = crate.value.find("created")->as_string();
    JAGE_CHECK(o.run("physics.collider.add", R"({"id": ")" + cid + R"(", "size": [2, 1, 4]})").ok);
    const ed::CommandResult buoy = o.run("buoyant.add", R"({"id": ")" + cid + R"(", "points": 6, "roll_limit": 20})");
    JAGE_CHECK(buoy.ok && o.num(buoy, "points") == 6 && o.num(buoy, "radius") > 0.3);
    JAGE_CHECK(!o.run("buoyant.add", R"({"id": ")" + cid + R"(", "points": 5})").ok);
    const ed::CommandResult weather = o.run("weather.set", R"({"preset": "Overcast", "target": "Storm", "transition_seconds": 30})");
    JAGE_CHECK(weather.ok && !o.str(weather, "created").empty());
    JAGE_CHECK(o.run("weather.set", R"({"wind_direction": 75})").ok);
    const ed::CommandResult snow = o.run("snow.set", R"({"amount": 0.8, "height": 1200})");
    JAGE_CHECK(snow.ok && !o.str(snow, "created").empty() && o.num(snow, "wind_direction") == 75 && o.num(snow, "slope") == 50);
    const ed::CommandResult deeper = o.run("snow.set", R"({"height_band": 300})");
    JAGE_CHECK(deeper.ok && o.str(deeper, "created").empty() && o.num(deeper, "height") == 1200 && o.num(deeper, "height_band") == 300);
    const ed::CommandResult wet = o.run("wetness.set", R"({"level": 0.75, "water": 0.5})");
    JAGE_CHECK(wet.ok && !o.str(wet, "created").empty() && o.num(wet, "level") == 0.75 && std::fabs(o.num(wet, "puddles") - 0.35) < 1e-6 && o.num(wet, "drying") == 1);
    const ed::CommandResult fuller = o.run("wetness.set", R"({"puddles": 0.5, "drying": 0})");
    JAGE_CHECK(fuller.ok && o.str(fuller, "created").empty() && o.num(fuller, "level") == 0.75 && o.num(fuller, "puddles") == 0.5);
    const ed::CommandResult shower = o.run("weather.zone.add", R"({"position": [0, 0, 0]})");
    const std::string zid = o.str(shower, "created");
    JAGE_CHECK(shower.ok && o.run("wetness.set", R"({"zone": ")" + zid + R"(", "level": 0.2})").ok);
    const ed::CommandResult rained = o.run("water.info", "{}");
    const j::Value* lies = rained.value.find("wetness");
    JAGE_CHECK(lies != nullptr && lies->find("id")->as_string() == o.str(wet, "created") && lies->find("level")->as_double() == 0.75);
    JAGE_CHECK(!o.run("wetness.set", R"({"zone": ")" + cid + R"(", "level": 1})").ok && o.run("entity.delete", R"({"id": ")" + zid + R"("})").ok);
    const ed::CommandResult light = o.run("entity.create", R"({"name": "Sun"})");
    const std::string lid = light.value.find("created")->as_string();
    JAGE_CHECK(o.run("component.add", R"({"id": ")" + lid + R"(", "type": "Light", "value": {"kind": "Directional"}})").ok);
    const ed::CommandResult sky = o.run("sky.set", R"({"time_of_day": 18.5, "aerosol_height": 2400, "aerosol_anisotropy": 0.7, "aerosol_albedo": 0.9, "aerosol_tint": [1, 0.5, 0.25], "moon_phase": 0.25, "night_sky": false, "airglow": 0.0001, "milky_way": 2})");
    JAGE_CHECK(sky.ok && o.str(sky, "sun") == lid && o.num(sky, "time_of_day") == 18.5);
    const ed::CommandResult info = o.run("water.info", "{}");
    JAGE_CHECK(info.ok && o.num(info, "lakes") == 1 && o.num(info, "rivers") == 1 && o.num(info, "buoyant") == 1 && o.num(info, "buoyancy_points") == 6);
    JAGE_CHECK(info.value.find("ocean") != nullptr && info.value.find("ocean")->find("preset")->as_string() == "Calm");
    JAGE_CHECK(info.value.find("weather")->find("target")->as_string() == "Storm" && info.value.find("sky")->find("time_of_day")->as_double() == 18.5);
    JAGE_CHECK(info.value.find("snow") != nullptr && info.value.find("snow")->find("height")->as_double() == 1200);
    const j::Value& sv = *info.value.find("sky");
    JAGE_CHECK(sv.find("aerosol_height")->as_double() == 2400 && std::fabs(sv.find("aerosol_anisotropy")->as_double() - 0.7) < 1e-6 && std::fabs(sv.find("aerosol_albedo")->as_double() - 0.9) < 1e-6);
    JAGE_CHECK(sv.find("aerosol_tint")->as_array().size() == 3 && sv.find("aerosol_tint")->as_array()[2].as_double() == 0.25);
    JAGE_CHECK(!o.run("sky.set", R"({"aerosol_tint": [1, "red", 0]})").ok);
    // the night sky's fields
    const j::Value* phase = sv.find("moon_phase");
    const j::Value* night = sv.find("night_sky");
    const j::Value* glow = sv.find("airglow");
    const j::Value* band = sv.find("milky_way");
    JAGE_CHECK(phase != nullptr && night != nullptr && glow != nullptr && band != nullptr);
    if (phase != nullptr && night != nullptr && glow != nullptr && band != nullptr)
        JAGE_CHECK(phase->as_double() == 0.25 && !night->as_bool() && std::fabs(glow->as_double() - 0.0001) < 1e-9 && band->as_double() == 2);
    // the moon apart from its light: as it comes, then set, a value out of its range clamped, a face that is no asset refused
    JAGE_CHECK(sv.find("moon_sky") != nullptr && sv.find("moon_sky")->as_double() == 1 && sv.find("moon_disc")->as_double() == 1 && sv.find("moon_disc_white")->as_double() == 0 &&
               sv.find("moon_angular_diameter")->as_double() == 0 && sv.find("moon_face")->as_string().empty());
    JAGE_CHECK(o.run("sky.set", R"({"moon_sky": 0.25, "moon_disc": 0.5, "moon_disc_white": 0.75, "moon_angular_diameter": 0.52, "moon_face": "000000000600dfac"})").ok);
    const ed::CommandResult moon_info = o.run("water.info", "{}");
    const j::Value* mv = moon_info.ok ? moon_info.value.find("sky") : nullptr;
    JAGE_CHECK(mv != nullptr && mv->find("moon_sky") != nullptr);
    if (mv != nullptr && mv->find("moon_sky") != nullptr)
        JAGE_CHECK(mv->find("moon_sky")->as_double() == 0.25 && mv->find("moon_disc")->as_double() == 0.5 && mv->find("moon_disc_white")->as_double() == 0.75 &&
                   std::fabs(mv->find("moon_angular_diameter")->as_double() - 0.52) < 1e-6 && mv->find("moon_face")->as_string() == "000000000600dfac" && mv->find("time_of_day")->as_double() == 18.5);
    JAGE_CHECK(o.run("sky.set", R"({"moon_sky": 7, "moon_face": ""})").ok && !o.run("sky.set", R"({"moon_face": "textures/no-such-moon.png"})").ok);
    const ed::CommandResult moon_back = o.run("water.info", "{}");
    JAGE_CHECK(moon_back.ok && moon_back.value.find("sky")->find("moon_sky")->as_double() == 1 && moon_back.value.find("sky")->find("moon_face")->as_string().empty());
    // the water and weather tier: the ocean's as ocean.add set it, the weather's through weather.set, an unknown name refused
    JAGE_CHECK(info.value.find("ocean")->find("tier")->as_string() == "Medium" && info.value.find("weather")->find("tier")->as_string() == "Auto");
    JAGE_CHECK(o.run("weather.set", R"({"tier": "Low"})").ok && !o.run("weather.set", R"({"tier": "Ultra"})").ok);
    // what sets the sun's shadow strength (manual 38, "The sun's shadow"): Mean by default, Disc through weather.set, an unknown name refused
    JAGE_CHECK(info.value.find("weather")->find("sun_shadow")->as_string() == "Mean");
    JAGE_CHECK(o.run("weather.set", R"({"sun_shadow": "Disc"})").ok && !o.run("weather.set", R"({"sun_shadow": "Cloudless"})").ok);
    JAGE_CHECK(o.run("water.info", "{}").value.find("weather")->find("sun_shadow")->as_string() == "Disc");
    JAGE_CHECK(o.run("weather.set", R"({"cloud_shading": "Volume"})").ok && !o.run("weather.set", R"({"cloud_shading": "Puffy"})").ok);
    JAGE_CHECK(o.run("water.info", "{}").value.find("weather")->find("cloud_shading")->as_string() == "Volume");
    JAGE_CHECK(o.run("weather.set", R"({"cloud_form": "Field"})").ok && !o.run("weather.set", R"({"cloud_form": "Fluffy"})").ok);
    // rain under a cover too thin for a raining cloud falls everywhere, and the command says where it falls
    const auto falls = [&](const char* args) { return o.run("weather.set", args).value.find("rain_falls")->as_string(); };
    JAGE_CHECK(falls(R"({"preset": "Custom", "cloud_form": "Types", "cloud_coverage": 0.1, "rain": 0.8})") == "everywhere" && falls(R"({"cloud_coverage": 0.5})") == "under the clouds that rain");
    JAGE_CHECK(falls(R"({"rain_source": "Everywhere"})") == "everywhere" && o.run("water.info", "{}").value.find("weather")->find("rain_source")->as_string() == "Everywhere");
    JAGE_CHECK(falls(R"({"rain_source": "Clouds", "rain": 0})") == "nowhere" && !o.run("weather.set", R"({"rain_source": "Drains"})").ok);
    for (int edit = 0; edit < 4; ++edit) JAGE_CHECK(o.run("edit.undo", "{}").ok);
    JAGE_CHECK(o.run("water.info", "{}").value.find("weather")->find("cloud_form")->as_string() == "Field" && o.run("weather.set", R"({"cloud_form": "Types"})").ok);
    JAGE_CHECK(o.run("weather.set", R"({"cloud_light": 0.5})").ok && o.run("water.info", "{}").value.find("weather")->find("cloud_light")->as_double() == 0.5);
    JAGE_CHECK(o.run("weather.set", R"({"sun_light_scale": 0.4})").ok && std::fabs(o.run("water.info", "{}").value.find("weather")->find("sun_light_scale")->as_double() - 0.4) < 1e-6);
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    JAGE_CHECK(o.run("water.info", "{}").value.find("weather")->find("tier")->as_string() == "Low");
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    // the moon's two steps go first
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    JAGE_CHECK(o.run("water.info", "{}").value.find("sky")->find("moon_sky")->as_double() == 0.25);
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    // one undo takes the sky back and leaves the weather
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    const ed::CommandResult after = o.run("water.info", "{}");
    JAGE_CHECK(after.value.find("sky") == nullptr && after.value.find("weather") != nullptr);
}

// Acceptance (manual 37, "Shore surf"): the ocean's and a lake's surf values are one undoable edit each, clamped to their ranges
JAGE_TEST(water, the_shore_surf_is_an_undoable_edit_of_the_ocean_and_a_lake) {
    Open o("surf");
    JAGE_CHECK(o.run("ocean.add", R"({"preset": "Calm"})").ok);
    const std::uint64_t e0 = o.s.edit_count();
    const ed::CommandResult ocean = o.run("ocean.add", R"({"surf_height": 1.2, "surf_reach": 10, "surf_foam": 9, "surf_variation": 0.25, "surf_drying": 99})");
    const j::Value* surf = ocean.value.find("surf");
    JAGE_CHECK(ocean.ok && surf != nullptr && o.s.edit_count() == e0 + 1);
    if (surf == nullptr) return;
    JAGE_CHECK(std::fabs(surf->find("height")->as_double() - 1.2) < 1e-6 && surf->find("reach")->as_double() == 10 && surf->find("foam")->as_double() == 4 && surf->find("wavelength")->as_double() == 24);
    JAGE_CHECK(surf->find("variation")->as_double() == 0.25 && surf->find("breakup")->as_double() == 0.5 && surf->find("channels")->as_double() == 1 && surf->find("drying")->as_double() == 15);
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    const ed::CommandResult back = o.run("ocean.add", "{}");
    JAGE_CHECK(back.ok && back.value.find("surf")->find("height")->as_double() == 0);
    const ed::CommandResult lake = o.run("water.add", R"({"position": [100, 3, 0], "size": [20, 2, 20], "surf_height": 0.8, "surf_band": 6, "surf_channels": 0.25})");
    JAGE_CHECK(lake.ok && lake.value.find("surf") != nullptr && std::fabs(lake.value.find("surf")->find("height")->as_double() - 0.8) < 1e-6 && lake.value.find("surf")->find("band")->as_double() == 6 && lake.value.find("surf")->find("channels")->as_double() == 0.25);
}

// Acceptance (manual 37, "Underwater"): caustics, shafts and distortion are one undoable edit of the ocean and of a lake, held to 0 to 1
JAGE_TEST(water, the_underwater_view_is_an_undoable_edit_of_the_ocean_and_a_lake) {
    Open o("underwater");
    const auto value = [](const ed::CommandResult& r, const char* key) { const j::Value* u = r.value.find("underwater"); return u != nullptr && u->find(key) != nullptr ? u->find(key)->as_double() : -1.0; };
    const ed::CommandResult plain = o.run("ocean.add", "{}");
    JAGE_CHECK(plain.ok && value(plain, "caustics") == 0 && value(plain, "shafts") == 0.5);
    const std::uint64_t e0 = o.s.edit_count();
    const ed::CommandResult set = o.run("ocean.add", R"({"caustics": 0.75, "shafts": 4, "underwater_distortion": 0})");
    JAGE_CHECK(set.ok && o.s.edit_count() == e0 + 1 && value(set, "caustics") == 0.75 && value(set, "shafts") == 1 && value(set, "distortion") == 0);
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    JAGE_CHECK(value(o.run("ocean.add", "{}"), "caustics") == 0);
    JAGE_CHECK(!o.run("ocean.add", R"({"caustics": "nan"})").ok);
    const ed::CommandResult lake = o.run("water.add", R"({"position": [100, 3, 0], "size": [20, 2, 20], "caustics": 0.5})");
    JAGE_CHECK(lake.ok && value(lake, "caustics") == 0.5 && value(lake, "shafts") == 0.5);
}

// Acceptance (manual 37, "Dry volumes"): a volume is one undoable edit, water.sample names the one that keeps the ocean out, a mask
// texture of the project reads, a lake inside a volume stays.
JAGE_TEST(water, a_dry_volume_is_an_undoable_edit_that_the_water_query_names) {
    Open o("dry");
    JAGE_CHECK(o.run("ocean.add", R"({"preset": "Calm", "level": 0})").ok);
    const auto wet = [&](double x, double y = -3) { return o.run("water.sample", R"({"position": [)" + std::to_string(x) + ", " + std::to_string(y) + ", 0]}"); };
    const std::uint64_t e0 = o.s.edit_count();
    const ed::CommandResult box = o.run("water.excluder.add", R"({"position": [50, -4, 0], "size": [20, 12, 20]})");
    JAGE_CHECK(box.ok && o.str(box, "shape") == "Box" && !o.str(box, "created").empty() && o.s.edit_count() == e0 + 1);
    const ed::CommandResult inside = wet(50), beside = wet(70);
    JAGE_CHECK(!inside.value.find("water")->as_bool() && o.str(inside, "excluder") == o.str(box, "id"));
    JAGE_CHECK(beside.value.find("water")->as_bool() && o.str(beside, "excluder").empty());
    // a pond on the dry floor
    JAGE_CHECK(o.run("water.add", R"({"position": [50, -7, 0], "size": [6, 2, 6]})").ok);
    const ed::CommandResult pond = wet(50, -7);
    JAGE_CHECK(pond.value.find("water")->as_bool() && std::fabs(o.num(pond, "height") + 6) < 1e-4 && o.str(pond, "excluder") == o.str(box, "id"));
    // the left half of a texture 40 m wide
    jage::assets::Image half;
    half.width = half.height = 16;
    half.pixels.assign(16 * 16 * 4, 255);
    for (std::size_t z = 0; z < 16; ++z)
        for (std::size_t x = 8; x < 16; ++x) for (std::size_t c = 0; c < 3; ++c) half.pixels[(z * 16 + x) * 4 + c] = 0;
    JAGE_CHECK(p::create_directories(p::join(o.root, "assets/water")) && p::write_file(p::join(o.root, "assets/water/half_mask.png"), jage::assets::encode_png(half)) && o.run("asset.scan", "{}").ok);
    JAGE_CHECK(!o.run("water.excluder.add", R"({"position": [200, 0, 0], "shape": "Mask"})").ok && !o.run("water.excluder.add", R"({"position": [200, 0, 0], "mask": "water/none.png"})").ok);
    const ed::CommandResult mask = o.run("water.excluder.add", R"({"position": [200, 0, 0], "size": [40, 20, 40], "mask": "water/half_mask.png"})");
    JAGE_CHECK(mask.ok && o.str(mask, "shape") == "Mask" && o.str(mask, "waters") == "Sea" && o.str(box, "waters") == "Sea");
    JAGE_CHECK(!wet(198.5).value.find("water")->as_bool() && wet(201.5).value.find("water")->as_bool());
    // its file changes: the next query reads the other half
    for (std::size_t i = 0; i < 256; ++i) for (std::size_t c = 0; c < 3; ++c) half.pixels[i * 4 + c] = static_cast<std::uint8_t>(255 - half.pixels[i * 4 + c]);
    JAGE_CHECK(p::write_file(p::join(o.root, "assets/water/half_mask.png"), jage::assets::encode_png(half)) && o.run("asset.scan", "{}").ok);
    o.s.poll_assets();
    JAGE_CHECK(wet(198.5).value.find("water")->as_bool() && !wet(201.5).value.find("water")->as_bool());
    JAGE_CHECK(o.num(o.run("water.info", "{}"), "excluders") == 2);
    JAGE_CHECK(o.run("water.excluder.add", R"({"id": ")" + o.str(box, "id") + R"(", "size": [60, 12, 20]})").ok && !wet(70).value.find("water")->as_bool());
    JAGE_CHECK(o.run("edit.undo", "{}").ok && wet(70).value.find("water")->as_bool() && !wet(56, -4).value.find("water")->as_bool());
}

// Acceptance (manual 37, "Masks from the ground"): the ground below the sea makes a mask inside one volume's box, and one volume per
// basin of the world in one undo step; a second run replaces them; the Inspector's button runs it.
JAGE_TEST(water, the_ground_below_the_sea_makes_the_masks) {
    const terrain_test::World world("editor-dry-ground", 33);
    // 2 m samples over x -128 to 0, z 256 to 384: ground 10 m up with two round hollows, 14 and 8 m wide and 6 and 3 m under the sea
    const auto hollow = [&](std::uint32_t cx, std::uint32_t cz, double radius, float bottom) {
        for (std::uint32_t z = 0; z < 65; ++z)
            for (std::uint32_t x = 0; x < 65; ++x) {
                const double d = 2 * std::hypot(static_cast<double>(x) - cx, static_cast<double>(z) - cz);
                if (d < radius) world.base(x, z, bottom);
            }
    };
    hollow(20, 20, 14, -6);
    hollow(48, 44, 8, -3);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(world.folder, error) && s.open_scene("world", error) != nullptr);
    const auto run = [&](const char* name, const std::string& json) { return s.run(name, parse(json)); };
    const auto wet = [&](double x, double z) { const ed::CommandResult r = run("water.sample", R"({"position": [)" + std::to_string(x) + ", -1, " + std::to_string(z) + "]}"); return r.ok && r.value.find("water")->as_bool(); };
    JAGE_CHECK(!run("water.excluder.mask", R"({"all": true})").ok);  // no Ocean and no level
    JAGE_CHECK(run("ocean.add", R"({"preset": "Calm", "level": 0})").ok);
    // the hollows' middles in the world
    const double ax = -128 + 40, az = 256 + 40, bx = -128 + 96, bz = 256 + 88;
    const ed::CommandResult box = run("water.excluder.add", R"({"position": [-90, 0, 298], "size": [50, 4, 50]})");
    JAGE_CHECK(box.ok);
    const j::Value* id = box.value.find("id");
    const std::uint64_t e0 = s.edit_count();
    const ed::CommandResult one = run("water.excluder.mask", R"({"id": ")" + (id != nullptr ? id->as_string() : std::string()) + R"("})");
    if (!one.ok) std::printf("    %s\n", one.error.c_str());
    JAGE_CHECK(one.ok && one.value.find("volumes")->as_double() == 1 && one.value.find("deepest_m")->as_double() == 6);
    JAGE_CHECK(!wet(ax, az) && wet(bx, bz) && wet(ax + 24, az));
    JAGE_CHECK(s.undo().ok && s.edit_count() > e0 && !wet(ax + 20, az));  // the box again
    JAGE_CHECK(run("entity.delete", R"({"ids": [")" + (id != nullptr ? id->as_string() : std::string()) + R"("]})").ok);
    const std::size_t entities = s.active()->doc->all().size();
    {  // a client's call in an open window, where its scan by itself would go on beside the frames
        const bool started = jage::jobs::started();
        if (!started) jage::jobs::start();
        s.frame_loop = true;
        const ed::Session::Unattended client(s);
        const ed::CommandResult r = run("water.excluder.mask", R"({"all": true})");
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok && s.active()->doc->all().size() == entities + 2 && s.undo().ok && s.active()->doc->all().size() == entities);
        s.frame_loop = false;
        if (!started) jage::jobs::stop();
    }
    const ed::CommandResult all = run("water.excluder.mask", R"({"all": true})");
    if (!all.ok) std::printf("    %s\n", all.error.c_str());
    JAGE_CHECK(all.ok && all.value.find("volumes")->as_double() == 2 && s.active()->doc->all().size() == entities + 2);
    JAGE_CHECK(!wet(ax, az) && !wet(bx, bz) && wet(ax + 30, az + 30));
    const ed::CommandResult again = run("water.excluder.mask", R"({"all": true})");
    JAGE_CHECK(again.ok && s.active()->doc->all().size() == entities + 2 && !wet(ax, az));
    if (all.ok) {
        const std::string file = all.value.find("masks")->as_array()[0].as_string();
        JAGE_CHECK(p::exists(p::join(world.folder, file)));
        JAGE_CHECK(s.undo().ok && s.undo().ok && !p::exists(p::join(world.folder, file)) && s.active()->doc->all().size() == entities && wet(ax, az));
        // from a cell of an open streamed world the volumes go to the world's document too
        (void)s.begin_world_editing("world");
        JAGE_CHECK(s.load_scene("world/000_000", false, error) != nullptr);
        s.set_active("world/000_000");
        JAGE_CHECK(run("water.excluder.mask", R"({"all": true})").ok && s.active()->name == "world" && s.active()->doc->all().size() == entities + 2 && !wet(bx, bz));
        JAGE_CHECK(s.undo().ok && s.document("world")->doc->all().size() == entities && !p::exists(p::join(world.folder, file)));
        s.end_world_editing();
    }
    bool button = false;
    for (const ed::InspectorAction& a : ed::inspector_action_registry.all()) {
        j::Value params;
        if (a.component == "WaterExcluder" && a.params(s, "aaaaaa", {}, params)) button = params.find("id")->as_string() == "aaaaaa" && a.command == "water.excluder.mask";
    }
    JAGE_CHECK(button);
}

// A pond with a moat around it: two hollows with one middle are two masks, and a volume's own mask leaves theirs alone.
JAGE_TEST(water, hollows_around_one_middle_have_a_mask_each) {
    const terrain_test::World world("editor-dry-ring", 33);
    for (std::uint32_t z = 0; z < 65; ++z)
        for (std::uint32_t x = 0; x < 65; ++x) {
            const double d = 2 * std::hypot(static_cast<double>(x) - 32, static_cast<double>(z) - 32);
            if (d < 10 || (d > 22 && d < 34)) world.base(x, z, -4);
        }
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(world.folder, error) && s.open_scene("world", error) != nullptr);
    const auto run = [&](const char* name, const std::string& json) { return s.run(name, parse(json)); };
    const auto wet = [&](double x, double z) { const ed::CommandResult r = run("water.sample", R"({"position": [)" + std::to_string(x) + ", -1, " + std::to_string(z) + "]}"); return r.ok && r.value.find("water")->as_bool(); };
    const auto held = [&] { return !wet(-64, 320) && !wet(-64 + 28, 320) && !wet(-64, 320 - 28) && wet(-64 + 52, 320); };
    JAGE_CHECK(run("ocean.add", R"({"preset": "Calm", "level": 0})").ok);
    const ed::CommandResult all = run("water.excluder.mask", R"({"all": true})");
    if (!all.ok) std::printf("    %s\n", all.error.c_str());
    JAGE_CHECK(all.ok && all.value.find("volumes")->as_double() == 2 && held());
    if (!all.ok) return;
    const j::Array& files = all.value.find("masks")->as_array();
    JAGE_CHECK(files.size() == 2 && files[0].as_string() != files[1].as_string());
    JAGE_CHECK(run("water.excluder.mask", R"({"all": true})").ok && held());
    const std::string pond = R"({"position": [-64, 0, 320], "size": [24, 10, 24]})";
    const ed::CommandResult box = run("water.excluder.add", pond);
    JAGE_CHECK(box.ok && run("water.excluder.mask", R"({"id": ")" + box.value.find("id")->as_string() + R"("})").ok && held());
}

// Acceptance (manual 38, "Weather zones"): a zone is one undoable edit that starts as the world's weather, its values make it Custom,
// weather.zone.set moves and edits it, and weather.sample answers the world's weather outside, the zone's inside and the blend between.
JAGE_TEST(water, a_weather_zone_is_an_undoable_edit_and_the_weather_at_a_point_blends_it) {
    Open o("zone");
    JAGE_CHECK(!o.run("weather.zone.add", R"({"position": [0, 0, 0]})").ok);  // a zone needs the world's weather
    JAGE_CHECK(o.run("weather.set", R"({"preset": "Custom", "wind_speed": 6, "wind_direction": 40, "fog_density": 0.0003})").ok);
    const std::uint64_t e0 = o.s.edit_count();
    const ed::CommandResult zone = o.run("weather.zone.add", R"({"position": [1000, 0, 0], "size": [400, 300, 400], "blend": 60, "wind_speed": 14, "rain": 0.8})");
    JAGE_CHECK(zone.ok && !o.str(zone, "created").empty() && o.s.edit_count() == e0 + 1);
    // the values given, the rest the world's
    JAGE_CHECK(o.num(zone, "wind_speed") == 14 && std::fabs(o.num(zone, "rain") - 0.8) < 1e-6 && o.num(zone, "wind_direction") == 40 && std::fabs(o.num(zone, "fog_density") - 0.0003) < 1e-9);
    const auto at = [&](double x) { return o.run("weather.sample", R"({"position": [)" + std::to_string(x) + R"(, 10, 0]})"); };
    // the gust fronts (manual 38, "Gust fronts"): the wind at a place differs from the wind 20 m on, a steady wind is the same everywhere
    JAGE_CHECK(o.run("weather.set", R"({"gustiness": 0.8, "gust_size": 24, "gust_shelter": 0.5})").ok);
    const ed::CommandResult info = o.run("water.info", "{}");
    JAGE_CHECK(info.value.find("weather")->find("gust_size")->as_double() == 24 && info.value.find("weather")->find("gust_shelter")->as_double() == 0.5);
    double least = 1e9, most = 0;
    for (int i = 0; i < 40; ++i) {
        const double x = at(i * 7.0).value.find("wind")->as_array()[0].as_double();
        least = std::min(least, x); most = std::max(most, x);
    }
    JAGE_CHECK(most > least + 0.5 && o.num(at(0), "exposure") == 1);
    JAGE_CHECK(o.run("weather.set", R"({"gustiness": 0})").ok && at(0).value.find("wind")->as_array()[0].as_double() == at(20).value.find("wind")->as_array()[0].as_double());
    const ed::CommandResult outside = at(0), inside = at(1000), border = at(830);
    std::printf("    outside %.2f m/s, inside %.2f, at the border %.2f (zones %zu)\n", o.num(outside, "wind_speed"), o.num(inside, "wind_speed"), o.num(border, "wind_speed"), border.value.find("zones")->as_array().size());
    JAGE_CHECK(outside.ok && o.num(outside, "wind_speed") == 6 && outside.value.find("zones")->as_array().empty());
    JAGE_CHECK(o.num(inside, "wind_speed") == 14 && std::fabs(o.num(inside, "rain") - 0.8) < 1e-6);
    JAGE_CHECK(o.num(border, "wind_speed") > 6 && o.num(border, "wind_speed") < 14);
    const j::Value& z0 = border.value.find("zones")->as_array()[0];
    JAGE_CHECK(z0.find("id")->as_string() == o.str(zone, "id") && z0.find("weight")->as_double() > 0 && z0.find("weight")->as_double() < 1);
    // weather.zone.set moves it and turns it into a sphere: the old centre is outside
    const ed::CommandResult set = o.run("weather.zone.set", R"({"id": ")" + o.str(zone, "id") + R"(", "position": [0, 0, 0], "shape": "Sphere", "radius": 150, "preset": "Storm"})");
    JAGE_CHECK(set.ok && o.str(set, "shape") == "Sphere");
    JAGE_CHECK(o.num(at(1000), "wind_speed") == 6 && o.num(at(0), "wind_speed") > 14);
    JAGE_CHECK(!o.run("weather.zone.set", R"({"id": ")" + o.str(zone, "id") + R"(", "shape": "Cone"})").ok);
    JAGE_CHECK(o.num(o.run("water.info", "{}"), "weather_zones") == 1);
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    JAGE_CHECK(o.num(at(1000), "wind_speed") == 14);
    // the mist (manual 38, "Mist"): weather.set gives the world's and keeps the preset, a zone its own or, below 0, the world's
    const ed::CommandResult mist = o.run("weather.set", R"({"mist": 0.6, "mist_density": 0.02, "mist_height": 40, "mist_start": 2, "mist_gather": 0.5, "mist_patches": 0.9, "mist_patch_size": 250})");
    JAGE_CHECK(mist.ok && std::fabs(o.num(mist, "mist") - 0.6) < 1e-6);
    JAGE_CHECK(!o.run("weather.set", R"({"mist": "thick"})").ok);
    // a ready setting writes the mist's fields and keeps its strength, a value given beside it counts, and the inspector has a button for each
    const auto held = [&](std::string_view field) {
        const auto& doc = *o.s.active()->doc;
        for (const jage::scene::LocalId id : doc.all()) {
            const auto& parts = doc.find(id)->components;
            if (const auto it = parts.find("Weather"); it != parts.end() && it->second.find(field) != nullptr) return it->second.find(field)->as_double();
        }
        return -1e9;
    };
    const auto near = [&](std::string_view field, double value) { return std::fabs(held(field) - value) < 1e-6; };
    JAGE_CHECK(o.run("weather.set", R"({"mist_setting": "Thick Valley Fog", "mist_patches": 0.3})").ok);
    JAGE_CHECK(near("mist", 0.6) && near("mist_density", 0.014) && near("mist_height", 88) && near("mist_softness", 0) && near("mist_start", 0) && near("mist_gather", 1) && near("mist_patches", 0.3));
    int buttons = 0;
    for (const ed::InspectorAction& b : ed::inspector_action_registry.all()) {
        if (b.component != "Weather" || !b.id.starts_with("mist-")) continue;
        for (const jage::scene::LocalId id : o.s.active()->doc->all()) {
            j::Value params;
            if (!b.params(o.s, id.str(), {}, params)) continue;
            JAGE_CHECK(o.s.active()->doc->find(id)->components.contains("Weather") && b.command == "weather.set" && o.s.run("weather.set", params).ok);
            ++buttons;
            if (b.id == "mist-morning-fog") JAGE_CHECK(near("mist_density", 0.012) && near("mist_height", 44) && near("mist_patches", 0));
        }
    }
    JAGE_CHECK(buttons == 3);
    JAGE_CHECK(o.run("weather.set", R"({"mist": 0, "mist_softness": 0})").ok && o.run("weather.set", R"({"mist_setting": "Thin Haze"})").ok && near("mist", 1) && near("mist_softness", 1));
    JAGE_CHECK(!o.run("weather.set", R"({"mist_setting": "Pea Soup"})").ok);
    JAGE_CHECK(o.run("water.info", "{}").value.find("weather")->find("mist")->as_double() == 1);
    JAGE_CHECK(o.run("weather.set", R"({"mist": 0})").ok);
    // the fog layer (manual 38, "The fog layer"): weather.set gives the world's, a zone its own density, weather.sample answers both
    const ed::CommandResult layer = o.run("weather.set", R"({"fog_layer_density": 0.0039, "fog_layer_height": 120, "fog_layer_albedo": 0.97})");
    JAGE_CHECK(layer.ok && std::fabs(o.num(layer, "fog_layer_density") - 0.0039) < 1e-9 && o.num(layer, "fog_layer_height") == 120);
    JAGE_CHECK(!o.run("weather.set", R"({"fog_layer_height": "high"})").ok);
    const ed::CommandResult thick = o.run("weather.zone.set", R"({"id": ")" + o.str(zone, "id") + R"(", "fog_layer_density": 0.008})");
    JAGE_CHECK(thick.ok && std::fabs(o.num(thick, "fog_layer_density") - 0.008) < 1e-9);
    const ed::CommandResult in_layer = at(1000), out_layer = at(0);
    JAGE_CHECK(std::fabs(o.num(in_layer, "fog_layer_density") - 0.008) < 1e-9 && std::fabs(o.num(out_layer, "fog_layer_density") - 0.0039) < 1e-9);
    JAGE_CHECK(o.num(in_layer, "fog_layer_height") == 120 && std::fabs(o.num(out_layer, "fog_layer_albedo") - 0.97) < 1e-6);
    // sun_light_scale on Weather and WeatherZone: blends across the zone edge and keeps preset when set on a preset zone
    JAGE_CHECK(o.run("weather.set", R"({"sun_light_scale": 1.0})").ok);
    const ed::CommandResult cleared = o.run("weather.zone.set", R"({"id": ")" + o.str(zone, "id") + R"(", "preset": "Clear"})");
    JAGE_CHECK(cleared.ok && o.num(cleared, "wind_speed") != 14.0);
    const ed::CommandResult dim = o.run("weather.zone.set", R"({"id": ")" + o.str(zone, "id") + R"(", "sun_light_scale": 0.3})");
    JAGE_CHECK(dim.ok && o.num(dim, "wind_speed") == o.num(cleared, "wind_speed") && std::fabs(o.num(dim, "sun_light_scale") - 0.3) < 1e-6);
    JAGE_CHECK(std::fabs(o.num(at(0), "sun_light_scale") - 1.0) < 1e-6 && std::fabs(o.num(at(1000), "sun_light_scale") - 0.3) < 1e-6);
    JAGE_CHECK(o.num(at(830), "sun_light_scale") > 0.3 && o.num(at(830), "sun_light_scale") < 1.0);
    // a Custom weather's cloud type: set, answered back, read by weather.sample; out of range clamped
    const ed::CommandResult custom = o.run("weather.set", R"({"preset": "Custom", "target": "Custom", "cloud_type": 0.9})");
    JAGE_CHECK(custom.ok && std::fabs(o.num(custom, "cloud_type") - 0.9) < 1e-6);
    const ed::CommandResult sampled = o.run("weather.sample", R"({"position": [0, 1, 0]})");
    JAGE_CHECK(sampled.ok && std::fabs(o.num(sampled, "cloud_type") - 0.9) < 1e-6);
    JAGE_CHECK(std::fabs(o.num(o.run("weather.set", R"({"cloud_type": 3})"), "cloud_type") - 1.0) < 1e-6);
}

// Acceptance (manual 38, "Clouds and the land"): every height of the clouds is a field weather.set and weather.zone.set write in one edit, a zone
// takes the world's until it has its own, and weather.sample names the clouds over a point.
JAGE_TEST(water, the_heights_of_the_clouds_are_undoable_edits_and_the_sample_names_the_clouds_over_a_point) {
    Open o("heights");
    const ed::CommandResult set = o.run("weather.set", R"({"preset": "Custom", "target": "Custom", "cloud_coverage": 0.9, "cloud_altitude": 900, "cloud_altitude_above": "Ground", "target_altitude": 2400,
        "cloud_thickness": 600, "cloud_day_rise": 300, "cloud_spread": 250, "cloud_terrain": 0.5, "cloud_peaks": 0.6, "second_coverage": 0.7, "second_density": 0.4,
        "second_altitude": 4200, "second_thickness": 350, "second_type": 0.3})");
    JAGE_CHECK(set.ok);
    const j::Value info = o.run("water.info", "{}").value;
    const j::Value* w = info.find("weather");
    const auto is = [&](const char* key, double value) { const j::Value* v = w == nullptr ? nullptr : w->find(key); return v != nullptr && std::fabs(v->as_double() - value) < 1e-6; };
    JAGE_CHECK(is("cloud_altitude", 900) && is("target_altitude", 2400) && is("cloud_thickness", 600) && is("cloud_day_rise", 300) && is("cloud_spread", 250) && is("cloud_terrain", 0.5));
    JAGE_CHECK(is("cloud_peaks", 0.6) && is("second_coverage", 0.7) && is("second_density", 0.4) && is("second_altitude", 4200) && is("second_thickness", 350) && is("second_type", 0.3));
    JAGE_CHECK(w->find("cloud_altitude_above")->as_string() == "Ground");
    JAGE_CHECK(!o.run("weather.set", R"({"cloud_altitude_above": "Clouds"})").ok && !o.run("weather.set", R"({"cloud_spread": "wide"})").ok);
    JAGE_CHECK(o.run("weather.set", R"({"cloud_altitude_above": "Sea", "cloud_spread": 0, "cloud_day_rise": 0, "second_coverage": 0, "cloud_coverage": 1})").ok);
    const ed::CommandResult zone = o.run("weather.zone.add", R"({"position": [5000, 0, 0], "size": [1000, 300, 1000], "blend": 50})");
    const auto at = [&](double x) { return o.run("weather.sample", R"({"position": [)" + std::to_string(x) + R"(, 0, 0]})"); };
    JAGE_CHECK(zone.ok && o.num(at(5000), "cloud_altitude") == 900);
    JAGE_CHECK(o.run("weather.zone.set", R"({"id": ")" + o.str(zone, "id") + R"(", "cloud_altitude": 1600, "cloud_terrain": 0, "cloud_peaks": 0.1})").ok);
    const ed::CommandResult inside = at(5000), outside = at(0);
    JAGE_CHECK(o.num(inside, "cloud_altitude") == 1600 && o.num(outside, "cloud_altitude") == 900);
    const j::Value* over = outside.value.find("clouds");
    JAGE_CHECK(over != nullptr && over->find("base")->is_number() && over->find("top")->as_double() >= over->find("base")->as_double() && over->find("land")->type() == j::Type::String);
    // a flat scene has no land under its clouds
    JAGE_CHECK(over != nullptr && over->find("highest_ground") == nullptr);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.num(at(5000), "cloud_altitude") == 900);
}

// Bug: weather.sample named the clouds of the scene's place, not of the world's, once a Flat world's origin had moved; the zones it names were right.
JAGE_TEST(water, the_sample_names_the_clouds_of_the_worlds_place_under_a_moved_flat_origin) {
    Open o("flat-origin");
    JAGE_CHECK(o.run("weather.set", R"({"preset": "Custom", "cloud_coverage": 0.45, "cloud_altitude": 1500, "cloud_type": 0.6, "wind_speed": 3})").ok);
    const auto clouds = [&](double x, double z) {
        const ed::CommandResult r = o.run("weather.sample", R"({"seconds": 20, "position": [)" + std::to_string(x) + ", 0, " + std::to_string(z) + "]}");
        const j::Value* v = r.value.find("clouds");
        return v == nullptr ? std::string() : j::write(*v);
    };
    constexpr double kAt[4][2] = {{0, 0}, {900, -300}, {-2400, 1700}, {5200, 3100}}, kBy[2] = {517, -313};
    std::string before[4];
    for (int i = 0; i < 4; ++i) before[i] = clouds(kAt[i][0], kAt[i][1]);
    const std::string origin = o.str(o.run("entity.create", R"({"name": "Origin"})"), "created");
    o.s.active()->doc->find(jage::scene::LocalId::parse(origin))->components["SceneOrigin"] = parse(R"({"$v": 2, "space": "Flat", "ecef": [517, 0, -313], "frame_ecef": [0, 0, 0], "moves": 1})");
    int others = 0;
    for (int i = 0; i < 4; ++i) {
        JAGE_CHECK(!before[i].empty() && clouds(kAt[i][0] - kBy[0], kAt[i][1] - kBy[1]) == before[i]);
        others += clouds(kAt[i][0], kAt[i][1]) != before[i] ? 1 : 0;
    }
    JAGE_CHECK(others > 0);
}

// Bug: component.add read a value without a version as the first version's: a new Custom weather took the clouds of before the types, a camera's
// Auto exposure turned Fixed. A value without a version is today's; one that names version 1 migrates.
JAGE_TEST(water, component_add_reads_a_value_in_todays_fields_as_todays_version) {
    Open o("add-version");
    const auto field = [&](const char* type, const char* value, const char* name) {
        const std::string id = o.str(o.run("entity.create", R"({"name": "T"})"), "created");
        JAGE_CHECK(!id.empty() && o.run("component.add", R"({"id": ")" + id + R"(", "type": ")" + type + R"(", "value": )" + value + "}").ok);
        const j::Value* v = o.s.active()->doc->find(jage::scene::LocalId::parse(id))->components.at(type).find(name);
        return v == nullptr ? std::string("none") : v->type() == j::Type::String ? v->as_string() : std::to_string(v->as_double());
    };
    JAGE_CHECK(field("Weather", R"({"preset": "Custom", "cloud_coverage": 0.4})", "cloud_form") == "Types");
    JAGE_CHECK(field("Weather", R"({"$v": 1, "preset": "Custom"})", "cloud_form") == "Field");
    // version 2 had no showers: a Custom weather's rain goes on falling everywhere
    JAGE_CHECK(field("Weather", R"({"preset": "Custom", "rain": 1})", "rain_source") == "Clouds" && field("Weather", R"({"$v": 2, "preset": "Custom", "rain": 1})", "rain_source") == "Everywhere");
    JAGE_CHECK(field("Camera", R"({"exposure_mode": "Auto"})", "exposure_mode") == "Auto" && field("Camera", R"({"$v": 1, "exposure": 2.0})", "ev100") == std::to_string(14.0));
    JAGE_CHECK(field("Light", R"({"intensity": 5})", "intensity") == std::to_string(5.0));
}

// Clouds and mist are drawn under a Sky only: weather.set and the Weather's card say so while the scene has none, and the card's button gives it one.
JAGE_TEST(water, a_weather_without_a_sky_says_what_is_missing_and_offers_it) {
    Open o("no-sky");
    const auto warned = [&](const ed::CommandResult& r) { return o.str(r, "warning").starts_with("Clouds and mist need a Sky"); };
    const ed::CommandResult bare = o.run("weather.set", R"({"mist_setting": "Morning Fog"})");
    JAGE_CHECK(bare.ok && warned(bare) && o.str(bare, "warning").find("sky.set") != std::string::npos);
    const std::string select = R"({"ids": [")" + o.str(bare, "id") + R"("]})";
    // the card of the selected Weather: whether it offers a Sky, and its button pressed
    const auto offers = [&](bool press) {
        JAGE_CHECK(o.run("selection.set", select).ok);
        const std::unique_ptr<ed::Panel> panel = ed::make_panel("inspector");
        jage::ui::Document doc;
        panel->build(o.s, doc.root());
        JAGE_CHECK(doc.root().find("component-Weather") != nullptr);
        jage::ui::Element* line = doc.root().find("weather-no-sky");
        jage::ui::Element* button = doc.root().find("weather-set-sky");
        if (line == nullptr || button == nullptr || !button->enabled() || !button->on_click) return false;
        JAGE_CHECK(line->children().front()->text() == "Clouds and mist need a Sky, and this scene has none. The Weather draws its rain and a haze in the scene's own light");
        if (press) button->on_click(*button);
        return true;
    };
    // the line says what is drawn without one, and follows the field on a card that stands
    {
        JAGE_CHECK(o.run("selection.set", select).ok);
        const std::unique_ptr<ed::Panel> panel = ed::make_panel("inspector");
        jage::ui::Document doc;
        panel->build(o.s, doc.root());
        const ed::CommandResult own = o.run("weather.set", R"({"fog_source": "Environment"})");
        JAGE_CHECK(own.ok && o.str(own, "warning").starts_with("Clouds need a Sky, and this scene has none. The Weather draws its rain, and the fog is the Environment's"));
        JAGE_CHECK(o.run("water.info", "{}").value.find("weather")->find("fog_source")->as_string() == "Environment" && !o.run("weather.set", R"({"fog_source": "Sky"})").ok);
        panel->tick(o.s, doc.root(), 0.016f);
        const jage::ui::Element* line = doc.root().find("weather-no-sky");
        JAGE_CHECK(line != nullptr && line->children().front()->text() == "Clouds need a Sky, and this scene has none. The Weather draws its rain, and the fog is the Environment's");
        JAGE_CHECK(o.run("weather.set", R"({"fog_source": "Weather"})").ok);
    }
    JAGE_CHECK(offers(true));
    const ed::CommandResult lit = o.run("weather.set", R"({"mist": 0.5})");
    const ed::CommandResult info = o.run("water.info", "{}");
    const j::Value* made = info.value.find("sky");
    JAGE_CHECK(made != nullptr && lit.ok && !warned(lit) && !offers(false));
    if (made == nullptr) return;
    JAGE_CHECK(o.run("entity.delete", R"({"id": ")" + made->find("id")->as_string() + R"("})").ok && offers(false));
    // a Sky in a prefab the scene places counts
    const ed::CommandResult sky = o.run("sky.set", "{}");
    JAGE_CHECK(sky.ok && o.run("prefab.create", R"({"name": "Day", "ids": [")" + o.str(sky, "id") + R"("]})").ok);
    const auto& doc = *o.s.active()->doc;
    for (const jage::scene::LocalId id : doc.all()) JAGE_CHECK(!doc.find(id)->components.contains("Sky"));
    JAGE_CHECK(!warned(o.run("weather.set", R"({"mist": 0.6})")) && !offers(false));
}

// In Play the running world is asked: a Sky the game makes takes the line away, and none is offered, since the running game would not get it.
JAGE_TEST(water, a_sky_the_running_game_makes_ends_the_line_about_a_missing_one) {
    Open o("no-sky-play");
    const ed::CommandResult weather = o.run("weather.set", "{}");
    JAGE_CHECK(weather.ok && o.run("selection.set", R"({"ids": [")" + o.str(weather, "id") + R"("]})").ok);
    JAGE_CHECK(o.run("play.start", "{}").ok && o.s.world() != nullptr);
    if (o.s.world() == nullptr) return;
    const ed::CommandResult told = o.run("weather.set", R"({"mist": 0.5})");
    JAGE_CHECK(told.ok && o.str(told, "warning") == "Clouds and mist need a Sky, and this scene has none. The Weather draws its rain and a haze in the scene's own light");
    const std::unique_ptr<ed::Panel> panel = ed::make_panel("inspector");
    jage::ui::Document doc;
    panel->build(o.s, doc.root());
    panel->dirty = false;
    panel->tick(o.s, doc.root(), 0.016f);
    JAGE_CHECK(doc.root().find("weather-no-sky") != nullptr && !panel->dirty);
    const jage::ui::Element* button = doc.root().find("weather-set-sky");
    JAGE_CHECK(button != nullptr && !button->enabled());
    JAGE_CHECK(o.s.world()->create<jage::weather::Sky>().valid());
    panel->tick(o.s, doc.root(), 0.016f);
    JAGE_CHECK(panel->dirty);
    doc.root().clear_children();
    panel->build(o.s, doc.root());
    JAGE_CHECK(doc.root().find("component-Weather") != nullptr && doc.root().find("weather-no-sky") == nullptr);
    JAGE_CHECK(o.run("play.stop", "{}").ok);
}

// A chunk of an open streamed world stands under the Sky of the world's document.
JAGE_TEST(water, a_weather_in_a_chunk_has_the_sky_of_its_world) {
    const terrain_test::World world("editor-chunk-sky", 33);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(world.folder, error) && s.open_scene("world", error) != nullptr);
    (void)s.begin_world_editing("world");
    JAGE_CHECK(s.load_scene("world/000_000", false, error) != nullptr);
    const auto warned = [&] {
        s.set_active("world/000_000");
        const ed::CommandResult r = s.run("weather.set", parse("{}"));
        JAGE_CHECK(r.ok);
        return r.value.find("warning") != nullptr;
    };
    JAGE_CHECK(warned());
    s.set_active("world");
    JAGE_CHECK(s.run("sky.set", parse("{}")).ok && !warned());
    s.end_world_editing();
}

// Bug: weather.set with fog_layer_density on a preset world changed nothing; as a zone's values do, it makes the weather Custom unless the preset is named.
JAGE_TEST(water, a_fog_layer_on_a_preset_weather_makes_it_custom_unless_the_preset_is_named) {
    Open o("layer-custom");
    const auto preset = [&] { return o.run("water.info", "{}").value.find("weather")->find("preset")->as_string(); };
    JAGE_CHECK(o.run("weather.set", R"({"preset": "Overcast"})").ok && preset() == "Overcast");
    const ed::CommandResult layer = o.run("weather.set", R"({"fog_layer_density": 0.0039})");
    JAGE_CHECK(layer.ok && std::fabs(o.num(layer, "fog_layer_density") - 0.0039) < 1e-9 && preset() == "Custom");
    JAGE_CHECK(std::fabs(o.num(o.run("weather.sample", R"({"position": [0, 1, 0]})"), "fog_layer_density") - 0.0039) < 1e-9);
    const ed::CommandResult named = o.run("weather.set", R"({"preset": "Storm", "fog_layer_density": 0.0039})");
    JAGE_CHECK(named.ok && o.num(named, "fog_layer_density") == 0 && preset() == "Storm");
    JAGE_CHECK(o.run("weather.set", R"({"fog_layer_height": 90})").ok && preset() == "Storm");  // height and albedo are every preset's
}

// Bug (manual 37, "The sea in weather zones"): over an ocean following the weather a world holds 16 sea states; weather.zone.add and
// weather.zone.set refuse the zone that would make a 17th, at any stair of a transition, and say why.
JAGE_TEST(water, a_zone_past_the_sixteen_seas_is_refused_with_the_reason) {
    Open o("seas");
    JAGE_CHECK(o.run("ocean.add", R"({"preset": "Swell"})").ok);
    JAGE_CHECK(o.run("weather.set", R"({"preset": "Custom", "wind_speed": 6})").ok);
    const auto add = [&](double wind, const std::string& extra) {
        return o.run("weather.zone.add", R"({"position": [)" + std::to_string(wind * 1000) + R"(, 0, 0], "wind_speed": )" + std::to_string(wind) + extra + "}");
    };
    // the world's sea and 15 zones of 7 to 21 m/s: 16 seas
    for (int k = 7; k <= 21; ++k) JAGE_CHECK(add(k, "").ok);
    const std::uint64_t edits = o.s.edit_count();
    const ed::CommandResult refused = add(22, "");
    std::printf("    a 17th sea: %s\n", refused.error.c_str());
    JAGE_CHECK(!refused.ok && refused.error.find("17 distinct sea states") != std::string::npos && refused.error.find("16") != std::string::npos && o.s.edit_count() == edits);
    // a zone in a wind already held adds none; turning towards a new one through a transition makes new ones on its stairs
    const ed::CommandResult shared = add(7, "");
    JAGE_CHECK(shared.ok);
    JAGE_CHECK(!add(8, R"(, "preset": "Custom", "target": "Storm", "transition_seconds": 30)").ok);
    // weather.zone.set refuses the same, and the zone keeps its values
    const std::string id = o.str(shared, "id");
    const ed::CommandResult set = o.run("weather.zone.set", R"({"id": ")" + id + R"(", "wind_speed": 23})");
    JAGE_CHECK(!set.ok && set.error.find("17 distinct sea states") != std::string::npos);
    JAGE_CHECK(o.run("weather.zone.set", R"({"id": ")" + id + R"(", "wind_speed": 21})").ok);
    // with a Manual ocean the zones make no sea and no limit holds
    JAGE_CHECK(o.run("ocean.add", R"({"weather": "Manual"})").ok && add(22, "").ok);
}

// Acceptance: a river's points drawn over an edge make a waterfall there by themselves; its settings are one undoable edit, and the query
// names what the fall is.
JAGE_TEST(water, a_river_over_an_edge_is_a_waterfall_with_undoable_settings) {
    Open o("fall");
    const ed::CommandResult spline = o.run("spline.add", R"({"points": [[0, 20, -48], [0, 20, -24], [0, 20, 0], [0, -2, 1]]})");
    const std::string id = o.str(spline, "id");
    JAGE_CHECK(spline.ok && !o.run("water.fall.set", R"({"foam": 0})").ok);  // no river yet
    JAGE_CHECK(o.run("water.add", R"({"id": ")" + id + R"(", "kind": "River", "flow_speed": 2, "width": 6})").ok);
    const auto falls = [&](const std::string& args) { const ed::CommandResult r = o.run("water.fall.info", args); return r.ok ? *r.value.find("falls") : j::Value(); };
    j::Value found = falls("{}");
    JAGE_CHECK(found.type() == j::Type::Array && found.as_array().size() == 1);
    if (found.type() != j::Type::Array || found.as_array().empty()) return;
    const auto of = [&](const char* key) { return found.as_array()[0].find(key); };
    std::printf("    a fall of %.2f m in %.2f s, %.2f m/s at the foot\n", of("height")->as_double(), of("seconds")->as_double(), of("impact")->as_double());
    JAGE_CHECK(of("river")->as_string() == id && of("pool")->as_string() == "none" && of("height")->as_double() > 21 && std::fabs(of("width")->as_double() - 6) < 0.01 && std::fabs(of("launch")->as_double() - 2) < 0.05);
    // a lake at its foot is its pool
    JAGE_CHECK(o.run("water.add", R"({"position": [0, -4, 14], "size": [60, 8, 60]})").ok);
    found = falls(R"({"id": ")" + id + R"("})");
    JAGE_CHECK(found.as_array().size() == 1 && of("pool")->as_string() == "lake" && std::fabs(of("height")->as_double() - 20) < 0.1);
    const std::uint64_t edits = o.s.edit_count();
    const ed::CommandResult set = o.run("water.fall.set", R"({"id": ")" + id + R"(", "mist": 0, "foam": 2, "sound": true})");
    JAGE_CHECK(set.ok && o.s.edit_count() == edits + 1 && o.num(set, "mist") == 0 && o.num(set, "foam") == 2 && o.num(set, "spray") == 1 && set.value.find("sound")->as_bool() && set.value.find("falls")->as_bool());
    found = falls("{}");
    JAGE_CHECK(of("mist")->as_double() == 0 && of("foam")->as_double() > 0);
    JAGE_CHECK(o.run("water.fall.set", R"({"id": ")" + id + R"(", "falls": false})").ok && falls("{}").as_array().empty());
    JAGE_CHECK(o.run("edit.undo", "{}").ok && falls("{}").as_array().size() == 1 && o.run("edit.undo", "{}").ok);
    found = falls("{}");
    JAGE_CHECK(found.as_array().size() == 1 && of("mist")->as_double() > 0);
    JAGE_CHECK(!o.run("water.fall.set", R"({"id": ")" + id + R"(", "falls": 1})").ok);
}

// Acceptance (D26 section 6): every water, weather and sky command is an MCP tool and a `jage edit` command with the same answer.
JAGE_TEST(water, the_mesh_command_closes_the_rim_and_a_changed_outline_needs_a_new_preview) {
    Open o("hull");
    float at[] = {-3,-1,-1, 3,-1,-1, -3,1,-1, 3,1,-1, -3,-1,1, 3,-1,1, -3,1,1, 3,1,1};
    const std::uint16_t faces[] = {0,4,6, 0,6,2, 1,3,7, 1,7,5, 0,1,5, 0,5,4, 0,2,3, 0,3,1, 4,5,7, 4,7,6};
    const auto save = [&] {
        std::vector<std::uint8_t> bytes(sizeof at + sizeof faces);
        std::memcpy(bytes.data(), at, sizeof at);
        std::memcpy(bytes.data() + sizeof at, faces, sizeof faces);
        return p::write_file(p::join(o.root, "assets/boat.bin"), bytes) && o.run("asset.scan", "{}").ok;
    };
    JAGE_CHECK(p::write_text(p::join(o.root, "assets/boat.gltf"), R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],"meshes":[{"primitives":[{"attributes":{"POSITION":0},"indices":1}]}],
"accessors":[{"bufferView":0,"componentType":5126,"count":8,"type":"VEC3","min":[-3,-1,-1],"max":[3,1,1]},{"bufferView":1,"componentType":5123,"count":30,"type":"SCALAR"}],
"bufferViews":[{"buffer":0,"byteLength":96},{"buffer":0,"byteOffset":96,"byteLength":60}],"buffers":[{"uri":"boat.bin","byteLength":156}]})") && save());
    JAGE_CHECK(o.run("water.add", R"({"position":[0,-1,0],"size":[20,2,20]})").ok);
    const auto mesh = o.run("water.excluder.add", R"({"position":[0,0,0],"mesh":"boat.gltf"})");
    if (!mesh.ok) std::printf("    %s\n", mesh.error.c_str());
    JAGE_CHECK(mesh.ok && o.str(mesh, "waters") == "All");
    if (!mesh.ok) return;
    const auto wet = [&] {
        auto result = o.run("water.sample", R"({"position":[0,0,0]})");
        return result.ok && result.value.find("water") && result.value.find("water")->as_bool();
    };
    const std::string start = R"({"id":")" + o.str(mesh, "id") + R"(",)";
    JAGE_CHECK(!wet() && o.run("water.excluder.add", start + R"("waters":"Sea"})").ok && wet());
    JAGE_CHECK(!o.run("water.excluder.add", start + R"("waters":"Lake"})").ok);
    const auto preview = [&] { return o.run("water.excluder.add", start + R"("hull":"Preview"})"); };
    const auto first = preview();
    const auto apply = [&](const ed::CommandResult& choice) { return o.run("water.excluder.add", start + R"("hull":")" + o.str(choice, "preview") + R"("})"); };
    JAGE_CHECK(first.ok && o.str(first, "top").starts_with("<svg") && o.s.active()->hull_preview && wet());
    JAGE_CHECK(o.run("water.excluder.add", R"({"hull":"Cancel"})").ok && !o.s.active()->hull_preview);
    at[0] = -2.5f;
    JAGE_CHECK(save());
    o.s.poll_assets();
    JAGE_CHECK(!apply(first).ok);
    const auto second = preview();
    const auto accepted = apply(second);
    JAGE_CHECK(second.ok && accepted.ok && accepted.value.find("outline")->as_bool() && o.str(accepted, "waters") == "Sea" && !o.s.active()->hull_preview);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && wet());
}

JAGE_TEST(water, every_command_is_an_mcp_tool_and_a_cli_command) {
    Open o("mcp");
    ed::McpServer server(o.s);
    const std::string tools = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    for (const char* n : {"ocean.add", "water.add", "water.excluder.add", "buoyant.add", "water.sample", "water.info", "water.fall.set", "water.fall.info", "water.fall.point", "weather.set", "weather.zone.add", "weather.zone.set", "weather.sample", "snow.set", "wetness.set", "sky.set"}) JAGE_CHECK(tools.find(std::string("\"name\":\"") + n + "\"") != std::string::npos);
    const std::string reply = server.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"ocean.add","arguments":{"preset":"Storm"}}})");
    JAGE_CHECK(reply.find("\"isError\":false") != std::string::npos);
    JAGE_CHECK(o.run("scene.save", "{}").ok);
    p::ProcessResult res;
    const std::string_view args[] = {"edit", "water.info", "--project", o.root, "--scene", "main"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    const j::Value v = parse(res.stdout_text);
    JAGE_CHECK(v.find("ocean") != nullptr && v.find("ocean")->find("preset")->as_string() == "Storm");
}

JAGE_TEST(water, a_region_prefab_keeps_its_polygon_and_look_when_instantiated) {
    Open o("region-asset");
    const auto added = o.run("region.add", R"({"name":"Cove","position":[20,0,0],"points":[[-8,-8],[8,-8],[8,8],[0,0],[-8,8]],"blend":2,"priority":3,"time_of_day":23,"turbidity":3,"fog_density":0.002,"sun_light_scale":0.4,"ambient_scale":0.7,"exposure":-1,"profile":"00000000000000ab"})");
    JAGE_CHECK(added.ok);
    if (!added.ok) return;
    const auto saved = o.run("prefab.create", R"({"name":"Cove"})");
    JAGE_CHECK(saved.ok && o.str(saved, "path") == "prefabs/Cove");
    const auto inside = o.run("region.sample", R"({"position":[20,1,-4]})");
    JAGE_CHECK(inside.ok && o.num(inside, "time_of_day") == 23 && o.num(inside, "turbidity") == 3);
    JAGE_CHECK(std::fabs(o.num(inside, "fog_density") - 0.002) < 1e-7 && std::fabs(o.num(inside, "sun_light_scale") - 0.4) < 1e-6);
    JAGE_CHECK(std::fabs(o.num(inside, "ambient_scale") - 0.7) < 1e-6 && o.num(inside, "exposure") == -1);
    const auto* layers = inside.value.find("regions");
    JAGE_CHECK(layers && layers->as_array().size() == 1 && layers->as_array()[0].find("profile")->as_string() == "00000000000000ab");
    JAGE_CHECK(o.num(o.run("region.sample", R"({"position":[20,1,6]})"), "coverage") == 0);
}

JAGE_TEST(water, priority_composes_touching_bands_without_world_leak_or_entry_history) {
    Open o("region-meet");
    JAGE_CHECK(o.run("weather.set", R"({"preset":"Custom","fog_density":0.001})").ok);
    const auto a = o.run("region.add", R"({"points":[[-20,-10],[0,-10],[0,10],[-20,10]],"blend":4,"priority":4,"time_of_day":23,"fog_density":0.004,"exposure":-1})");
    const auto b = o.run("region.add", R"({"points":[[0,-10],[20,-10],[20,10],[0,10]],"blend":4,"priority":1,"time_of_day":2,"fog_density":0.01,"exposure":2})");
    JAGE_CHECK(a.ok && b.ok);
    if (!a.ok || !b.ok) return;
    const auto edge = o.run("region.sample", R"({"position":[0,0,0]})");
    JAGE_CHECK(edge.ok && o.num(edge, "coverage") == 1 && std::fabs(o.num(edge, "exposure")) < 1e-6);
    JAGE_CHECK(std::fabs(o.num(edge, "fog_density") - 0.006) < 1e-7);
    JAGE_CHECK(o.num(edge, "time_of_day") < 1 || o.num(edge, "time_of_day") > 23);
    JAGE_CHECK(o.num(o.run("region.sample", R"({"position":[10,0,0]})"), "exposure") == 2);
    JAGE_CHECK(o.num(o.run("weather.sample", R"({"position":[0,0,0]})"), "fog_density") == o.num(edge, "fog_density"));
    JAGE_CHECK(o.run("region.set", R"({"min_y":1,"max_y":9})").ok);
    JAGE_CHECK(o.num(o.run("region.sample", R"({"position":[10,1,0]})"), "coverage") == 0.5);
    JAGE_CHECK(o.num(o.run("region.sample", R"({"position":[10,12,0]})"), "coverage") == 0);
}

JAGE_TEST(water, the_scene_polygon_edits_undo_and_match_cli_and_mcp) {
    Open o("region-edit");
    ed::McpServer server(o.s);
    const std::string tools = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    for (const char* n : {"region.add", "region.set", "region.sample"}) JAGE_CHECK(tools.find(std::string("\"name\":\"") + n + "\"") != std::string::npos);
    const auto added = o.run("region.add", R"({"points":[[0,0],[20,0],[20,20],[0,20]],"blend":2})");
    JAGE_CHECK(added.ok);
    if (!added.ok) return;
    JAGE_CHECK(o.run("tool.spline", "{}").ok && o.s.tool == "spline");
    JAGE_CHECK(o.run("spline.point.move", R"({"index":0,"position":[12,0,12]})").ok);
    const auto at = [&] { return o.run("region.sample", R"({"position":[3,1,3]})"); };
    JAGE_CHECK(o.num(at(), "coverage") == 0);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.num(at(), "coverage") == 1);
    const auto edits = o.s.edit_count();
    for (const char* bad : {R"({"points":[]})", R"({"points":[[0,0],[1,1],[2,2]]})", R"({"points":[[0,0],[1,1],[2,"x"]]})",
                            R"({"blend":-1})", R"({"exposure":"dim"})", R"({"profile":"garbage"})", R"({"min_y":5,"max_y":2})"})
        JAGE_CHECK(!o.run("region.set", bad).ok && o.s.edit_count() == edits);
    const auto reply = server.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"region.set","arguments":{"exposure":1.5}}})");
    JAGE_CHECK(reply.find("\"isError\":false") != std::string::npos && o.num(at(), "exposure") == 1.5);
    JAGE_CHECK(o.run("scene.save", "{}").ok);
    p::ProcessResult res;
    const std::string_view args[] = {"edit", "region.sample", "--project", o.root, "--scene", "main", "position=[3,1,3]"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    const auto result = parse(res.stdout_text);
    JAGE_CHECK(result.find("exposure") && result.find("exposure")->as_double() == 1.5);
}

JAGE_TEST(water, one_bank_action_shares_its_rule_and_keeps_only_hand_changes) {
    const jage::jobs::ScopedStart own_jobs;
    Open o("bank");
    ed::McpServer mcp(o.s);
    JAGE_CHECK(mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})").find("water.bank") != std::string::npos);
    JAGE_CHECK(o.run("water.add",R"({"entity":"aaaeaa","position":[32,0,32],"size":[35,2,36]})").ok);
    int actions = 0;
    for (const ed::InspectorAction& b : ed::inspector_action_registry.all()) {
        if (b.command != "water.bank") continue;
        j::Value params;
        if (b.params(o.s,"aaaeaa",{},params)) {
            ++actions;
            JAGE_CHECK(params.find("rule") != nullptr);
        }
    }
    JAGE_CHECK(actions == 4);
    const auto apply = [&](const std::string& args) { return o.run("water.bank",R"({"id":"aaaeaa",)" + args + "}"); };
    JAGE_CHECK(!apply(R"("rule":"../escape")").ok);
    const auto first = apply(R"("rule":"lake-shore","seed":44,"at":[14,28])");
    JAGE_CHECK(first.ok && o.num(first,"pieces") > 10 && o.num(first,"chunks") == 1 && o.num(first,"pieces_per_10m") > 0);
    if (!first.ok) { std::printf("    %s\n",first.error.c_str()); return; }
    const auto piece = o.str(first,"piece");
    JAGE_CHECK(piece.size() == 16 && p::exists(p::join(o.root,"assets/water/banks/lake-shore.bank.json")));
    const auto reply = mcp.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"water.bank","arguments":{"id":"aaaeaa","at":[14,28]}}})");
    JAGE_CHECK(reply.find(piece) != std::string::npos);
    JAGE_CHECK(o.run("scene.save","{}").ok);
    p::ProcessResult result;
    const std::string_view args[] = {"edit","water.bank","--project",o.root,"--scene","main","id=aaaeaa","at=[14,28]"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY,args,result));
    const auto output = parse(result.stdout_text);
    JAGE_CHECK(output.find("piece") && output.find("piece")->as_string() == piece);
    const auto start = R"("piece":")" + piece + '"';
    JAGE_CHECK(apply(start + R"(,"move":[12,1,7])").ok);
    const auto moved = apply(start);
    JAGE_CHECK(moved.ok && moved.value.find("position") && moved.value.find("position")->as_array()[0].as_double() == 12);
    JAGE_CHECK(apply(start + R"(,"delete":true)").ok && !apply(start).ok);
    JAGE_CHECK(o.run("edit.undo","{}").ok && apply(start).ok);
    auto added = apply(R"("add":[33,1,48],"band":0)");
    JAGE_CHECK(added.ok && o.str(added,"piece") != piece);
    JAGE_CHECK(apply(R"("rule":"meadow-river")").ok && apply(start).ok);
    JAGE_CHECK(apply(R"("rule":"")").ok);
    const auto* water = o.s.active()->doc->find(jage::scene::LocalId::parse("aaaeaa"));
    JAGE_CHECK(water && water->components.at("Water").find("bank_rule")->as_string().empty());
}
