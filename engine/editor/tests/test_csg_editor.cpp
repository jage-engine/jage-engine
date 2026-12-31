// Greybox brushes in the editor (manual 34, "Greybox brushes"): one test per editor acceptance line.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <new>
#include <string>
#include <vector>

#include "jage/assets/model.hpp"
#include "jage/csg/brush.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/csg.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

jage::test::TempDir project(const char* tag) {
    jage::test::TempDir root_dir(tag, false);
    std::string error;
    if (!jage::scene::Project::create(root_dir.path(), "demo", error)) std::printf("    %s\n", error.c_str());
    return root_dir;
}
j::Value parse(const std::string& text) { j::Value v; j::ParseError e; (void)j::parse(text, v, e); return v; }
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
std::string field(const j::Value& v, const char* key) { const j::Value* f = v.find(key); return f == nullptr ? std::string() : f->type() == j::Type::String ? f->as_string() : j::write(*f); }
// a field equal to the JSON text, numbers within 1e-9
bool same(const j::Value& a, const j::Value& b) {
    if (a.is_number() && b.is_number()) return std::fabs(a.as_double() - b.as_double()) <= 1e-9;
    if (a.type() != b.type()) return false;
    if (a.type() != j::Type::Array) return j::write(a) == j::write(b);
    if (a.as_array().size() != b.as_array().size()) return false;
    for (std::size_t i = 0; i < a.as_array().size(); ++i) if (!same(a.as_array()[i], b.as_array()[i])) return false;
    return true;
}
bool is(const j::Value& v, const char* key, const std::string& json) { const j::Value* f = v.find(key); return f != nullptr && same(*f, parse(json)); }

struct Open {
    jage::test::TempDir root_dir;
    std::string root;
    ed::Session s;
    explicit Open(const char* tag) : root_dir(project(tag)), root(root_dir.path()) {
        jage::renderer::link_renderer_components();  // MeshRenderer, the bake's component
        s.autosave_enabled = false;
        std::string error;
        (void)s.open_project(root, error);
        (void)s.run("scene.open", obj({{"name", j::Value("main")}}));
    }
    ed::CommandResult run(const char* name, const std::string& json) { return s.run(name, parse(json)); }
};

// the greybox the tests share: a box, a cylinder hole, a wedge
void build(Open& o) {
    JAGE_CHECK(o.run("csg.combine.create", R"({"name": "Room"})").ok);
    JAGE_CHECK(o.run("csg.brush.create", R"({"parent": "aaaaab", "shape": "Box", "size": [4, 2, 4]})").ok);
    JAGE_CHECK(o.run("csg.brush.create", R"({"parent": "aaaaab", "shape": "Cylinder", "operation": "Subtract", "size": [1, 3, 1]})").ok);
    JAGE_CHECK(o.run("csg.brush.create", R"({"parent": "aaaaab", "shape": "Wedge", "size": [2, 1, 2], "position": [4, -1, 0]})").ok);
}

std::uint64_t preview_hash(ed::Session& s) {
    (void)ed::csg_preview_update(s, true);
    const ed::CsgPreview& p = ed::csg_preview(s);
    return p.combines.empty() ? 0 : p.combines[0].mesh.hash();
}

}  // namespace

// A property change rebuilds and the viewport shows the new geometry; undo restores the previous result hash.
JAGE_TEST(csg, a_property_change_rebuilds_and_undo_restores_the_hash) {
    Open o("rebuild");
    build(o);
    const ed::CommandResult info = o.run("csg.info", R"({"id": "aaaaab"})");
    JAGE_CHECK(info.ok && field(info.value, "kind") == "combine");
    const std::string before = field(info.value, "hash");
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(preview_hash(o.s)));
    JAGE_CHECK(before == hex);  // what the viewport draws is the result
    JAGE_CHECK(!ed::csg_preview(o.s).brushes.empty() && !ed::csg_preview(o.s).brushes[1].edges.empty());  // the subtract brush's wireframe
    JAGE_CHECK(o.run("property.set", R"({"id": "aaaaac", "type": "CsgBrush", "field": "size", "value": [4, 3, 4]})").ok);
    const std::string after = field(o.run("csg.info", R"({"id": "aaaaab"})").value, "hash");
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(preview_hash(o.s)));
    JAGE_CHECK(after != before && after == hex);
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(preview_hash(o.s)));
    JAGE_CHECK(field(o.run("csg.info", R"({"id": "aaaaab"})").value, "hash") == before && before == hex);
    // the operation and the order are edits too: each one undo step
    JAGE_CHECK(o.run("csg.brush.operation", R"({"id": "aaaaad", "operation": "Intersect"})").ok);
    JAGE_CHECK(field(o.run("csg.info", R"({"id": "aaaaab"})").value, "hash") != before);
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    // bug (review): an unknown operation was written and evaluated as Add; it is refused by name
    const ed::CommandResult bogus = o.run("csg.brush.operation", R"({"id": "aaaaad", "operation": "Foo"})");
    JAGE_CHECK(!bogus.ok && bogus.error.find("Add, Subtract or Intersect") != std::string::npos);
    const ed::CommandResult moved = o.run("csg.brush.order", R"({"id": "aaaaad", "delta": -1})");
    JAGE_CHECK(moved.ok && is(moved.value, "order", R"(["aaaaad", "aaaaac", "aaaaae"])"));
    JAGE_CHECK(field(o.run("csg.info", R"({"id": "aaaaab"})").value, "hash") != before);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && field(o.run("csg.info", R"({"id": "aaaaab"})").value, "hash") == before);
    // the inspector draws a face entry as a block: "Element i" with its remove button, then a row per field, each committing its own path
    const jage::schema::Type* t = jage::schema::find_type("CsgBrush");
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    jage::ui::Document doc;
    std::vector<std::string> commits;
    ed::build_component_widgets(doc.root(), *t, "CsgBrush", parse(R"({"shape": "Box", "faces": [{"material": 1}, {}]})"), nullptr, [&](const ed::FieldRef& f, const j::Value& v, bool) { commits.push_back(f.path + "=" + j::write(v)); });
    doc.set_size(600, 2000);
    JAGE_CHECK(doc.update());
    int blocks = 0;
    doc.root().visit([&](const jage::ui::Element& e) { if (e.has_class("jage-buffer__item--struct")) { ++blocks; JAGE_CHECK(e.child(0)->has_class("jage-buffer__head") && e.child(0)->child(0)->text() == "Element " + std::to_string(blocks - 1)); } });
    JAGE_CHECK(blocks == 2);
    for (const char* f : {"material", "projection", "space", "scale", "offset"}) JAGE_CHECK(doc.root().find(std::string("field-CsgBrush-faces.1.") + f) != nullptr);
}

// Acceptance: a picture on a cube of the Create menu stands upright and fits a side of 1 m once, also after the scene was saved and opened again.
JAGE_TEST(csg, a_cube_of_the_create_menu_shows_a_picture_once_and_upright) {
    Open o("csg-create-cube");
    const ed::CommandResult made = o.run("object.create", R"({"kind": "cube"})");
    JAGE_CHECK(made.ok);
    const jage::scene::LocalId id = o.s.primary();
    const auto off = [&](const char* when) {
        const jage::scene::Document* const doc = o.s.active() != nullptr ? o.s.active()->doc.get() : nullptr;
        const jage::scene::Entity* const cube = doc != nullptr ? doc->find(id) : nullptr;
        JAGE_CHECK(cube != nullptr);
        if (cube == nullptr) return;
        jage::csg::CsgTree tree;
        jage::csg::Mesh m;
        std::string error;
        JAGE_CHECK(jage::csg::tree_from_document(*doc, cube->id, tree, error) && jage::csg::combine_mesh(tree, jage::csg::evaluate(tree), m, error));
        float low = 1e9f, left = 1e9f, right = -1e9f;
        for (const jage::csg::Vec3& at : m.positions) low = std::min(low, at.y);
        std::size_t wrong = 0;
        for (std::size_t i = 0; i < m.positions.size(); ++i) {
            left = std::min(left, m.uv0[i].x);
            right = std::max(right, m.uv0[i].x);
            if (std::fabs(m.normals[i].y) < 0.5f && std::fabs(m.uv0[i].y - (1 - (m.positions[i].y - low))) > 1e-5f) ++wrong;
        }
        std::printf("    %s: u %.3f to %.3f, %zu of %zu corners stand wrong\n", when, static_cast<double>(left), static_cast<double>(right), wrong, m.positions.size());
        JAGE_CHECK(!m.positions.empty() && wrong == 0 && std::fabs(left) < 1e-5f && std::fabs(right - 1) < 1e-5f);
    };
    off("made");
    JAGE_CHECK(o.run("scene.save", "{}").ok && o.run("scene.close", R"({"name": "main"})").ok && o.run("scene.open", R"({"name": "main"})").ok);
    off("saved and opened");
}

// Grid snap moves to the grid step; vertex snap moves a brush so its nearest vertex lands on the target vertex.
JAGE_TEST(csg, grid_snap_and_vertex_snap) {
    Open o("snap");
    JAGE_CHECK(o.run("csg.combine.create", R"({"name": "Room", "position": [10, 0, 0]})").ok);
    JAGE_CHECK(o.run("csg.brush.create", R"({"parent": "aaaaab", "size": [1.1, 1, 0.9], "position": [0.3, 0.1, -0.8]})").ok);
    const ed::CommandResult g = o.run("csg.snap", R"({"id": "aaaaac", "grid": 0.5, "size": true})");
    JAGE_CHECK(g.ok && is(g.value, "position", "[0.5, 0, -1]") && is(g.value, "size", "[1, 1, 1]"));
    JAGE_CHECK(ed::csg_preview(o.s).grid == 0.5);  // the viewport's drags snap to it from now on
    // the unit box at local (0.5, 0, -1) under the combine at x = 10: its corner (11, 0.5, -0.5) is nearest to the target
    const ed::CommandResult v = o.run("csg.snap", R"({"id": "aaaaac", "target": [11.2, 0.75, -0.4]})");
    JAGE_CHECK(v.ok && field(v.value, "mode") == "vertex" && is(v.value, "position", "[0.7, 0.25, -0.9]"));
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.run("edit.undo", "{}").ok);
    const std::vector<jage::csg::Vec3d> targets = ed::csg_snap_targets(o.s, jage::scene::LocalId::parse("aaaaab"), {});
    JAGE_CHECK(targets.size() == 8);  // the viewport's shift-drag snaps onto these
}

// Bug: the preview was kept by the session's address and never dropped, so a session built at a destroyed one's address took its grid and combines.
JAGE_TEST(csg, a_session_built_at_a_destroyed_sessions_address_starts_without_its_preview) {
    alignas(ed::Session) unsigned char storage[sizeof(ed::Session)];
    ed::Session* first = new (storage) ed::Session;
    ed::csg_preview(*first).grid = 0.5;
    JAGE_CHECK(ed::csg_preview(*first).grid == 0.5);
    first->~Session();
    ed::Session* second = new (storage) ed::Session;
    JAGE_CHECK(ed::csg_preview(*second).grid == ed::CsgPreview{}.grid && ed::csg_preview(*second).combines.empty());
    second->~Session();
}

// Bake writes a model asset that imports without issues and keeps its asset id on re-bake.
JAGE_TEST(csg, bake_imports_and_keeps_its_asset_id) {
    Open o("bake");
    build(o);
    JAGE_CHECK(o.run("property.set", R"({"id": "aaaaac", "type": "CsgBrush", "field": "faces", "value": [{}, {}, {"material": 1}]})").ok);
    const ed::CommandResult col = o.run("csg.collider", R"({"id": "aaaaab", "mode": "Convex"})");
    JAGE_CHECK(col.ok && col.value.find("hulls") != nullptr && col.value.find("hulls")->as_array().size() == 2);  // two parts, two hulls
    const ed::CommandResult b1 = o.run("csg.bake", R"({"id": "aaaaab"})");
    JAGE_CHECK(b1.ok);
    if (!b1.ok) { std::printf("    %s\n", b1.error.c_str()); return; }
    JAGE_CHECK(field(b1.value, "path") == "csg/Room.glb" && is(b1.value, "meshes", R"(["Room_0", "Room_1"])") && is(b1.value, "colliders", "2"));
    const std::string asset = field(b1.value, "asset");
    // the file loads with its meshes and UCX_ colliders
    std::vector<std::uint8_t> bytes;
    jage::assets::Model m;
    std::string error;
    JAGE_CHECK(p::read_file(p::join(o.root, "assets/csg/Room.glb"), bytes) && jage::assets::load_gltf(bytes, "", m, error));
    JAGE_CHECK(m.meshes.size() == 4 && m.meshes[2].name == "UCX_Room_0" && m.meshes[3].name == "UCX_Room_1");
    // the baked entity: a MeshRenderer per slot on the model's mesh sub-assets; the combine is hidden
    const jage::scene::Document& d = *o.s.active()->doc;
    const jage::scene::Entity* baked = d.find_name("Room Baked");
    JAGE_CHECK(baked != nullptr && baked->children.size() == 2);
    if (baked == nullptr || baked->children.size() != 2) return;
    const jage::scene::Entity* part = d.find(baked->children[1]);
    JAGE_CHECK(part != nullptr && field(part->components.at("MeshRenderer"), "mesh") == jage::assets::AssetId::sub(jage::assets::AssetId::parse(asset), "mesh:Room_1").str());
    JAGE_CHECK(is(d.find_name("Room")->components.at("Enabled"), "value", "false"));
    // the CLI twin of the scan reports no issue
    p::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", o.root};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res) && res.stdout_text.find("  issue ") == std::string::npos && res.stdout_text.find(" 0 with issues") != std::string::npos);
    if (res.stdout_text.find(" 0 with issues") == std::string::npos) std::printf("    %s\n", res.stdout_text.c_str());
    // a change and a re-bake: the same path, the same asset id, the same baked entity
    const jage::scene::LocalId baked_id = baked->id;
    JAGE_CHECK(o.run("property.set", R"({"id": "aaaaac", "type": "CsgBrush", "field": "size", "value": [5, 2, 4]})").ok);
    const ed::CommandResult b2 = o.run("csg.bake", R"({"id": "aaaaab"})");
    if (!b2.ok) std::printf("    %s\n", b2.error.c_str());
    else if (field(b2.value, "asset") != asset || field(b2.value, "entity") != baked_id.str()) std::printf("    %s\n", j::write(b2.value).c_str());
    JAGE_CHECK(b2.ok && field(b2.value, "asset") == asset && field(b2.value, "hash") != field(b1.value, "hash") && field(b2.value, "entity") == baked_id.str());
    JAGE_CHECK(o.s.assets()->manifest().entries().size() == 1);
}

// Every csg.* command runs from `jage edit` and through MCP with the same result.
JAGE_TEST(csg, every_command_runs_from_jage_edit_and_through_mcp_alike) {
    Open o("mcp");
    const jage::test::TempDir cli_root_dir = project("cli");
    const std::string& cli_root = cli_root_dir.path();
    ed::McpServer server(o.s);
    const std::string tools = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    const char* const names[] = {"csg.combine.create", "csg.brush.create", "csg.brush.operation", "csg.brush.order", "csg.snap", "csg.rebuild", "csg.info", "csg.collider", "csg.bake", "csg.export"};
    for (const char* n : names) JAGE_CHECK(tools.find(std::string("\"name\":\"") + n + "\"") != std::string::npos);
    // one call per command, the same parameters on both sides; outputs that name the project's own files are compared without them
    const std::string export_rel = "exports/room.fbx";
    const std::vector<std::pair<const char*, std::string>> calls = {
        {"csg.combine.create", R"({"name": "Room", "id": "aaaaab", "stable": "00000000000000a1"})"},
        {"csg.brush.create", R"({"parent": "aaaaab", "shape": "Box", "size": [4, 2, 4], "id": "aaaaac", "stable": "00000000000000a2"})"},
        {"csg.brush.create", R"({"parent": "aaaaab", "shape": "Cylinder", "operation": "Add", "size": [1, 3, 1], "id": "aaaaad", "stable": "00000000000000a3"})"},
        {"csg.brush.create", R"({"parent": "aaaaab", "shape": "Stairs", "size": [1, 1, 2], "steps": 4, "position": [3, -1, 0], "id": "aaaaae", "stable": "00000000000000a4"})"},
        {"csg.brush.operation", R"({"id": "aaaaad", "operation": "Subtract"})"},
        {"csg.brush.order", R"({"id": "aaaaae", "index": 1})"},
        {"csg.snap", R"({"id": "aaaaae", "grid": 0.25, "target": [3.5, 0, 1]})"},
        {"csg.rebuild", R"({})"},
        {"csg.info", R"({"id": "aaaaab"})"},
        {"csg.collider", R"({"id": "aaaaab", "mode": "Exact"})"},
        {"csg.bake", R"({"id": "aaaaab", "hide": false, "baked": "aaaaaf", "baked_stable": "00000000000000a5"})"},
        {"csg.export", R"({"id": "aaaaab", "path": ")" + export_rel + R"("})"},
    };
    int id = 10;
    for (const auto& [name, json] : calls) {
        // the CLI: one process per command against the saved project, key=value pairs with JSON values
        std::vector<std::string> args = {"edit", name, "--project", cli_root, "--scene", "main"};
        const j::Value params = parse(json);
        for (const auto& [k, v] : params.as_object()) {
            std::string text = v.type() == j::Type::String ? v.as_string() : j::write(v);
            std::erase_if(text, [](char ch) { return ch == '\n' || ch == ' '; });  // one shell word per pair
            args.push_back(k + "=" + text);
        }
        std::vector<std::string_view> views(args.begin(), args.end());
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, views, res));
        j::Value cli = parse(res.stdout_text);
        // MCP
        const std::string reply = server.handle(R"({"jsonrpc":"2.0","id":)" + std::to_string(id++) + R"(,"method":"tools/call","params":{"name":")" + name + R"(","arguments":)" + json + "}}");
        const j::Value r = parse(reply);
        const j::Value* content = r.find("result") != nullptr ? r.find("result")->find("content") : nullptr;
        JAGE_CHECK(content != nullptr && reply.find("\"isError\":false") != std::string::npos);
        if (content == nullptr) { std::printf("    %s: %s\n", name, reply.c_str()); continue; }
        j::Value mcp = parse(content->as_array()[0].find("text")->as_string());
        for (j::Value* v : {&cli, &mcp}) { v->erase("asset"); v->erase("path"); v->erase("edits"); }
        JAGE_CHECK(j::write(cli) == j::write(mcp));
        if (j::write(cli) != j::write(mcp)) std::printf("    %s\n      cli %s\n      mcp %s\n", name, j::write(cli).c_str(), j::write(mcp).c_str());
    }
    JAGE_CHECK(p::exists(p::join(cli_root, export_rel)) && p::exists(p::join(o.root, export_rel)));
    std::vector<std::uint8_t> a, b;
    JAGE_CHECK(p::read_file(p::join(cli_root, "assets/csg/Room.glb"), a) && p::read_file(p::join(o.root, "assets/csg/Room.glb"), b) && a == b);
    (void)p::remove_directory(cli_root);
}

// csg.export below a folder linked out of the project writes nothing there; a link inside is followed.
JAGE_TEST(csg, an_export_through_a_folder_linked_out_of_the_project_is_refused) {
    Open o("export-link");
    const jage::test::TempDir outside("csg-export-outside", false);
    JAGE_CHECK(o.run("csg.combine.create", R"({"name": "Room", "id": "aaaaab"})").ok);
    JAGE_CHECK(o.run("csg.brush.create", R"({"parent": "aaaaab", "shape": "Box", "size": [4, 2, 4], "id": "aaaaac"})").ok);
    JAGE_CHECK(p::create_directories(outside.path()) && p::create_directories(p::join(o.root, "exports")) && p::create_directory_link(outside.path(), p::join(o.root, "out")) && p::create_directory_link(p::join(o.root, "exports"), p::join(o.root, "inner")));
    const ed::CommandResult leaving = o.run("csg.export", R"({"id": "aaaaab", "path": "out/room.glb"})");
    if (leaving.ok || leaving.error.find("outside") == std::string::npos) std::printf("    %s\n", leaving.ok ? "written" : leaving.error.c_str());
    JAGE_CHECK(!leaving.ok && leaving.error.find("outside") != std::string::npos && !p::exists(p::join(outside.path(), "room.glb")));
    JAGE_CHECK(o.run("csg.export", R"({"id": "aaaaab", "path": "inner/room.glb"})").ok && p::exists(p::join(o.root, "exports/room.glb")));
}

// csg.bake detects an externally edited baked model and csg.export refuses overwriting an existing project file unless approved, keeping replaced content.
JAGE_TEST(csg, bake_and_export_refuse_unexpected_files_and_keep_replaced_content) {
    Open o("guarded-csg");
    JAGE_CHECK(o.run("csg.combine.create", R"({"name": "Room", "id": "aaaaab"})").ok);
    JAGE_CHECK(o.run("csg.brush.create", R"({"parent": "aaaaab", "shape": "Box", "size": [4, 2, 4], "id": "aaaaac"})").ok);
    JAGE_CHECK(o.run("csg.bake", R"({"id": "aaaaab"})").ok);

    const std::string baked = p::join(o.root, "assets/csg/Room.glb");
    std::vector<std::uint8_t> bytes, now;
    JAGE_CHECK(p::read_file(baked, bytes));
    const std::string tag = "foreign-glb-marker";
    bytes.insert(bytes.end(), tag.begin(), tag.end());
    JAGE_CHECK(p::write_file(baked, bytes));

    // Unattended re-bake refuses over an externally modified .glb.
    JAGE_CHECK(!o.run("csg.bake", R"({"id": "aaaaab"})").ok && p::read_file(baked, now) && now == bytes);
    // Approving overwrite bakes and keeps the foreign .glb in cache/recovery/kept.
    bool asked_bake = false;
    o.s.ask_overwrite = [&](const std::string&) { asked_bake = true; return true; };
    JAGE_CHECK(o.run("csg.bake", R"({"id": "aaaaab"})").ok && asked_bake && p::read_file(baked, now) && now != bytes);
    o.s.ask_overwrite = {};
    bool kept_glb = false;
    for (const ed::KeptEntry& k : o.s.kept_versions()) {
        std::vector<std::uint8_t> kept_bytes;
        if (k.document == "files" && p::read_file(p::join(o.root, "cache/recovery/kept/" + k.id + "/files/assets/csg/Room.glb"), kept_bytes) && kept_bytes == bytes) kept_glb = true;
    }
    JAGE_CHECK(kept_glb);

    // csg.export refuses overwriting an existing file inside the project unattended, and keeps it on approval.
    JAGE_CHECK(o.run("csg.export", R"({"id": "aaaaab", "path": "exports/room.glb"})").ok);
    const std::string exported = p::join(o.root, "exports/room.glb");
    const std::string custom_export = "existing-export-content";
    JAGE_CHECK(p::write_text(exported, custom_export));
    std::string text;
    JAGE_CHECK(!o.run("csg.export", R"({"id": "aaaaab", "path": "exports/room.glb"})").ok && p::read_text(exported, text) && text == custom_export);
    bool asked_export = false;
    o.s.ask_overwrite = [&](const std::string&) { asked_export = true; return true; };
    JAGE_CHECK(o.run("csg.export", R"({"id": "aaaaab", "path": "exports/room.glb"})").ok && asked_export);
    bool kept_export = false;
    for (const ed::KeptEntry& k : o.s.kept_versions()) {
        std::string kept_text;
        if (k.document == "files" && p::read_text(p::join(o.root, "cache/recovery/kept/" + k.id + "/files/exports/room.glb"), kept_text) && kept_text == custom_export) kept_export = true;
    }
    JAGE_CHECK(kept_export);
}
