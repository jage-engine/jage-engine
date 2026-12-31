// Vegetation cells in the editor (manual 48, "Editor"): the commands and their CLI and MCP twins.
#include <cstdio>
#include <string>
#include <vector>

#include "jage/assets/level_meshes.hpp"
#include "jage/assets/model.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"
#include "jage/vegetation/vegetation.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace vg = jage::vegetation;

namespace {
j::Value parse(const std::string& text) { j::Value v; j::ParseError e; (void)j::parse(text, v, e); return v; }

// a world of 2 x 2 chunks of 128 m with 65 terrain samples a side and a table of two covers
bool cells_world(const jage::test::TempDir& root, std::string& error) {
    jage::scene::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 128;
    spec.entities = jage::scene::Distribution{1, 1, 1, 1, 4};
    spec.colliders = jage::scene::Distribution{1, 1, 1, 1, 4};
    spec.terrain = 65;
    jage::scene::WorldReport report;
    if (!jage::scene::generate_synthetic_world(root.path(), spec, report, error)) return false;
    jage::scene::Project project;
    if (!project.open(root.path(), error)) return false;
    std::string dir;
    if (!project.scene_path("world", "", dir, error)) return false;
    vg::VegetationTable t;
    vg::VegetationClass k;
    k.material.id = 1;
    t.classes = {k};
    vg::VegetationPlant a;
    a.mesh.id = 2;
    t.plants = {a};
    vg::VegetationCover c;
    c.places = 2;
    c.plants[0] = 0;
    c.shares[0] = 1;
    t.covers = {c, c};
    if (!p::create_directories(p::join(dir, "vegetation")) || !p::write_text(p::join(dir, "vegetation/meadow.vegtable.json"), j::write(vg::table_to_json(t)))) { error = "cannot write the table"; return false; }
    jage::scene::Document w;
    std::vector<jage::scene::Issue> issues;
    if (!w.load(dir, issues)) { error = "the world does not load"; return false; }
    w.set_vegetation_table("vegetation/meadow.vegtable.json");
    if (w.save(issues)) return true;
    error = issues.empty() ? "the world does not save" : issues.back().message;
    return false;
}

std::vector<std::uint32_t> chunk_cells(const std::string& root, std::uint32_t x, std::uint32_t z) {
    jage::scene::Project project;
    vg::WorldCells w;
    std::vector<std::uint32_t> cells;
    bool present = false;
    std::string error;
    if (!project.open(root, error) || !vg::open_world(project, "world", w, error) || !vg::read_chunk(project, w, x, z, cells, present, error)) std::printf("    %s\n", error.c_str());
    return cells;
}
}  // namespace

// vegetation.set writes a chunk rect, undo holds the old cells; the same command through jage edit and through MCP (a world rect over a border)
JAGE_TEST(commands, vegetation_set_reaches_cells_by_command_cli_and_mcp) {
    const jage::test::TempDir root_dir("editor-vegetation", false);
    const std::string& root = root_dir.path();
    std::string error;
    { const bool held = cells_world(root_dir, error); if (!held) std::printf("    %s\n", error.c_str()); JAGE_CHECK(held); if (!held) return; }
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    const ed::CommandResult opened = s.run("scene.open", parse(R"({"name": "main"})"));
    if (!opened.ok) std::printf("    %s\n", opened.error.c_str());
    JAGE_CHECK(opened.ok);
    // the command: a 2 x 2 rect of chunk (1, 0), read back by vegetation.get and from the file; undo gives the empty chunk back
    const ed::CommandResult set = s.run("vegetation.set", parse(R"({"world": "world", "chunk": [1, 0], "rect": [3, 4, 2, 2], "type": 1, "density": 200, "growth": 255, "bits": 1})"));
    if (!set.ok) std::printf("    %s\n", set.error.c_str());
    JAGE_CHECK(set.ok && set.value.find("changed")->as_int() == 4);
    const ed::CommandResult got = s.run("vegetation.get", parse(R"({"world": "world", "chunk": [1, 0], "rect": [3, 4, 2, 2]})"));
    JAGE_CHECK(got.ok && j::write(*got.value.find("cells")) == j::write(parse("[[1, 200, 255, 1], [1, 200, 255, 1], [1, 200, 255, 1], [1, 200, 255, 1]]")));
    std::vector<std::uint32_t> file = chunk_cells(root, 1, 0);
    JAGE_CHECK(file.size() == 64u * 64u && file[4 * 64 + 3] == vg::cell_word(vg::Cell{1, 200, 255, 1}) && file[5 * 64 + 4] == file[4 * 64 + 3] && file[4 * 64 + 5] == 0);
    JAGE_CHECK(!s.run("vegetation.set", parse(R"({"world": "world", "chunk": [1, 0], "rect": [3, 4, 1, 1], "type": 3})")).ok);  // no cover 3
    JAGE_CHECK(s.run("edit.undo").ok && chunk_cells(root, 1, 0)[4 * 64 + 3] == 0);
    JAGE_CHECK(s.run("edit.redo").ok && chunk_cells(root, 1, 0)[4 * 64 + 3] == vg::cell_word(vg::Cell{1, 200, 255, 1}));
    JAGE_CHECK(s.run("scene.save").ok);
    // the CLI twin
    const std::string_view cli[] = {"edit", "vegetation.set", "--project", root, "--scene", "main", "world=world", "chunk=[0,1]", "rect=[0,0,1,1]", "type=2", "growth=9"};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli, res));
    const j::Value cli_answer = parse(res.stdout_text);
    JAGE_CHECK(cli_answer.find("changed") != nullptr && cli_answer.find("changed")->as_int() == 1);
    JAGE_CHECK(chunk_cells(root, 0, 1)[0] == vg::cell_word(vg::Cell{2, 0, 9, 0}));
    // the MCP twin: a world rect over the border of chunks (0, 0) and (1, 0)
    ed::McpServer server(s);
    const std::string tools = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    for (const char* n : {"vegetation.set", "vegetation.get", "vegetation.info", "vegetation.table", "vegetation.levels", "viewport.vegetation"}) JAGE_CHECK(tools.find(std::string("\"name\":\"") + n + "\"") != std::string::npos);
    const std::string reply = server.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"vegetation.set","arguments":{"world":"world","world_rect":[62,10,4,1],"type":1,"density":7,"growth":100}}})");
    JAGE_CHECK(reply.find("\"isError\":false") != std::string::npos);
    if (reply.find("\"isError\":false") == std::string::npos) std::printf("    %s\n", reply.c_str());
    const std::vector<std::uint32_t> left = chunk_cells(root, 0, 0), right = chunk_cells(root, 1, 0);
    const std::uint32_t want = vg::cell_word(vg::Cell{1, 7, 100, 0});
    JAGE_CHECK(left[10 * 64 + 62] == want && left[10 * 64 + 63] == want && right[10 * 64 + 0] == want && right[10 * 64 + 1] == want && right[10 * 64 + 2] == 0);
    const std::string read = server.handle(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"vegetation.get","arguments":{"world":"world","world_rect":[62,10,4,1]}}})");
    const j::Value rv = parse(read);
    const j::Value* content = rv.find("result") != nullptr ? rv.find("result")->find("content") : nullptr;
    const j::Value cells = content != nullptr && !content->as_array().empty() ? parse(content->as_array()[0].find("text")->as_string()) : j::Value();
    JAGE_CHECK(cells.find("cells") != nullptr && j::write(*cells.find("cells")) == j::write(parse("[[1, 7, 100, 0], [1, 7, 100, 0], [1, 7, 100, 0], [1, 7, 100, 0]]")));
    const ed::CommandResult info = s.run("vegetation.info", parse(R"({"world": "world"})"));
    JAGE_CHECK(info.ok && info.value.find("covers")->as_int() == 2 && info.value.find("keys")->as_int() == 1 && info.value.find("quads")->as_int() == 64);
    const ed::CommandResult table = s.run("vegetation.table", parse(R"({"world": "world"})"));
    JAGE_CHECK(table.ok && table.value.find("table") != nullptr && table.value.find("max_places")->as_int() == 2);
    std::printf("    command: %s\n    cli: %s    mcp: 4 cells over the border of chunks (0, 0) and (1, 0)\n", j::write(set.value).c_str(), res.stdout_text.c_str());
}

// A plant of a file from before the field keeps lean 1; a row the command is given without it, in the list or alone, is written as 0.
JAGE_TEST(commands, a_plant_added_by_the_table_command_is_upright_and_one_of_an_old_file_keeps_its_lean) {
    const jage::test::TempDir root_dir("editor-vegetation-lean", false);
    const std::string file = p::join(root_dir.path(), "scenes/world/vegetation/meadow.vegtable.json");
    std::string error, text;
    JAGE_CHECK(cells_world(root_dir, error) && p::read_text(file, text));
    j::Value old = parse(text);
    j::Value* rows = old.find("plants");
    const bool one = rows != nullptr && rows->type() == j::Type::Array && rows->as_array().size() == 1 && rows->as_array()[0].erase("lean");
    JAGE_CHECK(one);
    if (!one) return;
    const j::Value plain = rows->as_array()[0];
    JAGE_CHECK(p::write_text(file, j::write(old)));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root_dir.path(), error) && s.run("scene.open", parse(R"({"name": "main"})")).ok);
    const auto leans = [](const j::Value* table) {
        std::vector<double> out;
        if (const j::Value* plants = table != nullptr ? table->find("plants") : nullptr; plants != nullptr && plants->type() == j::Type::Array)
            for (const j::Value& plant : plants->as_array()) out.push_back(plant.find("lean") != nullptr ? plant.find("lean")->as_double() : -1);
        return out;
    };
    // the leans the command answers and those of the file it wrote
    const auto give = [&](const char* field, const j::Value& value, const std::vector<double>& want) {
        const ed::CommandResult done = s.run("vegetation.table", j::Value(j::Object{{"world", j::Value("world")}, {"field", j::Value(field)}, {"value", value}}));
        if (!done.ok) std::printf("    %s\n", done.error.c_str());
        std::string now;
        const j::Value written = p::read_text(file, now) ? parse(now) : j::Value();
        std::printf("    %s given:", field);
        for (const double lean : leans(&written)) std::printf(" lean %.0f", lean);
        std::printf("\n");
        JAGE_CHECK(done.ok && leans(done.value.find("table")) == want && leans(&written) == want);
    };
    const ed::CommandResult asked = s.run("vegetation.table", parse(R"({"world": "world"})"));
    JAGE_CHECK(asked.ok && leans(asked.value.find("table")) == std::vector<double>{1});
    if (!asked.ok || leans(asked.value.find("table")).size() != 1) return;
    give("plants", j::Value(j::Array{asked.value.find("table")->find("plants")->as_array()[0], plain}), {1, 0});
    give("plants.0", plain, {0, 0});
}

// Undoing vegetation.set or vegetation.table goes through FileTransaction and refuses overwriting an external edit unattended.
JAGE_TEST(commands, vegetation_undo_refuses_outside_edits_and_keeps_replaced_files) {
    const jage::test::TempDir root_dir("editor-vegetation-guarded", false);
    const std::string& root = root_dir.path();
    std::string error;
    JAGE_CHECK(cells_world(root_dir, error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.run("scene.open", parse(R"({"name": "main"})")).ok);

    // vegetation.set: modify the chunk cells file externally, verify unattended undo refuses and files=replace keeps it for redo.
    JAGE_CHECK(s.run("vegetation.set", parse(R"({"world": "world", "chunk": [1, 0], "rect": [0, 0, 2, 2], "type": 1, "density": 150})")).ok);
    std::string cells_file;
    JAGE_CHECK(s.project()->scene_path("world/001_000", vg::kCellsFile, cells_file, error));
    std::vector<std::uint8_t> cells_raw, now_bytes;
    JAGE_CHECK(p::read_file(cells_file, cells_raw) && !cells_raw.empty());
    cells_raw.back() ^= 0x5Au;
    JAGE_CHECK(p::write_file(cells_file, cells_raw));
    JAGE_CHECK(!s.run("edit.undo").ok && p::read_file(cells_file, now_bytes) && now_bytes == cells_raw);
    JAGE_CHECK(s.run("edit.undo", parse(R"({"files": "replace"})")).ok && !p::exists(cells_file));
    JAGE_CHECK(s.run("edit.redo").ok && p::read_file(cells_file, now_bytes) && now_bytes == cells_raw);

    // vegetation.table: modify the table file externally, verify unattended undo refuses and files=replace keeps it for redo.
    JAGE_CHECK(s.run("vegetation.table", parse(R"({"world": "world", "field": "covers.0.places", "value": 4})")).ok);
    const std::string table_file = p::join(root, "scenes/world/vegetation/meadow.vegtable.json");
    std::string table_text, now_text;
    JAGE_CHECK(p::read_text(table_file, table_text));
    const std::string foreign_table = table_text + "\n";
    JAGE_CHECK(p::write_text(table_file, foreign_table));
    JAGE_CHECK(!s.run("edit.undo").ok && p::read_text(table_file, now_text) && now_text == foreign_table);
    JAGE_CHECK(s.run("edit.undo", parse(R"({"files": "replace"})")).ok && p::read_text(table_file, now_text) && now_text != foreign_table);
    JAGE_CHECK(s.run("edit.redo").ok && p::read_text(table_file, now_text) && now_text == foreign_table);
}

JAGE_TEST(commands, named_plant_levels_are_one_edit_in_the_panel_command_cli_and_mcp) {
    namespace a = jage::assets;
    const jage::test::TempDir root("editor-plant-levels", false);
    std::string error;
    JAGE_CHECK(cells_world(root, error));
    a::MeshPrimitive card;
    card.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    card.normals.assign(3, {0, 0, 1});
    card.tangents.assign(3, {1, 0, 0, 1});
    card.uv0 = {{0, 0}, {1, 0}, {0, 1}};
    card.indices = {0, 1, 2};
    card.bounds_max = {1, 1, 0};
    a::Model model;
    for (const char* name : {"Fern_LOD0", "Tuft_LOD2", "Tuft_LOD0", "Fern_LOD1", "Tuft_LOD1"}) model.meshes.push_back({name, {card}});
    JAGE_CHECK(p::create_directories(root.child("assets")) && p::write_file(root.child("assets/field.glb"), a::save_glb(model)));
    std::string mesh;
    {
        a::Database db(root.path());
        JAGE_CHECK(db.open());
        db.scan();
        const auto record = db.find_path("field.glb");
        JAGE_CHECK(record != nullptr);
        if (!record) return;
        const auto sets = a::level_meshes(*record);
        JAGE_CHECK(sets.size() == 2 && a::level_meshes_text(*record).find("Tuft_LOD0 to Tuft_LOD2") != std::string::npos);
        for (const auto& sub : record->subassets) if (sub.name == "mesh:Tuft_LOD1") {
            const auto group = a::level_meshes_of(db, sub.id);
            JAGE_CHECK(group.name == "Tuft" && group.meshes.size() == 3 && group.meshes[1] == sub.id);
            JAGE_CHECK(a::mesh_triangles(db, sub.id) == 1);
            mesh = sub.id.str();
        }
        JAGE_CHECK(!mesh.empty() && db.save());
    }
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root.path(), error) && s.open_scene("world", error) != nullptr);
    s.set_active("world");
    JAGE_CHECK(s.run("vegetation.table", j::Value(j::Object{{"world", j::Value("world")}, {"field", j::Value("plants.0.mesh")}, {"value", j::Value(mesh)}})).ok);
    {
        auto inspector = ed::make_panel("inspector");
        jage::ui::Document doc;
        inspector->build(s, doc.root());
        auto* take = doc.root().find("vegetation-levels-0");
        JAGE_CHECK(take && take->on_click);
        if (!take || !take->on_click) return;
        take->on_click(*take);
        doc.root().clear_children();
        inspector->build(s, doc.root());
        const auto* row = doc.root().find("table-VegetationTable-plants.0.own_levels");
        const auto* summary = row ? row->find("vegetation-plant-0") : nullptr;
        JAGE_CHECK(summary && summary->text().find("L2 1 triangle") != std::string::npos);
        JAGE_CHECK(s.run("edit.undo").ok);
    }
    const auto both = s.run("vegetation.levels", parse(R"({"world":"world","plant":0,"model":"field.glb"})"));
    JAGE_CHECK(!both.ok && both.error.find("several") != std::string::npos);
    const auto set = s.run("vegetation.levels", parse(R"({"world":"world","plant":0,"model":"field.glb","name":"Tuft","from":[8,20],"share":[1,8]})"));
    JAGE_CHECK(set.ok);
    if (!set.ok) { std::printf("    %s\n", set.error.c_str()); return; }
    const auto& levels = set.value.find("levels")->as_array();
    JAGE_CHECK(levels.size() == 3 && levels[1].find("mesh")->as_string() == mesh && levels[2].find("share")->as_int() == 8);
    JAGE_CHECK(!s.run("vegetation.levels", parse(R"({"world":"world","plant":0,"share":[1,0.125]})")).ok);
    JAGE_CHECK(s.run("edit.undo").ok);
    const auto back = s.run("vegetation.levels", parse(R"({"world":"world","plant":0})"));
    JAGE_CHECK(back.ok && back.value.find("levels")->as_array().size() == 1);
    JAGE_CHECK(s.run("edit.redo").ok && s.run("scene.save").ok);
    ed::McpServer server(s);
    const auto reply = server.handle(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"vegetation.levels","arguments":{"world":"world","plant":0,"from":[0,18]}}})");
    JAGE_CHECK(reply.find("\"isError\":false") != std::string::npos);
    const std::string_view args[] = {"edit", "vegetation.levels", "--project", root.path(), "--scene", "main", "world=world", "plant=0"};
    p::ProcessResult result;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, result));
    const auto answer = parse(result.stdout_text);
    const auto* read = answer.find("levels");
    JAGE_CHECK(read && read->as_array().size() == 3 && read->as_array()[2].find("from")->as_double() == 18 && read->as_array()[2].find("share")->as_int() == 8);
}
