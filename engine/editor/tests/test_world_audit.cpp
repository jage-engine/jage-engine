#include <cmath>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/element.hpp"

namespace {
namespace j = jage::core::json;
namespace ed = jage::editor;
namespace sc = jage::scene;
namespace p = jage::platform;

j::Value parse(const std::string& text) {
    j::Value v;
    j::ParseError error;
    JAGE_CHECK(j::parse(text, v, error));
    return v;
}

struct Fixture {
    jage::test::TempDir dir;
    sc::Project project;
    sc::Document doc;
    std::string error;
    std::string name = "main";

    explicit Fixture(const char* tag, bool world = false) : dir(std::string("world-audit-") + tag, false) {
        JAGE_CHECK(sc::Project::create(dir.path(), "sample", error) && project.open(dir.path(), error));
        if (world) {
            name = "valley";
            JAGE_CHECK(project.add_document(name, "world") && project.save(error));
            doc.set_kind(sc::DocumentKind::World);
            sc::WorldGrid g;
            g.cell = 32;
            g.count_x = 2;
            doc.set_grid(g);
        }
        doc.set_name(name);
    }

    sc::Entity& at(const std::string& position, sc::LocalId parent = {}) {
        sc::Entity& e = doc.create("prop", parent);
        e.components["Transform"] = parse(R"({"position":)" + position + "}");
        return e;
    }
    void save(const std::string& rules = {}) {
        std::vector<sc::Issue> issues;
        JAGE_CHECK(project.save_document(name, doc, issues, error));
        if (!rules.empty()) {
            std::string path;
            JAGE_CHECK(project.scene_path(name, "world-audit.json", path, error) && p::write_text(path, rules));
        }
    }
    std::string cli(bool json = true, int code = 0) const {
        const std::string folder(dir.path());
        std::vector<std::string_view> args{"world", "audit", folder, name};
        if (json) args.push_back("--json");
        p::ProcessResult result;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, result, code));
        return result.stdout_text;
    }
    j::Value audit(const std::string& rules = {}) {
        save(rules);
        const std::string text = cli();
        return text.empty() ? j::Value{} : parse(text);
    }
    void model(const std::string& faces, float smoothness) {
        using namespace jage::assets;
        JAGE_CHECK(p::write_text(p::join(dir.path(), "assets/plate.obj"), "v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\n" + faces));
        JAGE_CHECK(p::write_text(p::join(dir.path(), "assets/plate.material.json"),
            R"({"format":"jage-material","version":2,"name":"Plate","shader":"Lit","schema":"UrpLitMaterial","properties":{"_Smoothness":)" + std::to_string(smoothness) + "}}"));
        Database db(project.resolved_root());
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        const auto m = db.find_path("plate.obj"), paint = db.find_path("plate.material.json");
        JAGE_CHECK(m != nullptr && paint != nullptr);
        if (!m || !paint) return;
        std::string mesh;
        for (const SubAsset& sub : m->subassets) if (sub.name.starts_with("mesh:")) { mesh = sub.id.str(); break; }
        JAGE_CHECK(!mesh.empty());
        auto& e = at("[5,1,7]");
        e.components["MeshRenderer"] = j::Value(j::Object{{"mesh", j::Value(mesh)}, {"material", j::Value(paint->id.str())}});
        e.components["Collider"] = parse("{}");
    }
};

std::vector<j::Value> rows(const j::Value& v, std::string_view check) {
    std::vector<j::Value> out;
    const auto* list = v.find("findings");
    JAGE_CHECK(list != nullptr && list->type() == j::Type::Array);
    if (list != nullptr) for (const auto& f : list->as_array()) {
        const auto* pos = f.find("position");
        JAGE_CHECK(pos != nullptr && pos->as_array().size() == 3 && f.find("document") && f.find("message"));
        if (f.find("check") && f.find("check")->as_string() == check) out.push_back(f);
    }
    return out;
}
}  // namespace

JAGE_TEST(world_audit, missing_and_ineffective_collision) {
    Fixture f("collision");
    for (const char* x : {"[0,0,0]", "[2,0,0]", "[4,0,0]"}) f.at(x).components["MeshRenderer"] = parse("{}");
    const auto ids = f.doc.all();
    f.doc.find(ids[1])->components["Collider"] = parse(R"({"trigger":true})");
    f.doc.find(ids[2])->components["Collider"] = parse("{}");
    f.at("[8,0,0]").components["Collider"] = parse(R"({"shape":"Mesh","mesh":"9988776655443322"})");
    JAGE_CHECK(rows(f.audit(), "collision").size() == 3);
}

JAGE_TEST(world_audit, empty_cell_and_wrong_chunk) {
    Fixture f("grid", true);
    f.save();
    sc::Document chunk;
    chunk.set_kind(sc::DocumentKind::Chunk);
    chunk.set_name("000_000");
    auto& e = chunk.create("box", {});
    e.components["Transform"] = parse(R"({"position":[32,4,9]})");
    e.components["MeshRenderer"] = parse("{}");
    std::vector<sc::Issue> issues;
    JAGE_CHECK(f.project.save_document("valley/000_000", chunk, issues, f.error));
    const auto report = f.audit();
    const auto gaps = rows(report, "empty");
    JAGE_CHECK(gaps.size() == 1 && gaps[0].find("position")->as_array()[0].as_double() == 16);
    JAGE_CHECK(rows(report, "misplaced").size() == 1);
}

JAGE_TEST(world_audit, duplicate_triangle_in_imported_geometry) {
    Fixture f("topology");
    f.model("f 1 2 3\nf 1 2 3\n", 0.4f);
    const auto report = f.audit();
    JAGE_CHECK(rows(report, "topology").size() == 1 && rows(report, "missing").empty() && rows(report, "specular").empty());
}

JAGE_TEST(world_audit, specular_peak_in_real_material) {
    Fixture f("gloss");
    f.model("f 1 2 3\nf 1 3 4\n", 1.0f);
    const auto report = f.audit();
    JAGE_CHECK(rows(report, "specular").size() == 1 && rows(report, "topology").empty() && rows(report, "missing").empty());
}

JAGE_TEST(world_audit, straight_line_hits_wall_even_when_a_detour_exists) {
    Fixture f("walk");
    f.doc.singletons()["NavSettings"] = parse("{}");
    f.at("[32,-0.5,32]").components["Collider"] = parse(R"({"size":[64,1,64]})");
    f.at("[32,1.5,32]").components["Collider"] = parse(R"({"size":[2,3,40]})");
    const auto hits = rows(f.audit(R"({"walk_lines":[[[8,0,32],[56,0,32]],[[8,0,6],[56,0,6]]]})"), "walk");
    JAGE_CHECK(hits.size() == 1);
    if (hits.size() == 1) {
        const auto x = hits[0].find("position")->as_array()[0].as_double();
        JAGE_CHECK(x > 29 && x < 32);
    }
}

JAGE_TEST(world_audit, water_plane_and_coverage) {
    Fixture f("water");
    f.at("[5,0,5]").components["Water"] = parse(R"({"size":[10,2,10]})");
    auto& tilted = f.at("[20,0,5]");
    tilted.components["Water"] = parse("{}");
    tilted.components["Transform"].set("rotation", parse("[0.70710678,0,0,0.70710678]"));
    const auto report = f.audit(R"({"water_points":[[5,1,5],[11,1,5]]})");
    const auto dry = rows(report, "water_coverage");
    JAGE_CHECK(rows(report, "water_plane").size() == 1);
    JAGE_CHECK(dry.size() == 1 && dry[0].find("position")->as_array()[0].as_double() == 11);
}

JAGE_TEST(world_audit, missing_asset_at_composed_position_in_both_formats) {
    Fixture f("asset");
    const auto parent = f.at("[10,0,1]").id;
    auto& e = f.at("[3,4,5]", parent);
    e.components["MeshRenderer"] = parse(R"({"mesh":"0123456789abcdef"})");
    e.components["Collider"] = parse("{}");
    const auto missing = rows(f.audit(), "missing");
    JAGE_CHECK(missing.size() == 1 && missing[0].find("position")->as_array()[0].as_double() == 13);
    const auto text = f.cli(false);
    JAGE_CHECK(text.find("missing") != std::string::npos && text.find("(13, 4, 6)") != std::string::npos);
}

JAGE_TEST(world_audit, mcp_and_panel_jump_to_each_finding) {
    Fixture f("jump");
    for (const char* pos : {"[2,3,4]", "[40,50,60]"}) {
        auto& e = f.at(pos);
        e.components["MeshRenderer"] = parse(R"({"mesh":"0123456789abcdef"})");
        e.components["Collider"] = parse("{}");
    }
    f.save();
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir.path(), f.error) && s.run("scene.open", parse(R"({"name":"main"})")).ok);
    ed::McpServer server(s);
    const auto reply = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"world.audit","arguments":{}}})");
    JAGE_CHECK(reply.find("\"isError\":false") != std::string::npos && reply.find("missing") != std::string::npos);
    JAGE_CHECK(ed::channel_class("world.audit") == ed::ChannelClass::Open && ed::channel_class("world.audit.jump") == ed::ChannelClass::Open);
    auto panel = ed::make_panel("world_audit");
    JAGE_CHECK(panel != nullptr);
    if (!panel) return;
    jage::ui::Element bar("VisualElement");
    panel->build(s, bar);
    auto* run = bar.find("world-audit-run");
    JAGE_CHECK(run && run->on_click);
    if (run && run->on_click) run->on_click(*run);
    jage::ui::Element root("VisualElement");
    panel->build(s, root);
    for (int i = 0; i < 2; ++i) {
        auto* row = root.find("world-audit-" + std::to_string(i));
        JAGE_CHECK(row && row->on_click);
        if (row && row->on_click) row->on_click(*row);
        float right[3], up[3], fw[3];
        ed::camera_axes(s.camera, right, up, fw);
        JAGE_CHECK(std::abs(s.camera.x + s.camera.focus * fw[0] - (i == 0 ? 2.0f : 40.0f)) < 0.001f);
    }
    const auto jumped = server.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"world.audit.jump","arguments":{"index":0}}})");
    JAGE_CHECK(jumped.find("\"isError\":false") != std::string::npos && jumped.find("position") != std::string::npos);
    JAGE_CHECK(!s.run("world.audit.jump", parse(R"({"index":2})")).ok);
}

JAGE_TEST(world_audit, bad_line_is_refused) {
    Fixture f("rules");
    f.save(R"({"walk_lines":[[[1,2],[4,5,6]]]})");
    (void)f.cli(true, 1);
}

JAGE_TEST(world_audit, lake_edges_above_below_and_beyond_the_ground_give_their_places) {
    Fixture f("edge", true);
    auto& lake = f.at("[0,0,0]");
    lake.components["Water"] = parse(R"({"size":[60,2,60]})");
    lake.components["LakeOutline"] = parse(R"({"points":[[1,2],[35,2],[35,10],[16,10],[16,24],[1,24]]})");
    f.save();
    sc::Document chunk;
    chunk.set_kind(sc::DocumentKind::Chunk);
    chunk.set_name("000_000");
    std::vector<sc::Issue> issues;
    JAGE_CHECK(f.project.save_document("valley/000_000", chunk, issues, f.error));
    sc::HeightsHead h;
    h.stable = sc::kFirstStableRef;
    h.samples = 5;
    h.spacing = 8;
    std::vector<float> heights(25);
    for (std::size_t i = 0; i < heights.size(); ++i) heights[i] = float(i % 5);
    std::string path;
    JAGE_CHECK(f.project.scene_path("valley/000_000", sc::kTerrainFile, path, f.error) && p::write_file(path, sc::heights_bytes(h, heights)));
    const auto report = f.audit(R"({"water_points":[[3,1,20],[20,1,20]]})");
    const auto gaps = rows(report, "water_coverage");
    JAGE_CHECK(gaps.size() == 1 && gaps.front().find("position")->as_array()[0].as_double() == 20);
    const auto edges = rows(report, "water_plane");
    JAGE_CHECK(edges.size() == 3);
    for (const auto& issue : edges) {
        const auto& text = issue.find("message")->as_string();
        const double x = issue.find("position")->as_array()[0].as_double();
        JAGE_CHECK((text.find("hangs") != std::string::npos && x < 8) || (text.find("buried") != std::string::npos && x > 8) ||
                   (text.find("no terrain") != std::string::npos && x > 32));
    }
}

JAGE_TEST(world_audit, terrain_coverage_excludes_holes_and_uses_world_water) {
    Fixture f("terrain", true);
    f.at("[8,0,16]").components["Water"] = parse(R"({"size":[16,2,32]})");
    f.save();
    sc::Document chunk;
    chunk.set_kind(sc::DocumentKind::Chunk);
    chunk.set_name("000_000");
    std::vector<sc::Issue> issues;
    JAGE_CHECK(f.project.save_document("valley/000_000", chunk, issues, f.error));
    sc::HeightsHead h;
    h.stable = sc::kFirstStableRef;
    h.samples = 5;
    h.spacing = 8;
    std::string path;
    std::vector<std::uint8_t> cut(16);
    cut[2] = 1;
    JAGE_CHECK(f.project.scene_path("valley/000_000", sc::kTerrainFile, path, f.error) && p::write_file(path, sc::heights_bytes(h, std::vector<float>(25))));
    JAGE_CHECK(f.project.scene_path("valley/000_000", sc::kHolesFile, path, f.error) && p::write_file(path, sc::holes_bytes(4, cut)));
    const auto report = f.audit(R"({"water_level":1})");
    const auto gaps = rows(report, "water_coverage");
    JAGE_CHECK(report.find("water_samples") && report.find("water_samples")->as_int() == 15);
    JAGE_CHECK(gaps.size() == 1 && gaps[0].find("message")->as_string().starts_with("7 ") && gaps[0].find("position")->as_array()[0].as_double() == 28);
}

JAGE_TEST(world_audit, missing_prefab_keeps_its_instance_position) {
    Fixture f("prefab");
    auto& e = f.at("[5,6,7]");
    e.prefab = std::make_unique<sc::PrefabInstance>();
    e.prefab->path = "prefabs/gone";
    const auto missing = rows(f.audit(), "missing");
    JAGE_CHECK(missing.size() == 1 && missing[0].find("position")->as_array()[0].as_double() == 5);
}
