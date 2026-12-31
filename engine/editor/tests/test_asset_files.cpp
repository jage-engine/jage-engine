// The asset file commands (manual 14, "Editing files"): each test plays one sequence that once lost a file or a reference.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/json.hpp"
#include "asset_text.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/asset_references.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"

namespace {
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sc = jage::scene;
using Tree = std::map<std::string, std::string>;

j::Value list(std::vector<std::string> paths) { j::Array a; for (std::string& x : paths) a.emplace_back(std::move(x)); return j::Value(std::move(a)); }

struct Game {
    jage::test::TempDir dir;
    jage::test::TempDir bin{"asset-files-bin"};
    ed::Session s;
    bool ok = false;
    explicit Game(const char* tag, const std::map<std::string, std::string>& files = {}) : dir(tag) {
        std::string error;
        s.autosave_enabled = false;
        p::set_trash_folder(bin.path());
        ok = sc::Project::create(root(), "Game", error);
        for (const auto& [path, text] : files) write(path, text);
        ok = ok && s.open_project(root(), error) && s.open_scene("main", error) != nullptr && s.run("asset.scan").ok;
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok);
    }
    ~Game() { p::set_trash_folder({}); }
    Game(const Game&) = delete;
    Game& operator=(const Game&) = delete;
    [[nodiscard]] std::string root() const { return dir.child("game"); }
    [[nodiscard]] std::string at(std::string_view path) const { return p::join(root(), path); }
    void write(std::string_view path, std::string_view text) const { JAGE_CHECK(p::create_directories(p::parent_path(at(path))) && p::write_text(at(path), text)); }
    [[nodiscard]] std::string text(std::string_view path) const { std::string t; return p::read_text(at(path), t) ? t : std::string("(none)"); }
    [[nodiscard]] bool has(std::string_view path) const { return p::exists(at(path)); }
    [[nodiscard]] std::string id(std::string_view path) { const auto r = s.assets()->find_path(path); return r != nullptr ? r->id.str() : std::string(); }
    // every file of the project with its bytes, the cache left out
    [[nodiscard]] Tree tree() const {
        Tree out;
        const std::function<void(const std::string&)> walk = [&](const std::string& rel) {
            std::vector<p::FileInfo> all;
            (void)p::list_directory(rel.empty() ? root() : at(rel), all);
            for (const p::FileInfo& f : all) {
                const std::string path = rel.empty() ? f.name : rel + "/" + f.name;
                if (path == "cache") continue;
                if (f.directory) { out[path + "/"]; walk(path); } else out[path] = text(path);
            }
        };
        walk({});
        return out;
    }
    // the manifest as a merge leaves it: written by another program, some time after the last save
    void merge_manifest(std::string_view text_now) const {
        p::FileInfo before;
        JAGE_CHECK(p::stat(at("assets.manifest.json"), before));
        write("assets.manifest.json", text_now);
        JAGE_CHECK(p::set_modified_time(at("assets.manifest.json"), before.modified_ns + 2'000'000'000));
    }
    ed::CommandResult run(const char* command, j::Object args = {}) {
        ed::CommandResult r = s.run(command, j::Value(std::move(args)));
        if (!r.ok) std::printf("    %s: %s\n", command, r.error.substr(0, 300).c_str());
        return r;
    }
    ed::CommandResult move(std::vector<std::string> paths, const char* to, bool force = false) { return run("asset.move", {{"paths", list(std::move(paths))}, {"to", j::Value(to)}, {"force", j::Value(force)}}); }
    ed::CommandResult rename(const char* path, const char* name) { return run("asset.rename", {{"path", j::Value(path)}, {"name", j::Value(name)}}); }
};
struct Fault {
    explicit Fault(std::string_view stage) { ed::set_file_fault([stage = std::string(stage)](std::string_view at) { return at.starts_with(stage) ? ed::FileFault::Fail : ed::FileFault::None; }); }
    ~Fault() { ed::set_file_fault({}); }
    Fault(const Fault&) = delete;
    Fault& operator=(const Fault&) = delete;
};
}  // namespace

// a material's import reads its graph: the graph moves all the same, and the material is read against it at its new place
JAGE_TEST(asset_files, a_graph_moves_away_from_the_material_that_is_read_against_it) {
    Game g("af-graph", {{"assets/shaders/tint.shadergraph.json", R"({"format":"jage-shadergraph","version":1,"name":"tint","target":{"material":"unlit"},"properties":[{"id":"t","name":"Tint","reference":"_Tint","type":"color","value":[1,1,1,1]}],"nodes":[],"edges":[]})"},
                        {"assets/materials/tint.material.json", R"({"format":"jage-material","version":2,"name":"tint","shader":"ShaderGraph","graph":"shaders/tint.shadergraph.json","properties":{"_Tint":[1,0,0,1],"_Tnt":1},"textures":{}})"}});
    const auto said = [&] {
        std::vector<std::string> out;
        for (const jage::assets::Issue& i : g.s.assets()->issues()) if (i.path == "materials/tint.material.json") out.push_back(i.reason);
        for (const std::string& s : out) std::printf("    %s\n", s.c_str());
        return out;
    };
    JAGE_CHECK(said() == std::vector<std::string>{"unknown property \"_Tnt\" of shader graph shaders/tint.shadergraph.json, ignored: the closest known name is \"_Tint\""});
    JAGE_CHECK(g.run("asset.folder.new", {{"name", j::Value("graphs")}}).ok && g.move({"shaders/tint.shadergraph.json"}, "graphs").ok && g.run("asset.scan").ok);
    JAGE_CHECK(g.text("assets/materials/tint.material.json").find("graphs/tint.shadergraph.json") != std::string::npos);
    JAGE_CHECK(said() == std::vector<std::string>{"unknown property \"_Tnt\" of shader graph graphs/tint.shadergraph.json, ignored: the closest known name is \"_Tint\""});
}

JAGE_TEST(asset_files, two_files_of_one_name_never_end_at_one_place) {
    Game g("af-one-name", {{"assets/a/rock.json", "a"}, {"assets/b/rock.json", "b"}, {"assets/c/keep.json", "c"}});
    const Tree before = g.tree();
    JAGE_CHECK(!g.move({"a/rock.json", "b/rock.json"}, "c").ok && g.tree() == before);
    // a name that differs only by case is the same name on most volumes, and is taken on one that keeps both
    g.write("assets/c/ROCK.json", "C");
    JAGE_CHECK(g.run("asset.scan").ok && !g.move({"a/rock.json"}, "c").ok && g.text("assets/c/ROCK.json") == "C" && g.text("assets/a/rock.json") == "a");
    JAGE_CHECK(g.run("asset.duplicate", {{"paths", list({"a/rock.json"})}, {"to", j::Value("c")}}).ok && g.tree().contains("assets/c/rock 2.json") && !g.tree().contains("assets/c/rock.json"));
    JAGE_CHECK(g.rename("a/rock.json", "Rock.json").ok && g.tree().contains("assets/a/Rock.json") && g.run("edit.undo").ok && g.tree().contains("assets/a/rock.json"));
    // an import of the name is an import over the listed file: asked, numbered or written into it
    const jage::test::TempDir outside("af-one-name-outside");
    JAGE_CHECK(p::write_text(outside.child("rock.json"), "new"));
    const Tree kept = g.tree();
    const auto import = [&](const char* how) { j::Object args{{"files", list({outside.child("rock.json")})}, {"folder", j::Value("c")}}; if (*how != 0) args.emplace_back(how, j::Value(true)); return g.run("asset.import", std::move(args)); };
    const ed::CommandResult asked = import("");
    JAGE_CHECK(!asked.ok && asked.value.find("clash") != nullptr && asked.value.find("clash")->as_array().size() == 1 && asked.value.find("clash")->as_array().front().as_string() == "assets/c/ROCK.json" && g.tree() == kept);
    JAGE_CHECK(import("rename").ok && g.text("assets/c/rock 3.json") == "new" && !g.tree().contains("assets/c/rock.json") && g.run("edit.undo").ok && g.tree() == kept);
    JAGE_CHECK(import("overwrite").ok && g.text("assets/c/ROCK.json") == "new" && !g.tree().contains("assets/c/rock.json") && g.run("edit.undo").ok && g.tree() == kept);
    // a new folder of a folder's name in other case is refused once
    const ed::CommandResult folder = g.run("asset.folder.new", {{"name", j::Value("C")}});
    JAGE_CHECK(!folder.ok && folder.error.find("already exists") != std::string::npos && folder.error.find('\n') == std::string::npos && g.tree() == kept);
}

JAGE_TEST(asset_files, an_undo_puts_nothing_beside_its_name_in_other_case) {
    Game g("af-undo-case", {{"assets/a/rock.json", "a"}, {"assets/kept/x.json", "{}"}});
    JAGE_CHECK(g.move({"a/rock.json"}, "kept").ok);
    g.write("assets/a/ROCK.json", "C");
    const Tree now = g.tree();
    JAGE_CHECK(!g.run("edit.undo").ok && g.tree() == now && !now.contains("assets/a/rock.json") && now.at("assets/kept/rock.json") == "a");
}

// A moved asset is what a prefab's instance inherits at once: the kept root of the prefab goes with the move and with its undo.
JAGE_TEST(asset_files, a_moved_asset_is_what_a_prefab_instance_inherits_at_once) {
    Game g("af-prefab-root", {{"assets/set/a.json", "[1]"}, {"assets/to/x.json", "[0]"}});
    if (!g.ok) return;
    std::string error;
    JAGE_CHECK(g.run("entity.create", {{"name", j::Value("Crate")}}).ok);
    const std::string eid = g.s.primary().str();
    JAGE_CHECK(g.run("component.add", {{"id", j::Value(eid)}, {"type", j::Value("CsgCombine")}, {"value", j::Value(j::Object{{"bake_path", j::Value("set/a.json")}})}}).ok);
    JAGE_CHECK(g.run("prefab.create", {{"name", j::Value("Crate")}}).ok && g.s.save_all(error));
    const auto inherited = [&] {
        const sc::Document& doc = *g.s.active()->doc;
        for (const sc::LocalId id : doc.all()) {
            const sc::Entity* e = doc.find(id);
            if (e == nullptr || e->prefab == nullptr) continue;
            std::map<std::string, j::Value> root;
            (void)ed::prefab_effective_root_components(g.s, *e, &root);
            const auto c = root.find("CsgCombine");
            const j::Value* v = c != root.end() ? c->second.find("bake_path") : nullptr;
            return v != nullptr ? v->as_string() : std::string("(no path)");
        }
        return std::string("(no instance)");
    };
    JAGE_CHECK(inherited() == "set/a.json");
    JAGE_CHECK(g.move({"set/a.json"}, "to").ok);
    std::printf("    inherited after the move: %s\n", inherited().c_str());
    JAGE_CHECK(inherited() == "to/a.json");
    JAGE_CHECK(g.run("edit.undo").ok && inherited() == "set/a.json");
}

JAGE_TEST(asset_files, a_path_below_the_project_is_no_path_below_assets) {
    Game g("af-prefab-path", {{"assets/prefabs/crate/notes.json", "{}"}, {"prefabs/crate/scene.json", "{}"}, {"data/tool.json", R"({"out": "prefabs/crate", "bound": "assets/prefabs/crate/notes.json"})"}});
    const std::string object = "scenes/other/objects/aaaaab.json", instance = R"({"id": "aaaaab", "name": "Crate", "prefab": {"path": "prefabs/crate", "overrides": {"MeshRenderer/note": "prefabs/crate/notes.json"}}})";
    g.write(object, instance);
    const Tree before = g.tree();
    // the tool's own path only looks like one of the assets: the person is asked
    const ed::CommandResult asked = g.rename("prefabs", "models");
    JAGE_CHECK(!asked.ok && asked.value.find("readers") != nullptr && asked.error.find("data/tool.json") != std::string::npos && g.tree() == before);
    JAGE_CHECK(g.run("asset.rename", {{"path", j::Value("prefabs")}, {"name", j::Value("models")}, {"force", j::Value(true)}}).ok);
    JAGE_CHECK(g.text(object).find(R"("path": "prefabs/crate")") != std::string::npos && g.text(object).find("models/crate/notes.json") != std::string::npos);
    JAGE_CHECK(g.text("data/tool.json") == R"({"out": "prefabs/crate", "bound": "assets/models/crate/notes.json"})" && g.run("edit.undo").ok && g.tree() == before);
}

JAGE_TEST(asset_files, an_import_over_a_model_keeps_the_old_files_and_what_lies_beside_them) {
    Game g("af-model");
    const jage::test::TempDir outside("af-model-outside");
    const auto model = [](const char* uri) { return std::string(R"({"asset": {"version": "2.0"}, "images": [{"uri": ")") + uri + R"("}], "nodes": [], "scenes": [{"nodes": []}], "scene": 0})"; };
    const std::string file = outside.child("oak.gltf");
    JAGE_CHECK(p::write_text(file, model("bark.png")) && p::write_text(outside.child("bark.png"), "bark one"));
    JAGE_CHECK(g.run("asset.import", {{"files", list({file})}}).ok && g.text("assets/oak/bark.png") == "bark one");
    g.write("assets/oak/mine.material.json", "{}");
    g.write("assets/oak/bark.png", "painted");
    const Tree mine = g.tree();
    JAGE_CHECK(p::write_text(outside.child("bark.png"), "bark two"));
    const ed::CommandResult clash = g.run("asset.import", {{"files", list({file})}});
    JAGE_CHECK(!clash.ok && clash.value.find("clash") != nullptr && g.tree() == mine);
    JAGE_CHECK(g.run("asset.import", {{"files", list({file})}, {"overwrite", j::Value(true)}}).ok && g.text("assets/oak/bark.png") == "bark two");
    JAGE_CHECK(g.run("edit.undo").ok && g.text("assets/oak/bark.png") == "painted" && g.has("assets/oak/mine.material.json"));
    // nothing new to copy: the undo takes nothing of the person's away
    JAGE_CHECK(p::write_text(outside.child("bark.png"), "painted") && g.run("asset.import", {{"files", list({file})}}).ok && g.run("edit.undo").ok && g.has("assets/oak/mine.material.json"));
}

// Bug: a model picked together with its .mtl and its picture left both a second time beside its folder
JAGE_TEST(asset_files, what_a_picked_model_brings_along_is_copied_once) {
    const jage::test::TempDir outside("af-brought-outside");
    const auto put = [&](const char* name, const char* text) { return p::write_text(outside.child(name), text); };
    JAGE_CHECK(p::create_directories(outside.child("other")) && put("Board.obj", "mtllib Board.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl m\nf 1 2 3\n") && put("Board.mtl", "newmtl m\nmap_Kd face.png\n"));
    JAGE_CHECK(put("face.png", "the face") && put("other/face.png", "another face") && put("notes.txt", "notes"));
    Game g("af-brought");
    const Tree before = g.tree();
    // the picture before the model, as a file dialog sorts them, and a file and a picture of the same name the model does not name
    const ed::CommandResult r = g.run("asset.import", {{"files", list({outside.child("face.png"), outside.child("other/face.png"), outside.child("Board.mtl"), outside.child("Board.obj"), outside.child("notes.txt")})}});
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && g.text("assets/Board/Board.mtl").starts_with("newmtl") && g.text("assets/Board/face.png") == "the face");
    JAGE_CHECK(!g.has("assets/Board.mtl") && g.text("assets/face.png") == "another face" && g.text("assets/notes.txt") == "notes");
    const j::Value* imported = r.value.find("imported");
    JAGE_CHECK(imported != nullptr && j::write(*imported) == j::write(list({"face.png", "Board/Board.obj", "notes.txt"})));
    JAGE_CHECK(g.run("edit.undo").ok && g.tree() == before);
}

// a .glb holds its geometry and may still name its pictures as files beside it
JAGE_TEST(asset_files, a_glb_brings_the_pictures_it_names_along_and_a_missing_one_is_said_once) {
    const auto glb = [](std::string json) {
        while (json.size() % 4 != 0) json += ' ';
        std::string out = "glTF";
        const auto word = [&out](std::size_t v) { for (int i = 0; i < 4; ++i) out += static_cast<char>((v >> (8 * i)) & 0xFFu); };
        word(2); word(12 + 8 + json.size()); word(json.size());
        return out + "JSON" + json;
    };
    const jage::test::TempDir outside("af-glb-outside");
    const std::string kit = outside.child("kit/kit.glb"), whole = glb(R"({"asset": {"version": "2.0"}, "images": [{"uri": "Textures/colour%20map.png"}, {"uri": "Textures/gone.png"}, {"uri": "../secret.png"}, {"uri": "Textures/gone.png"}], "nodes": [], "scenes": [{"nodes": []}], "scene": 0})");
    JAGE_CHECK(p::create_directories(outside.child("kit/Textures")) && p::write_text(kit, whole) && p::write_text(outside.child("kit/Textures/colour map.png"), "the kit's colours") && p::write_text(outside.child("secret.png"), "secret"));
    JAGE_CHECK(p::write_text(outside.child("kit/cut.glb"), whole.substr(0, 40)));
    const auto warned = [](const Game& g, std::string_view picture) {
        std::uint64_t n = 0;
        for (const ed::ConsoleEntry& e : g.s.console())
            if (e.severity == jage::core::Severity::Warning && e.message.find("kit.glb") != std::string::npos && e.message.find(picture) != std::string::npos) { n += e.count; std::printf("    %s\n", e.message.c_str()); }
        return n;
    };
    const auto arrived = [&](Game& g, const std::string& folder) {
        const Tree tree = g.tree();
        JAGE_CHECK(g.text("assets/" + folder + "/kit.glb") == whole && g.text("assets/" + folder + "/Textures/colour map.png") == "the kit's colours");
        JAGE_CHECK(warned(g, "Textures/gone.png") == 1 && warned(g, "../secret.png") == 1);
        JAGE_CHECK(std::none_of(tree.begin(), tree.end(), [](const auto& f) { return f.second == "secret"; }));
    };
    // dropped on the Project window
    Game dropped("af-glb-drop");
    JAGE_CHECK(dropped.run("asset.import", {{"files", list({kit})}}).ok);
    arrived(dropped, "kit");
    // Import Model...
    Game picked("af-glb-pick");
    const ed::CommandResult r = picked.run("model.import", {{"file", j::Value(kit)}, {"place", j::Value(false)}});
    const j::Value *missing = r.value.find("missing"), *refused = r.value.find("refused");
    JAGE_CHECK(r.ok && missing != nullptr && missing->as_array().size() == 1 && refused != nullptr && refused->as_array().size() == 1);
    arrived(picked, "models/kit");
    // one that ends in the middle names nothing, and is copied as it is
    JAGE_CHECK(picked.run("asset.import", {{"files", list({outside.child("kit/cut.glb")})}}).ok && picked.text("assets/cut/cut.glb") == whole.substr(0, 40));
}

JAGE_TEST(asset_files, a_model_over_its_folder_in_other_case_is_a_model_over_that_folder) {
    Game g("af-model-case", {{"assets/OAK/bark.png", "painted"}});
    const jage::test::TempDir outside("af-model-case-outside");
    const std::string file = outside.child("oak.gltf");
    JAGE_CHECK(p::write_text(file, R"({"asset": {"version": "2.0"}, "images": [{"uri": "bark.png"}], "nodes": [], "scenes": [{"nodes": []}], "scene": 0})") && p::write_text(outside.child("bark.png"), "bark one"));
    const Tree before = g.tree();
    const ed::CommandResult clash = g.run("asset.import", {{"files", list({file})}});
    JAGE_CHECK(!clash.ok && clash.value.find("clash") != nullptr && clash.value.find("clash")->as_array().front().as_string() == "assets/OAK/bark.png" && g.tree() == before);
    JAGE_CHECK(g.run("asset.import", {{"files", list({file})}, {"rename", j::Value(true)}}).ok && g.text("assets/oak 2/bark.png") == "bark one" && g.text("assets/OAK/bark.png") == "painted" && !g.tree().contains("assets/oak/"));
}

JAGE_TEST(asset_files, a_failure_in_the_middle_leaves_nothing_half_done) {
    Game g("af-half", {{"assets/a.json", "a"}, {"assets/b.json", "b"}, {"assets/c.json", "c"}});
    const jage::test::TempDir outside("af-half-outside");
    JAGE_CHECK(p::write_text(outside.child("a.json"), "new a") && p::write_text(outside.child("z.json"), "new z"));
    const Tree before = g.tree();
    const std::string id = g.id("b.json");
    { const Fault f("write assets/z.json"); JAGE_CHECK(!g.run("asset.import", {{"files", list({outside.child("a.json"), outside.child("z.json")})}, {"overwrite", j::Value(true)}}).ok); }
    JAGE_CHECK(g.tree() == before);
    { const Fault f("remove assets/b.json"); JAGE_CHECK(!g.run("asset.delete", {{"paths", list({"a.json", "b.json", "c.json"})}}).ok); }
    JAGE_CHECK(g.tree() == before);
    // the database is the last to follow, and its failure takes the files back too
    { const Fault f("state"); JAGE_CHECK(!g.run("asset.delete", {{"paths", list({"b.json"})}}).ok); }
    JAGE_CHECK(g.tree() == before && g.id("b.json") == id && !g.run("edit.undo").ok);
}

JAGE_TEST(asset_files, a_reader_that_cannot_be_written_refuses_the_move) {
    Game g("af-locked", {{"assets/looks/base.json", "{}"}, {"assets/skin.material.json", R"({"map": "looks/base.json"})"}, {"assets/kept/x.json", "{}"}});
    JAGE_CHECK(p::set_read_only(g.at("assets/skin.material.json")));
    if (p::writable(g.at("assets/skin.material.json"))) {
        std::printf("    skipped: the superuser writes a read-only file, so the refused move is not checked\n");
        return;
    }
    const Tree before = g.tree();
    const ed::CommandResult r = g.move({"looks"}, "kept");
    JAGE_CHECK(!r.ok && r.error.find("assets/skin.material.json") != std::string::npos && r.error.find("read-only") != std::string::npos && g.tree() == before);
}

JAGE_TEST(asset_files, an_undo_that_cannot_move_back_changes_no_reference) {
    Game g("af-undo-taken", {{"assets/looks/red.json", "{}"}, {"assets/skin.material.json", R"({"map": "looks/red.json"})"}, {"assets/kept/x.json", "{}"}});
    const Tree before = g.tree();
    JAGE_CHECK(g.move({"looks"}, "kept").ok);
    const Tree moved = g.tree();
    g.write("assets/looks/red.json", "from a checkout");
    JAGE_CHECK(!g.run("edit.undo").ok && g.text("assets/skin.material.json") == moved.at("assets/skin.material.json") && g.text("assets/looks/red.json") == "from a checkout" && g.has("assets/kept/looks/red.json"));
    // the step is still the next undo once the place is free
    JAGE_CHECK(p::remove_directory(g.at("assets/looks")) && g.run("edit.undo").ok && g.tree() == before && g.run("edit.redo").ok && g.tree() == moved);
}

JAGE_TEST(asset_files, an_undo_keeps_newer_project_and_import_settings) {
    Game g("af-settings", {{"assets/ui/icon.json", "{}"}, {"assets/look.json", "{}"}, {"assets/kept/x.json", "{}"}});
    std::string error;
    g.s.project()->settings().set("icon", j::Value("assets/ui/icon.json"));
    const auto look = g.s.assets()->find_path("look.json");
    JAGE_CHECK(look != nullptr && g.s.assets()->set_entry_settings(look->id, j::Value(j::Object{{"mask", j::Value("ui/icon.json")}})) && g.s.assets()->save() && g.s.save_project(error));
    JAGE_CHECK(g.move({"ui"}, "kept").ok && g.s.project()->settings().find("icon")->as_string() == "assets/kept/ui/icon.json" && g.text("project.json").find("assets/kept/ui/icon.json") != std::string::npos);
    g.s.project()->settings().set("layers", j::Value(7));
    JAGE_CHECK(g.s.save_project(error) && g.s.assets()->set_entry_settings(look->id, j::Value(j::Object{{"mask", j::Value("kept/ui/icon.json")}, {"size", j::Value(64)}})));
    JAGE_CHECK(g.run("edit.undo").ok);
    const auto manifest = g.s.assets()->manifest_snapshot();
    const j::Value& settings = manifest->find(look->id)->settings;
    JAGE_CHECK(g.s.project()->settings().find("icon")->as_string() == "assets/ui/icon.json" && g.s.project()->settings().find("layers") != nullptr && settings.find("mask")->as_string() == "ui/icon.json" && settings.find("size") != nullptr);
    JAGE_CHECK(g.text("project.json").find("\"layers\": 7") != std::string::npos && g.text("project.json").find("assets/ui/icon.json") != std::string::npos);
}

JAGE_TEST(asset_files, a_sprite_atlas_follows_its_folder) {
    Game g("af-atlas", {{"assets/sprites/a.json", "{}"}, {"assets/hero.spriteatlas.json", R"({"include": ["sprites"], "exclude": ["sprites/a.json"]})"}, {"assets/tags.json", R"({"tag": "sprites"})"}});
    const ed::CommandResult asked = g.rename("sprites", "hero");  // the word in tags.json may mean it
    JAGE_CHECK(!asked.ok && asked.error.find("assets/tags.json names sprites") != std::string::npos);
    JAGE_CHECK(g.run("asset.rename", {{"path", j::Value("sprites")}, {"name", j::Value("hero")}, {"force", j::Value(true)}}).ok);
    JAGE_CHECK(g.text("assets/hero.spriteatlas.json") == R"({"include": ["hero"], "exclude": ["hero/a.json"]})" && g.text("assets/tags.json") == R"({"tag": "sprites"})");
}

JAGE_TEST(asset_files, a_renamed_texture_keeps_the_references_to_its_sprite) {
    const jage::jobs::ScopedStart pool;
    Game g("af-sprite");
    jage::assets::Image img;
    img.width = img.height = 4;
    img.pixels.assign(64, 255);
    JAGE_CHECK(p::create_directories(g.at("assets")) && p::write_file(g.at("assets/icon.png"), jage::assets::encode_png(img)) && g.run("asset.scan").ok);
    const auto icon = g.s.assets()->find_path("icon.png");
    JAGE_CHECK(icon != nullptr);
    if (icon == nullptr) return;
    JAGE_CHECK(g.s.assets()->set_entry_settings(icon->id, j::Value(j::Object{{"sprite_mode", j::Value("single")}})) && g.run("asset.scan").ok);
    const jage::assets::AssetId sprite = jage::assets::AssetId::sub(icon->id, jage::assets::sprite_subasset_name("icon"));
    const auto reached = [&] { return g.s.assets()->resolve_id(sprite).str(); };
    JAGE_CHECK(g.s.assets()->find_subasset_owner(sprite) != nullptr && g.rename("icon.png", "logo").ok && g.run("asset.scan").ok);
    const std::string logo = jage::assets::AssetId::sub(icon->id, jage::assets::sprite_subasset_name("logo")).str();
    std::printf("    %s reaches %s\n", sprite.str().c_str(), reached().c_str());
    JAGE_CHECK(reached() == logo && g.s.assets()->find_subasset_owner(sprite) != nullptr);
    JAGE_CHECK(g.run("edit.undo").ok && g.run("asset.scan").ok && reached() == sprite.str() && g.s.assets()->find_subasset_owner(sprite) != nullptr);
}

JAGE_TEST(asset_files, a_trash_that_refuses_keeps_the_assets) {
    Game g("af-trash", {{"assets/a.json", "a"}, {"assets/b/c.json", "c"}});
    JAGE_CHECK(p::write_text(g.bin.child("file"), "no folder"));
    const Tree before = g.tree();
    p::set_trash_folder(g.bin.child("file"));
    JAGE_CHECK(!g.run("asset.delete", {{"paths", list({"a.json", "b"})}}).ok && g.tree() == before);
    p::set_trash_folder(g.bin.path());
    JAGE_CHECK(g.run("asset.delete", {{"paths", list({"a.json", "b"})}}).ok && !g.has("assets/b") && !g.has("assets/a.json"));
    // the person empties the trash: the undo has its own copy
    JAGE_CHECK(p::remove_directory(g.bin.path()) && g.run("edit.undo").ok && g.tree() == before);
}

JAGE_TEST(asset_files, names_go_into_each_format_with_its_escapes) {
    Game g("af-escape", {{"assets/ui/hud.uss", ".a { background-image: url(../looks/base.json); }"}, {"assets/ui/hud.xml", R"(<UI><Style src="../looks &amp; co/a.uss"/><Style src="../looks/b.uss"/></UI>)"},
                        {"assets/looks/base.json", "{}"}, {"assets/looks/b.uss", ".b {}"}, {"assets/looks & co/a.uss", ".a {}"}, {"assets/skin.material.json", R"({"map": "looks/base.json"})"}, {"assets/in/x.json", "{}"}});
    const Tree before = g.tree();
    // a bracket ends url( early: refused, and nothing has changed
    const ed::CommandResult bracket = g.rename("looks", "looks (old)");
    JAGE_CHECK(!bracket.ok && bracket.error.find("assets/ui/hud.uss") != std::string::npos && g.tree() == before);
    JAGE_CHECK(g.move({"looks & co"}, "in").ok && g.text("assets/ui/hud.xml").find("../in/looks &amp; co/a.uss") != std::string::npos && g.run("edit.undo").ok && g.tree() == before);
#if !defined(_WIN32)
    // a folder made in the file manager with a quote in its name; the stylesheet's plain url( cannot hold it, a quoted one can
    g.write("assets/ui/hud.uss", ".a { background-image: url('../looks/base.json'); }");
    g.write("assets/3\" pipes/y.json", "{}");
    JAGE_CHECK(g.run("asset.scan").ok && g.move({"looks"}, "3\" pipes").ok);
    j::Value v;
    j::ParseError error;
    JAGE_CHECK(j::parse(g.text("assets/skin.material.json"), v, error) && v.find("map")->as_string() == "3\" pipes/looks/base.json" && g.text("assets/ui/hud.xml").find("../3&quot; pipes/looks/b.uss") != std::string::npos && g.text("assets/ui/hud.uss").find("url('../3\" pipes/looks/base.json')") != std::string::npos);
#endif
}

JAGE_TEST(asset_files, an_undo_never_takes_a_painted_copy_away) {
    Game g("af-painted", {{"assets/tree.json", "tree"}});
    JAGE_CHECK(g.run("asset.duplicate", {{"paths", list({"tree.json"})}}).ok && g.has("assets/tree 2.json"));
    g.write("assets/tree 2.json", "painted");
    const ed::CommandResult r = g.run("edit.undo");
    JAGE_CHECK(!r.ok && r.error.find("assets/tree 2.json") != std::string::npos && g.text("assets/tree 2.json") == "painted");
    JAGE_CHECK(g.run("edit.undo", {{"files", j::Value("leave")}}).ok && g.text("assets/tree 2.json") == "painted");
}

// An open scene follows in its file and in memory, its singletons and overrides too, and is no more unsaved than before.
JAGE_TEST(asset_files, an_open_scene_follows_and_stays_saved) {
    Game g("af-open", {{"assets/looks/base.xml", "<UI/>"}, {"assets/kept/x.json", "{}"}});
    std::string error;
    const ed::CommandResult made = g.run("entity.create", {{"name", j::Value("Hud")}});
    JAGE_CHECK(made.ok && g.run("component.add", {{"id", *made.value.find("created")}, {"type", j::Value("CsgCombine")}, {"value", j::Value(j::Object{{"bake_path", j::Value("looks/base.xml")}})}}).ok && g.s.save_scene(*g.s.active(), error));
    const Tree before = g.tree();
    JAGE_CHECK(g.move({"looks"}, "kept").ok && !g.s.active()->dirty);
    const auto markup = [&] { return g.s.active()->doc->find_name("Hud")->components.at("CsgCombine").find("bake_path")->as_string(); };
    std::string files;
    for (const auto& [path, text] : g.tree()) if (path.starts_with("scenes/main/")) files += text;
    JAGE_CHECK(markup() == "kept/looks/base.xml" && files.find("kept/looks/base.xml") != std::string::npos && files.find("\"looks/base.xml") == std::string::npos);
    JAGE_CHECK(g.run("edit.undo").ok && markup() == "looks/base.xml" && !g.s.active()->dirty && g.tree() == before);
}

// What is imported never meets itself: two files of one name get a number, and a folder that holds the project is refused.
JAGE_TEST(asset_files, an_undone_copy_leaves_no_entry_and_comes_back_with_its_id) {
    Game g("af-entries", {{"assets/set/a.json", "[1]"}, {"assets/set/b.json", "[2]"}});
    const jage::test::TempDir outside("af-entries-outside");
    JAGE_CHECK(p::write_text(outside.child("z.json"), "[3]"));
    const Tree before = g.tree();
    JAGE_CHECK(g.run("asset.duplicate", {{"paths", list({"set"})}}).ok && g.run("asset.import", {{"files", list({outside.child("z.json")})}}).ok);
    const Tree after = g.tree();
    const std::string copy = g.id("set 2/a.json"), in = g.id("z.json");
    JAGE_CHECK(!copy.empty() && !in.empty() && g.run("edit.undo").ok && g.run("edit.undo").ok);
    JAGE_CHECK(g.tree() == before && g.s.assets()->entries_without_source().empty() && g.s.assets()->issues().empty());
    JAGE_CHECK(g.run("edit.redo").ok && g.run("edit.redo").ok && g.tree() == after && g.id("set 2/a.json") == copy && g.id("z.json") == in);
}

// Review M1: the files followed and the open document did not, when a component's assembly is not there
JAGE_TEST(asset_files, a_component_no_schema_knows_follows_in_the_open_scene) {
    Game g("af-unknown", {{"assets/ui/icon.json", "{}"}});
    std::string error;
    g.write("scenes/main/objects/aaaaab.json", R"({"id": "aaaaab", "name": "Door", "components": {"GameDoor": {"icon": "ui/icon.json", "odd": [1, {"x": "assets/ui/icon.json"}]}}})");
    JAGE_CHECK(g.s.reload_scene("main", error));
    const auto icon = [&] { const sc::Entity* e = g.s.active()->doc->find_name("Door"); return e != nullptr ? e->components.at("GameDoor").find("icon")->as_string() : std::string(); };
    JAGE_CHECK(g.rename("ui", "hud").ok && icon() == "hud/icon.json" && !g.s.active()->dirty);
    JAGE_CHECK(g.run("entity.create", {{"name", j::Value("Other")}}).ok);
    if (!g.s.save_scene(*g.s.active(), error)) std::printf("    save: %s\n", error.c_str());
    JAGE_CHECK(error.empty());
    JAGE_CHECK(g.text("scenes/main/objects/aaaaab.json").find("hud/icon.json") != std::string::npos && g.text("scenes/main/objects/aaaaab.json").find("\"ui/") == std::string::npos);
    JAGE_CHECK(g.run("edit.undo").ok && g.run("edit.undo").ok && icon() == "ui/icon.json");
    // the save since wrote the whole file: by value it is the one before the rename
    const std::string after = g.text("scenes/main/objects/aaaaab.json");
    JAGE_CHECK(after.find("\"icon\": \"ui/icon.json\"") != std::string::npos && after.find("\"x\": \"assets/ui/icon.json\"") != std::string::npos && after.find("hud/") == std::string::npos);
}

// Review M2: a document opened between a move and its undo kept the place that is gone
JAGE_TEST(asset_files, a_scene_opened_after_the_move_follows_its_undo) {
    Game g("af-opened", {{"assets/looks/base.xml", "<UI/>"}, {"assets/kept/x.json", "{}"}});
    std::string error;
    JAGE_CHECK(g.run("scene.new", {{"name", j::Value("other")}}).ok);
    const std::string object = "scenes/other/objects/aaaaab.json";
    g.write(object, R"({"id": "aaaaab", "name": "Hud", "components": {"GameHud": {"markup": "looks/base.xml"}}})");
    JAGE_CHECK(g.run("scene.close", {{"name", j::Value("other")}}).ok && g.s.open_scene("main", error) != nullptr && g.s.document("other") == nullptr);
    JAGE_CHECK(g.move({"looks"}, "kept").ok && g.text(object).find("kept/looks/base.xml") != std::string::npos && g.s.open_scene("other", error) != nullptr);
    const auto markup = [&] { return g.s.document("other")->doc->find_name("Hud")->components.at("GameHud").find("markup")->as_string(); };
    g.s.set_active("main");
    JAGE_CHECK(markup() == "kept/looks/base.xml" && g.run("edit.undo").ok && markup() == "looks/base.xml" && g.text(object).find("\"looks/base.xml") != std::string::npos && !g.s.document("other")->dirty);
    JAGE_CHECK(g.run("edit.redo").ok && markup() == "kept/looks/base.xml" && !g.s.document("other")->dirty);
    // a reference saved since the step is in no change of it: the document follows and says that it is unsaved
    g.s.set_active("other");
    JAGE_CHECK(g.run("component.add", {{"id", j::Value("aaaaab")}, {"type", j::Value("CsgCombine")}, {"value", j::Value(j::Object{{"bake_path", j::Value("kept/looks/base.xml")}})}}).ok && g.s.save_scene(*g.s.document("other"), error));
    g.s.set_active("main");
    JAGE_CHECK(g.run("edit.undo").ok && markup() == "looks/base.xml" && g.s.document("other")->dirty && g.s.document("other")->doc->find_name("Hud")->components.at("CsgCombine").find("bake_path")->as_string() == "looks/base.xml");
}

// Review M3 and M4: what cannot be read is named before the step, and a name in JSON's escapes is found
JAGE_TEST(asset_files, a_file_nobody_can_read_is_named_and_escaped_names_follow) {
    Game g("af-unread", {{"assets/B\xC3\xA4ume/eiche.json", "{}"}, {"assets/data/items.json", "{\"icon\": \"B\\u00e4ume/eiche.json\"}"}, {"source/tool.py", "ICON = 'assets/B\xC3\xA4ume/eiche.json'\n"}, {"source/Load.cpp", "const char* icon = \"B\xC3\xA4ume/eiche.json\";\n"}, {"tools/notes.json", "{\"guid\": B\xC3\xA4ume"}});
    const ed::CommandResult asked = g.rename("B\xC3\xA4ume", "Wald");
    JAGE_CHECK(!asked.ok && asked.error.find("source/tool.py") != std::string::npos && asked.error.find("source/Load.cpp") != std::string::npos && asked.error.find("items.json") == std::string::npos);
    JAGE_CHECK(p::remove_directory(g.at("source")) && g.rename("B\xC3\xA4ume", "Wald").ok && g.text("assets/data/items.json") == R"({"icon": "Wald/eiche.json"})");
    // the import settings of another asset name it too
    const auto other = g.s.assets()->find_path("data/items.json");
    JAGE_CHECK(other != nullptr && g.s.assets()->set_entry_settings(other->id, j::Value(j::Object{{"mask", j::Value("Wald/eiche.json")}})));
    g.write("assets/data/items.json", "{}");
    const ed::AssetUsers users = ed::asset_users(g.s, {"Wald"});
    JAGE_CHECK(users.users.size() == 1 && users.users.front().user == "assets/data/items.json" && users.unchecked.empty());
#if !defined(_WIN32)
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::set_file_mode(g.at("assets/data/items.json"), 0));
    if (p::read_file(g.at("assets/data/items.json"), bytes)) return;  // root reads everything
    const Tree before = g.tree();
    const ed::CommandResult r = g.rename("Wald", "Forst");
    JAGE_CHECK(!r.ok && r.value.find("readers") != nullptr && r.error.find("assets/data/items.json cannot be read") != std::string::npos && g.tree() == before);
    JAGE_CHECK(ed::asset_users(g.s, {"Wald"}).unchecked.size() == 1 && p::set_file_mode(g.at("assets/data/items.json"), 0644));
#endif
}

// Two files of one content on their way beside the frame: a pass of the watcher in between took the one for the other.
JAGE_TEST(asset_files, the_watcher_rests_while_files_move) {
    const jage::jobs::ScopedStart pool;
    std::map<std::string, std::string> files{{"assets/to/x.json", "[0]"}};
    for (int i = 0; i < 40; ++i) files["assets/set/" + std::to_string(i) + ".json"] = "[1]";
    Game g("af-rest", files);
    std::map<std::string, std::string> ids;
    for (int i = 0; i < 40; ++i) ids[std::to_string(i) + ".json"] = g.id("set/" + std::to_string(i) + ".json");
    g.s.frame_loop = g.s.watch_in_background = true;
    std::vector<std::string> paths;
    for (const auto& [name, id] : ids) paths.push_back("set/" + name);
    const ed::CommandResult r = g.move(paths, "to");
    JAGE_CHECK(r.ok && r.value.find("running") != nullptr && !g.s.files_running().empty() && g.run("asset.scan").later != nullptr);  // after the step
    const jage::test::HangDeadline wait(60);
    while (wait.open() && !g.s.files_running().empty()) { g.s.poll_assets(); g.s.finish_ended_background(); }
    bool same = true;
    for (const auto& [name, id] : ids) same = same && g.id("to/" + name) == id && g.has("assets/to/" + name);
    JAGE_CHECK(same);
}

JAGE_TEST(asset_files, a_deleted_asset_leaves_no_entry_for_the_next_file_of_its_name) {
    Game g("af-inherit", {{"assets/a.json", "[1]"}, {"assets/b.json", "[2]"}});
    const Tree before = g.tree();
    const std::string id = g.id("a.json");
    JAGE_CHECK(g.run("asset.delete", {{"paths", list({"a.json"})}}).ok && g.s.assets()->entries_without_source().empty() && g.s.assets()->issues().empty() && g.text("assets.manifest.json").find(id) == std::string::npos);
    JAGE_CHECK(g.run("edit.undo").ok && g.tree() == before && g.id("a.json") == id && g.run("edit.redo").ok);
    g.write("assets/a.json", "[3]");
    JAGE_CHECK(g.run("asset.scan").ok && !g.id("a.json").empty() && g.id("a.json") != id);
}

// A file step made with no scene open is the project's own: Cmd+Z takes it back, and a scene opened since does not lose it.
JAGE_TEST(asset_files, a_delete_without_an_open_scene_comes_back_under_its_id_also_after_a_scene_opened) {
    Game g("af-no-scene", {{"assets/a.json", "[1]"}, {"assets/b.json", "[2]"}});
    std::string error;
    const Tree before = g.tree();
    const std::string id = g.id("a.json");
    JAGE_CHECK(g.run("scene.close", {{"name", j::Value("main")}}).ok && g.s.active() == nullptr);
    JAGE_CHECK(g.run("asset.delete", {{"paths", list({"a.json"})}}).ok && !g.has("assets/a.json") && g.s.project_steps(false) == 1);
    JAGE_CHECK(g.run("edit.undo").ok && g.tree() == before && g.id("a.json") == id && g.s.project_steps(true) == 1);
    JAGE_CHECK(g.run("edit.redo").ok && !g.has("assets/a.json") && g.id("a.json").empty());
    // a scene opened since has no step of its own: the next undo is the delete
    JAGE_CHECK(g.s.open_scene("main", error) != nullptr && g.run("edit.undo").ok && g.tree() == before && g.id("a.json") == id && !g.s.active()->dirty);
    // the scene's own steps come first, then the project's
    JAGE_CHECK(g.run("edit.redo").ok && !g.has("assets/a.json") && g.run("entity.create", {{"name", j::Value("Box")}}).ok && g.s.active()->doc->find_name("Box") != nullptr);
    JAGE_CHECK(g.run("edit.undo").ok && g.s.active()->doc->find_name("Box") == nullptr && !g.has("assets/a.json"));
    JAGE_CHECK(g.run("edit.undo").ok && g.has("assets/a.json") && g.id("a.json") == id && !g.run("edit.undo").ok);
    // a move, a rename, a copy and an import without a scene are steps alike, and the project's end takes them along
    JAGE_CHECK(g.s.save_scene(*g.s.active(), error));
    const Tree saved = g.tree();
    JAGE_CHECK(g.run("scene.close", {{"name", j::Value("main")}}).ok && g.run("asset.folder.new", {{"name", j::Value("kept")}}).ok && g.move({"a.json"}, "kept").ok && g.rename("kept/a.json", "c").ok);
    JAGE_CHECK(g.run("asset.duplicate", {{"paths", list({"b.json"})}}).ok && g.has("assets/b 2.json") && g.has("assets/kept/c.json") && g.id("kept/c.json") == id && g.s.project_steps(false) == 4);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(g.run("edit.undo").ok);
    JAGE_CHECK(g.tree() == saved && g.id("a.json") == id && !g.run("edit.undo").ok);
    g.s.close_project();
    JAGE_CHECK(g.s.project_steps(false) == 0 && g.s.project_steps(true) == 0);
}

// Redo gives back in the order the undo took: the project's step before the scene's, whatever the scene still has to redo.
JAGE_TEST(asset_files, a_project_step_is_redone_before_the_scene_step_made_after_it) {
    Game g("af-redo-order", {{"assets/a.json", "[1]"}});
    std::string error;
    const std::string id = g.id("a.json");
    JAGE_CHECK(g.run("scene.close", {{"name", j::Value("main")}}).ok && g.run("asset.folder.new", {{"name", j::Value("kept")}}).ok && g.s.open_scene("main", error) != nullptr);
    JAGE_CHECK(g.move({"a.json"}, "kept").ok && g.has("assets/kept/a.json"));
    JAGE_CHECK(g.run("edit.undo").ok && g.has("assets/a.json") && g.has("assets/kept") && g.run("edit.undo").ok && !g.has("assets/kept"));
    // the folder first, then the move into it
    JAGE_CHECK(g.run("edit.redo").ok && g.has("assets/kept") && g.has("assets/a.json") && g.s.project_steps(true) == 0);
    JAGE_CHECK(g.run("edit.redo").ok && g.has("assets/kept/a.json") && g.id("kept/a.json") == id && !g.run("edit.redo").ok);
}

// A new step of a scene ends what of the project's steps could be redone, as it ends the scene's own.
JAGE_TEST(asset_files, a_scene_edit_ends_the_redo_of_a_project_step) {
    Game g("af-stale-redo", {{"assets/a.json", "[1]"}, {"assets/b.json", "[2]"}});
    std::string error;
    JAGE_CHECK(g.run("scene.close", {{"name", j::Value("main")}}).ok && g.run("asset.delete", {{"paths", list({"a.json"})}}).ok && g.run("edit.undo").ok && g.has("assets/a.json"));
    JAGE_CHECK(g.s.open_scene("main", error) != nullptr && g.s.project_steps(true) == 1 && g.run("entity.create", {{"name", j::Value("Box")}}).ok && g.s.project_steps(true) == 0);
    JAGE_CHECK(!g.run("edit.redo").ok && g.has("assets/a.json") && g.s.active()->doc->find_name("Box") != nullptr);
    // a file step of the scene ends it alike, and the turn of a project step itself ends nothing
    JAGE_CHECK(g.run("edit.undo").ok && g.s.save_scene(*g.s.active(), error) && g.run("scene.close", {{"name", j::Value("main")}}).ok);
    JAGE_CHECK(g.run("asset.delete", {{"paths", list({"a.json"})}}).ok && g.run("asset.delete", {{"paths", list({"b.json"})}}).ok && g.run("edit.undo").ok && g.run("edit.undo").ok && g.s.project_steps(true) == 2);
    JAGE_CHECK(g.run("edit.redo").ok && g.s.project_steps(true) == 1 && g.s.open_scene("main", error) != nullptr && g.run("asset.folder.new", {{"name", j::Value("kept")}}).ok && g.s.project_steps(true) == 0 && g.has("assets/b.json"));
}

// Each side takes back its own: a client's undo leaves the window's file step made without a scene, and the other way round.
JAGE_TEST(asset_files, a_project_step_is_undone_by_the_side_that_made_it) {
    Game g("af-sides", {{"assets/a.json", "[1]"}, {"assets/b.json", "[2]"}});
    JAGE_CHECK(g.run("scene.close", {{"name", j::Value("main")}}).ok && g.run("asset.delete", {{"paths", list({"a.json"})}}).ok);
    ed::Seat client;
    client.name = "agent";
    {
        const ed::SeatScope scope(g.s, &client);
        const ed::CommandResult refused = g.s.run("edit.undo");
        JAGE_CHECK(!refused.ok && refused.error.find("the window") != std::string::npos && !g.has("assets/a.json"));
        JAGE_CHECK(g.run("asset.delete", {{"paths", list({"b.json"})}}).ok && !g.has("assets/b.json"));
    }
    const ed::CommandResult refused = g.s.run("edit.undo");
    JAGE_CHECK(!refused.ok && refused.error.find("agent") != std::string::npos && !g.has("assets/b.json"));
    {
        const ed::SeatScope scope(g.s, &client);
        JAGE_CHECK(g.run("edit.undo").ok && g.has("assets/b.json"));
    }
    // the client's step waits in the redo: the window's redo leaves it, and with any it takes the newest whoever made it
    JAGE_CHECK(!g.s.run("edit.redo").ok && g.has("assets/b.json") && g.run("edit.undo").ok && g.has("assets/a.json") && g.run("edit.redo").ok && !g.has("assets/a.json"));
    JAGE_CHECK(g.run("edit.redo", {{"any", j::Value(true)}}).ok && !g.has("assets/b.json"));
}

// What leaves the project is a copy: a texture and a folder arrive whole, the project keeps its own, and nothing outside is replaced.
JAGE_TEST(asset_files, exported_assets_arrive_whole_and_stay_in_the_project) {
    Game g("af-export", {{"assets/art/wood.png", "wood"}, {"assets/looks/red.material.json", "{}"}, {"assets/looks/deep/hud.uss", ".a { color: red; }"}, {"assets/other/wood.png", "other"}});
    const jage::test::TempDir outside("af-export-outside");
    const Tree before = g.tree();
    const std::string to = outside.path();
    const auto text = [&](std::string_view name) { std::string t; return p::read_text(p::join(to, name), t) ? t : std::string("(none)"); };
    const ed::CommandResult made = g.run("asset.export", {{"paths", list({"art/wood.png", "looks"})}, {"to", j::Value(to)}});
    JAGE_CHECK(made.ok && made.value.find("copied") != nullptr && made.value.find("copied")->as_array().size() == 2 && made.value.find("files")->as_int() == 3);
    JAGE_CHECK(text("wood.png") == "wood" && text("looks/red.material.json") == "{}" && text("looks/deep/hud.uss") == ".a { color: red; }" && g.tree() == before);
    std::vector<p::FileInfo> all;
    JAGE_CHECK(p::list_directory(to, all) && all.size() == 2 && g.s.project_steps(false) == 0 && !g.s.active()->dirty);
    // a name that is taken there refuses the whole call, and what lies there stays
    JAGE_CHECK(p::write_text(p::join(to, "wood.png"), "mine") && p::create_directories(p::join(to, "fresh")));
    const ed::CommandResult taken = g.s.run("asset.export", j::Value(j::Object{{"paths", list({"other", "other/wood.png"})}, {"to", j::Value(to)}}));
    JAGE_CHECK(taken.ok && text("other/wood.png") == "other");
    const ed::CommandResult again = g.s.run("asset.export", j::Value(j::Object{{"paths", list({"looks/deep", "other/wood.png"})}, {"to", j::Value(to)}}));
    JAGE_CHECK(!again.ok && again.error.find("wood.png exists") != std::string::npos && text("wood.png") == "mine" && !p::exists(p::join(to, "deep")));
    // two of one name, a folder of the project and a place that is none are refused
    JAGE_CHECK(!g.s.run("asset.export", j::Value(j::Object{{"paths", list({"art/wood.png", "other/wood.png"})}, {"to", j::Value(p::join(to, "fresh"))}})).ok && !p::exists(p::join(to, "fresh/wood.png")));
    JAGE_CHECK(!g.s.run("asset.export", j::Value(j::Object{{"paths", list({"art/wood.png"})}, {"to", j::Value(g.at("assets/looks"))}})).ok && !g.s.run("asset.export", j::Value(j::Object{{"paths", list({"art/wood.png"})}, {"to", j::Value(p::join(to, "none"))}})).ok);
    JAGE_CHECK(g.tree() == before && p::list_directory(to, all) && all.size() == 4);
#if !defined(_WIN32)
    // a link in the last item refuses the call before the first item is copied
    const jage::test::TempDir second("af-export-links");
    JAGE_CHECK(p::create_symlink("../red.material.json", g.at("assets/looks/deep/link.json")));
    const ed::CommandResult linked = g.s.run("asset.export", j::Value(j::Object{{"paths", list({"art/wood.png", "looks"})}, {"to", j::Value(second.path())}}));
    JAGE_CHECK(!linked.ok && linked.error.find("is a link") != std::string::npos && p::list_directory(second.path(), all) && all.empty());
#endif
}

// A killed editor's files go back at the next open, and the manifest it had saved by then goes with them: files of one content keep their ids.
JAGE_TEST(asset_files, a_manifest_goes_back_with_the_files_of_a_killed_step) {
    Game g("af-killed", {{"assets/set/a.json", "[1]"}, {"assets/set/b.json", "[1]"}, {"assets/to/c.json", "[2]"}});
    const Tree before = g.tree();
    for (const int kind : {0, 1, 2}) {
        int journals = 0;
        ed::set_file_fault([&](std::string_view at) { return at == "journal" && ++journals == 2 ? ed::FileFault::Crash : ed::FileFault::None; });
        const ed::CommandResult r = kind == 2 ? g.run("asset.delete", {{"paths", list({"set"})}}) : kind == 1 ? g.run("asset.duplicate", {{"paths", list({"set"})}}) : g.run("asset.move", {{"paths", list({"set"})}, {"to", j::Value("to")}});
        ed::set_file_fault({});
        JAGE_CHECK(!r.ok && g.tree() != before);
        std::string error;
        JAGE_CHECK(g.s.open_project(g.root(), error) && g.tree() == before && g.s.run("asset.scan").ok && g.tree() == before);
        JAGE_CHECK(g.s.open_scene("main", error) != nullptr);
    }
}

// The last stage of a run writes that it is done: when it fails, the files and the database both go back.
JAGE_TEST(asset_files, a_move_whose_end_cannot_be_written_is_taken_back) {
    Game g("af-end", {{"assets/set/a.json", "[1]"}, {"assets/to/b.json", "[2]"}});
    const Tree before = g.tree();
    const std::string id = g.id("set/a.json");
    int journals = 0;
    ed::set_file_fault([&](std::string_view at) { return at == "journal" && ++journals == 2 ? ed::FileFault::Fail : ed::FileFault::None; });
    const ed::CommandResult r = g.run("asset.move", {{"paths", list({"set"})}, {"to", j::Value("to")}});
    ed::set_file_fault({});
    JAGE_CHECK(!r.ok && g.tree() == before && g.id("set/a.json") == id);
    JAGE_CHECK(g.run("asset.move", {{"paths", list({"set"})}, {"to", j::Value("to")}}).ok && g.id("to/set/a.json") == id);
}

JAGE_TEST(asset_files, an_import_never_meets_itself) {
    Game g("af-import", {{"assets/kept/x.json", "{}"}});
    const jage::test::TempDir outside("af-import-outside");
    for (const char* f : {"one/tree.json", "two/tree.json"}) JAGE_CHECK(p::create_directories(p::parent_path(outside.child(f))) && p::write_text(outside.child(f), f));
    JAGE_CHECK(g.run("asset.import", {{"files", list({outside.child("one/tree.json"), outside.child("two/tree.json")})}}).ok && g.text("assets/tree.json") == "one/tree.json" && g.text("assets/tree 2.json") == "two/tree.json");
    JAGE_CHECK(!g.run("asset.import", {{"files", list({g.dir.path()})}}).ok);
    // code that loads an asset by its key is a user of it
    g.write("source/Load.cs", "class Load { object Get() => Resources.Load(\"tree\"); }");
    g.write("assets/Resources/tree.json", "{}");
    JAGE_CHECK(g.run("asset.scan").ok);
    const ed::CommandResult used = g.run("asset.delete", {{"paths", list({"Resources/tree.json"})}});
    JAGE_CHECK(!used.ok && used.error.find("source/Load.cs") != std::string::npos);
}

// A second search reuses settled stamps and content-hashed parses so unchanged files are not read again.
JAGE_TEST(asset_files, a_second_search_reads_changed_files_only_and_keeps_cache_by_content_hash) {
    std::map<std::string, std::string> init{{"assets/set/a.json", "[1]"}, {"assets/set/b.json", "[2]"}, {"assets/to/x.json", "[0]"}};
    for (int i = 0; i < 240; ++i)
        init["assets/bulk/f" + std::to_string(i) + ".json"] = "{\"kind\":\"prop\",\"index\":" + std::to_string(i) + ",\"note\":\"payload_" + std::to_string(i) + "\"}";
    init["source/Alpha.cs"] = "class Alpha { string path = \"assets/other/none.json\"; }\n";
    init["assets/ui/panel.uss"] = ".root { background-image: url(\"../set/a.json\"); }\n";
    Game g("af-search-cache", init);
    // Age all files past the 2-second volume-clock settle window so stamps settle on the first pass.
    const std::int64_t aged = p::wall_ns() - 10'000'000'000LL;
    for (const auto& [rel, _] : init) JAGE_CHECK(p::set_modified_time(g.at(rel), aged));
    JAGE_CHECK(p::set_modified_time(g.at("project.json"), aged) && p::set_modified_time(g.at("scenes/main/scene.json"), aged));

    const ed::AssetUsers u1 = ed::asset_users(g.s, {"set/a.json"});
    const ed::TextSearchStats s1 = ed::last_text_search_stats(g.s);
    const ed::AssetUsers u2 = ed::asset_users(g.s, {"set/a.json"});
    const ed::TextSearchStats s2 = ed::last_text_search_stats(g.s);
    std::printf("    search1: scanned %llu read %llu stamp_hits %llu hash_hits %llu (%.2f ms)\n",
                static_cast<unsigned long long>(s1.files_scanned), static_cast<unsigned long long>(s1.files_read),
                static_cast<unsigned long long>(s1.stamp_hits), static_cast<unsigned long long>(s1.hash_hits), s1.duration_ms);
    std::printf("    search2: scanned %llu read %llu stamp_hits %llu hash_hits %llu (%.2f ms)\n",
                static_cast<unsigned long long>(s2.files_scanned), static_cast<unsigned long long>(s2.files_read),
                static_cast<unsigned long long>(s2.stamp_hits), static_cast<unsigned long long>(s2.hash_hits), s2.duration_ms);
    JAGE_CHECK(u1.users.size() == 1 && u1.users[0].user == "assets/ui/panel.uss");
    JAGE_CHECK(u2.users.size() == 1 && u2.users[0].user == "assets/ui/panel.uss");
    JAGE_CHECK(s1.files_scanned >= 242 && s1.files_read >= 242 && s1.stamp_hits == 0);
    JAGE_CHECK(s2.files_scanned == s1.files_scanned && s2.files_read == 0 && s2.stamp_hits == s2.files_scanned);

    // Edit one file: only that one file is read from disk, and the new reference is found.
    g.write("source/Alpha.cs", "class Alpha { string path = \"assets/set/a.json\"; }\n");
    JAGE_CHECK(p::set_modified_time(g.at("source/Alpha.cs"), aged + 3'000'000'000LL));
    const ed::AssetUsers u3 = ed::asset_users(g.s, {"set/a.json"});
    const ed::TextSearchStats s3 = ed::last_text_search_stats(g.s);
    std::printf("    search3 (1 edit): read %llu stamp_hits %llu hash_hits %llu\n",
                static_cast<unsigned long long>(s3.files_read), static_cast<unsigned long long>(s3.stamp_hits), static_cast<unsigned long long>(s3.hash_hits));
    JAGE_CHECK(s3.files_read == 1 && s3.stamp_hits == s3.files_scanned - 1);
    JAGE_CHECK(std::any_of(u3.users.begin(), u3.users.end(), [](const ed::AssetUser& u) { return u.user == "source/Alpha.cs"; }));

    // Copy the exact bytes of source/Alpha.cs to a new path: hits the content-hash cache without re-parsing.
    // Alpha.cs is also re-verified once after its stamp change before settling again.
    g.write("source/Beta.cs", "class Alpha { string path = \"assets/set/a.json\"; }\n");
    JAGE_CHECK(p::set_modified_time(g.at("source/Beta.cs"), aged + 4'000'000'000LL));
    const ed::AssetUsers u4 = ed::asset_users(g.s, {"set/a.json"});
    const ed::TextSearchStats s4 = ed::last_text_search_stats(g.s);
    std::printf("    search4 (1 copy): read %llu stamp_hits %llu hash_hits %llu\n",
                static_cast<unsigned long long>(s4.files_read), static_cast<unsigned long long>(s4.stamp_hits), static_cast<unsigned long long>(s4.hash_hits));
    JAGE_CHECK(s4.files_read == 2 && s4.hash_hits == 2 && s4.stamp_hits == s4.files_scanned - 2);
    JAGE_CHECK(std::any_of(u4.users.begin(), u4.users.end(), [](const ed::AssetUser& u) { return u.user == "source/Beta.cs"; }));

    // Next search hits settled stamps for every file, including Alpha.cs and Beta.cs.
    const ed::AssetUsers u5 = ed::asset_users(g.s, {"set/a.json"});
    const ed::TextSearchStats s5 = ed::last_text_search_stats(g.s);
    JAGE_CHECK(u5.users.size() == u4.users.size() && s5.files_read == 0 && s5.stamp_hits == s5.files_scanned);

    // Externally swapping two settled files with identical size and identical mtime must invalidate the stamp cache via FileIdentity.
    g.write("assets/ui/swap_a.xml", "<UI><Style src=\"../set/a.json\"/></UI>");
    g.write("assets/ui/swap_b.xml", "<UI><Style src=\"../set/b.json\"/></UI>");
    JAGE_CHECK(p::set_modified_time(g.at("assets/ui/swap_a.xml"), aged) && p::set_modified_time(g.at("assets/ui/swap_b.xml"), aged));
    JAGE_CHECK(g.run("asset.scan").ok);
    const ed::AssetUsers sw1 = ed::asset_users(g.s, {"set/a.json"});
    const ed::AssetUsers sw2 = ed::asset_users(g.s, {"set/a.json"});
    JAGE_CHECK(ed::last_text_search_stats(g.s).files_read == 0);
    JAGE_CHECK(std::any_of(sw1.users.begin(), sw1.users.end(), [](const ed::AssetUser& u) { return u.user == "assets/ui/swap_a.xml"; }));
    JAGE_CHECK(std::none_of(sw2.users.begin(), sw2.users.end(), [](const ed::AssetUser& u) { return u.user == "assets/ui/swap_b.xml"; }));
    JAGE_CHECK(p::rename(g.at("assets/ui/swap_a.xml"), g.at("assets/ui/swap_tmp.xml")) &&
               p::rename(g.at("assets/ui/swap_b.xml"), g.at("assets/ui/swap_a.xml")) &&
               p::rename(g.at("assets/ui/swap_tmp.xml"), g.at("assets/ui/swap_b.xml")));
    JAGE_CHECK(p::set_modified_time(g.at("assets/ui/swap_a.xml"), aged) && p::set_modified_time(g.at("assets/ui/swap_b.xml"), aged));
    const ed::AssetUsers sw3 = ed::asset_users(g.s, {"set/a.json"});
    JAGE_CHECK(std::any_of(sw3.users.begin(), sw3.users.end(), [](const ed::AssetUser& u) { return u.user == "assets/ui/swap_b.xml"; }));
    JAGE_CHECK(std::none_of(sw3.users.begin(), sw3.users.end(), [](const ed::AssetUser& u) { return u.user == "assets/ui/swap_a.xml"; }));
}

// An open scene or disk file edited during a beside-the-frame search is counted, and status-bar cancel stops the search cleanly.
JAGE_TEST(asset_files, a_scene_or_file_edited_during_a_beside_frame_search_is_counted_and_cancel_stops_it) {
    const jage::jobs::ScopedStart pool;
    std::map<std::string, std::string> init{{"assets/set/a.json", "[1]"}, {"assets/set/b.json", "[2]"}, {"assets/to/x.json", "[0]"}, {"source/Early.cs", "class Early {}\n"}};
    for (int i = 0; i < 30; ++i) init["assets/pad/p" + std::to_string(i) + ".json"] = "{\"v\":" + std::to_string(i) + "}";
    Game g("af-concurrent", init);
    const ed::CommandResult made = g.run("entity.create", {{"name", j::Value("Holder")}});
    JAGE_CHECK(made.ok);
    const std::string eid = made.value.find("created")->as_string();
    JAGE_CHECK(g.run("scene.save").ok && !g.s.active()->dirty);
    g.s.frame_loop = g.s.watch_in_background = true;

    struct HookGuard { ed::Session& s; ~HookGuard() { ed::text_refs::set_text_search_mid_hook(s, {}); } } guard{g.s};
    const auto pump_until_mid = [&](std::atomic<bool>& reached, std::atomic<bool>& release, const std::function<void()>& while_paused) {
        const jage::test::HangDeadline wait(30);
        while (wait.open() && !reached.load(std::memory_order_acquire)) p::sleep_ns(1'000'000);
        JAGE_CHECK(reached.load(std::memory_order_acquire));
        while_paused();
        release.store(true, std::memory_order_release);
        while (wait.open() && !g.s.files_running().empty()) { g.s.poll_assets(); g.s.finish_ended_background(); p::sleep_ns(1'000'000); }
    };

    // 1. Open scene edited during asset.delete search: newly added reference is counted and delete is refused.
    {
        std::atomic<bool> reached{false}, release{false};
        ed::text_refs::set_text_search_mid_hook(g.s, [&](std::size_t, std::size_t) {
            reached.store(true, std::memory_order_release);
            while (!release.load(std::memory_order_acquire)) p::sleep_ns(1'000'000);
        });
        const ed::CommandResult start = g.run("asset.delete", {{"paths", list({"set/a.json"})}});
        JAGE_CHECK(start.ok && start.value.find("running") != nullptr);
        bool saw_work = false;
        pump_until_mid(reached, release, [&] {
            for (const ed::Session::RunningWork& w : g.s.running_work()) if (w.id.starts_with("work:") && w.cancellable && w.total > 0) saw_work = true;
            JAGE_CHECK(g.run("component.add", {{"id", j::Value(eid)}, {"type", j::Value("CsgCombine")}, {"value", j::Value(j::Object{{"bake_path", j::Value("set/a.json")}})}}).ok);
        });
        JAGE_CHECK(saw_work && g.has("assets/set/a.json"));
    }

    // 2. Open scene edited during asset.move search: rewritable ref follows, bare-word ref refuses.
    {
        JAGE_CHECK(g.run("component.add", {{"id", j::Value(eid)}, {"type", j::Value("CsgCombine")}, {"value", j::Value(j::Object{{"bake_path", j::Value("set")}})}}).ok);
        std::atomic<bool> reached{false}, release{false};
        ed::text_refs::set_text_search_mid_hook(g.s, [&](std::size_t, std::size_t) {
            reached.store(true, std::memory_order_release);
            while (!release.load(std::memory_order_acquire)) p::sleep_ns(1'000'000);
        });
        p::clear_dialog_answers();
        const ed::CommandResult start = g.move({"set"}, "to");
        JAGE_CHECK(start.ok && start.value.find("running") != nullptr);
        pump_until_mid(reached, release, [&] {});
        const std::string refused = p::last_dialog().text;
        JAGE_CHECK(g.has("assets/set/a.json") && !g.has("assets/to/set/a.json"));
        JAGE_CHECK(refused.find("scenes/main") != std::string::npos && refused.find("names set") != std::string::npos);
    }

    // 3. Disk file edited during asset.delete and asset.move: the verification pass retries and catches it.
    JAGE_CHECK(g.run("component.remove", {{"id", j::Value(eid)}, {"type", j::Value("CsgCombine")}}).ok);
    {
        std::atomic<bool> reached{false}, release{false};
        ed::text_refs::set_text_search_mid_hook(g.s, [&](std::size_t, std::size_t) {
            reached.store(true, std::memory_order_release);
            while (!release.load(std::memory_order_acquire)) p::sleep_ns(1'000'000);
        });
        const ed::CommandResult start = g.run("asset.delete", {{"paths", list({"set/a.json"})}});
        JAGE_CHECK(start.ok && start.value.find("running") != nullptr);
        pump_until_mid(reached, release, [&] {
            g.write("source/Early.cs", "class Early { string s = \"assets/set/a.json\"; }\n");
        });
        const ed::TextSearchStats st = ed::last_text_search_stats(g.s);
        std::printf("    disk edit during delete: retries=%llu still_present=%d\n", static_cast<unsigned long long>(st.retries), g.has("assets/set/a.json") ? 1 : 0);
        JAGE_CHECK(st.retries >= 1 && g.has("assets/set/a.json"));
    }
    {
        g.write("source/Early.cs", "class Early {}\n");
        std::atomic<bool> reached{false}, release{false};
        ed::text_refs::set_text_search_mid_hook(g.s, [&](std::size_t, std::size_t) {
            reached.store(true, std::memory_order_release);
            while (!release.load(std::memory_order_acquire)) p::sleep_ns(1'000'000);
        });
        const ed::CommandResult start = g.move({"set/b.json"}, "to");
        JAGE_CHECK(start.ok && start.value.find("running") != nullptr);
        pump_until_mid(reached, release, [&] {
            g.write("source/Early.cs", "class Early { string s = \"assets/set/b.json\"; }\n");
        });
        const ed::TextSearchStats st = ed::last_text_search_stats(g.s);
        std::printf("    disk edit during move: retries=%llu still_at_old=%d\n", static_cast<unsigned long long>(st.retries), g.has("assets/set/b.json") ? 1 : 0);
        JAGE_CHECK(st.retries >= 1 && g.has("assets/set/b.json") && !g.has("assets/to/b.json"));
    }

    // 4. Status-bar Cancel stops the search cleanly with nothing moved.
    {
        g.write("source/Early.cs", "class Early {}\n");
        std::atomic<bool> reached{false}, release{false};
        ed::text_refs::set_text_search_mid_hook(g.s, [&](std::size_t, std::size_t) {
            reached.store(true, std::memory_order_release);
            while (!release.load(std::memory_order_acquire)) p::sleep_ns(1'000'000);
        });
        const ed::CommandResult start = g.move({"set/b.json"}, "to");
        JAGE_CHECK(start.ok && start.value.find("running") != nullptr);
        std::string work_id;
        pump_until_mid(reached, release, [&] {
            for (const ed::Session::RunningWork& w : g.s.running_work()) if (w.id.starts_with("work:") && w.cancellable) { work_id = w.id; break; }
            std::string err;
            JAGE_CHECK(!work_id.empty() && g.s.cancel_work(work_id, err));
        });
        JAGE_CHECK(g.has("assets/set/b.json") && !g.has("assets/to/b.json"));
    }

    // 5. Database changes during a beside-frame search: asset_index keeps the settled index while files_running() is set, then move refuses.
    {
        std::atomic<bool> reached{false}, release{false};
        ed::text_refs::set_text_search_mid_hook(g.s, [&](std::size_t, std::size_t) {
            reached.store(true, std::memory_order_release);
            while (!release.load(std::memory_order_acquire)) p::sleep_ns(1'000'000);
        });
        const std::uint64_t before_rebuilds = ed::asset_index(g.s).rebuilds();
        p::clear_dialog_answers();
        const ed::CommandResult start = g.move({"set/b.json"}, "to");
        JAGE_CHECK(start.ok && start.value.find("running") != nullptr);
        pump_until_mid(reached, release, [&] {
            const auto hold = g.s.asset_lock();
            const std::vector<jage::assets::SourceMove> mv{{"to/x.json", "to/x_moved.json"}}; g.s.assets()->sources_moved(mv, false);
            JAGE_CHECK(!g.s.files_running().empty() && ed::asset_index(g.s).rebuilds() == before_rebuilds);
        });
        const std::string refused = p::last_dialog().text;
        JAGE_CHECK(g.has("assets/set/b.json") && !g.has("assets/to/b.json"));
        JAGE_CHECK(refused.find("the project's assets changed during the search") != std::string::npos);
        {
            const auto hold = g.s.asset_lock();
            const std::vector<jage::assets::SourceMove> mv{{"to/x_moved.json", "to/x.json"}}; g.s.assets()->sources_moved(mv, false);
        }
    }

    // 6. Open scene edited during asset.move search with a rewritable path: move completes and scene follows.
    {
        std::atomic<bool> reached{false}, release{false};
        ed::text_refs::set_text_search_mid_hook(g.s, [&](std::size_t, std::size_t) {
            reached.store(true, std::memory_order_release);
            while (!release.load(std::memory_order_acquire)) p::sleep_ns(1'000'000);
        });
        const ed::CommandResult start = g.move({"set/b.json"}, "to");
        JAGE_CHECK(start.ok && start.value.find("running") != nullptr);
        pump_until_mid(reached, release, [&] {
            JAGE_CHECK(g.run("component.add", {{"id", j::Value(eid)}, {"type", j::Value("CsgCombine")}, {"value", j::Value(j::Object{{"bake_path", j::Value("set/b.json")}})}}).ok);
        });
        const sc::Entity* ent = g.s.active()->doc->find(sc::LocalId::parse(eid));
        const auto comp = ent != nullptr ? ent->components.find("CsgCombine") : std::map<std::string, j::Value>::const_iterator{};
        const j::Value* mat = ent != nullptr && comp != ent->components.end() ? comp->second.find("bake_path") : nullptr;
        JAGE_CHECK(!g.has("assets/set/b.json") && g.has("assets/to/b.json") && mat != nullptr && mat->as_string() == "to/b.json");
    }
}

// Bug: a scene file the move had rewritten was read again on the window's thread, frames after its write: what another program had put there in between
// counted as the move's own, and the next save wrote over it without a word.
JAGE_TEST(asset_files, a_move_takes_no_other_programs_write_for_its_own) {
    Game g("af-own-writes", {{"assets/set/a.json", "[1]"}, {"assets/to/x.json", "[0]"}});
    const ed::CommandResult made = g.run("entity.create", {{"name", j::Value("Holder")}});
    JAGE_CHECK(made.ok);
    const std::string id = made.value.find("created")->as_string(), file = "scenes/main/objects/" + id + ".json";
    JAGE_CHECK(g.run("component.add", {{"id", j::Value(id)}, {"type", j::Value("CsgCombine")}, {"value", j::Value(j::Object{{"bake_path", j::Value("set/a.json")}})}}).ok && g.run("scene.save").ok);
    for (const bool other : {false, true}) {
        ed::set_file_fault([&](std::string_view at) { if (other && at == "state 0") g.write(file, g.text(file) + "\n"); return ed::FileFault::None; });
        const bool moved = other ? g.move({"to/a.json"}, "set").ok : g.move({"set/a.json"}, "to").ok;
        ed::set_file_fault({});
        JAGE_CHECK(moved && g.text(file).find(other ? "set/a.json" : "to/a.json") != std::string::npos);
        JAGE_CHECK(g.run("entity.rename", {{"id", j::Value(id)}, {"name", j::Value(other ? "Later" : "Mine")}}).ok);
        JAGE_CHECK(g.run("scene.save").ok == !other);
    }
}

// Bug: a scene that lies below assets/ was no scene to a move: its open document asked about the move's own write at the next save.
JAGE_TEST(asset_files, a_scene_below_the_assets_follows_a_move_as_any_other) {
    Game g("af-scene-below", {{"assets/set/a.json", "[1]"}, {"assets/to/x.json", "[0]"}});
    JAGE_CHECK(g.run("asset.folder.new", {{"name", j::Value("Levels")}}).ok && g.run("asset.scene.new", {{"folder", j::Value("assets/Levels")}, {"name", j::Value("First")}}).ok);
    JAGE_CHECK(g.run("scene.open", {{"name", j::Value("First")}}).ok && g.s.active()->name == "First");
    const ed::CommandResult made = g.run("entity.create", {{"name", j::Value("Holder")}});
    JAGE_CHECK(made.ok);
    const std::string id = made.value.find("created")->as_string(), file = "assets/Levels/First/objects/" + id + ".json";
    JAGE_CHECK(g.run("component.add", {{"id", j::Value(id)}, {"type", j::Value("CsgCombine")}, {"value", j::Value(j::Object{{"bake_path", j::Value("set/a.json")}})}}).ok && g.run("scene.save").ok);
    JAGE_CHECK(g.move({"set/a.json"}, "to").ok && g.text(file).find("to/a.json") != std::string::npos && !g.s.active()->dirty);
    JAGE_CHECK(g.run("entity.rename", {{"id", j::Value(id)}, {"name", j::Value("Mine")}}).ok && g.run("scene.save").ok && g.text(file).find("Mine") != std::string::npos);
}

// In a window the changed index is written on another thread: a reader hears of it once it is there, and the window goes on meanwhile.
JAGE_TEST(asset_files, a_window_writes_the_changed_index_beside_its_frames) {
    Game g("asset-index-beside", {{"assets/a.json", "{}"}});
    std::uint64_t seen = ~std::uint64_t{0};
    JAGE_CHECK(g.s.publish_assets(seen) && seen == g.s.assets_revision() && g.s.assets_written() == seen);
    g.s.frame_loop = g.s.open_world_in_background = true;
    struct Hold {
        std::thread::id window = std::this_thread::get_id();
        std::atomic<bool> held{false}, on_window{false}, go{false};
        static void at(void* u) {
            Hold& h = *static_cast<Hold*>(u);
            if (std::this_thread::get_id() == h.window) { h.on_window = true; return; }
            h.held = true;
            const jage::test::HangDeadline wait(60);
            while (!h.go && wait.open()) p::sleep_ns(1'000'000);
        }
    } hold;
    jage::assets::detail::set_save_index_pause(&Hold::at, &hold);
    g.s.touch("assets");
    const std::uint64_t before = seen;
    const bool at_once = g.s.publish_assets(seen);
    const jage::test::HangDeadline wait(60);
    while (!hold.held && !hold.on_window && wait.open()) p::sleep_ns(1'000'000);
    JAGE_CHECK(!at_once && hold.held && !hold.on_window && g.s.writing_assets());
    // held: the frames go on, a lookup answers, and no reader is told of an index that is not there
    g.s.tick(0.016f);
    JAGE_CHECK(!g.s.publish_assets(seen) && seen == before && !g.id("a.json").empty());
    hold.go = true;
    bool told = false;
    while (!(told = g.s.publish_assets(seen)) && wait.open()) { g.s.tick(0.016f); p::sleep_ns(1'000'000); }
    jage::assets::detail::set_save_index_pause(nullptr, nullptr);
    JAGE_CHECK(told && seen == g.s.assets_revision() && !g.s.publish_assets(seen));
    g.s.frame_loop = g.s.open_world_in_background = false;
}

// Files dropped on a window are read, compared and copied beside the frames, and the project's other files are not looked at.
JAGE_TEST(asset_files, an_import_in_a_window_plans_and_copies_beside_the_frames) {
    Game g("import-beside", {{"assets/a.json", "{\"a\":1}"}});
    const jage::test::TempDir outside("import-beside-outside");
    JAGE_CHECK(p::write_text(outside.child("b.json"), "{\"b\":1}") && p::write_text(outside.child("a.json"), "{\"a\":2}"));
    jage::jobs::start();
    g.s.frame_loop = g.s.watch_in_background = g.s.open_world_in_background = true;
    g.write("assets/ground.json", "{}");
    const auto answer = [&](const ed::CommandResult& r) {
        ed::CommandResult out;
        const jage::test::HangDeadline wait(60);
        bool answered = false;
        while (r.later && !(answered = r.later(g.s, out)) && wait.open()) { g.s.tick(1.0f / 60.0f); p::sleep_ns(1'000'000); }
        JAGE_CHECK(answered);
        return out;
    };
    ed::CommandResult r = g.run("asset.import", {{"files", list({outside.child("b.json")})}});
    JAGE_CHECK(r.ok && r.later && !g.has("assets/b.json"));
    r = answer(r);
    JAGE_CHECK(r.ok && r.value.find("imported") != nullptr && g.has("assets/b.json") && !g.id("b.json").empty() && g.id("ground.json").empty() && g.s.asset_selection == "b.json");
    r = answer(g.run("asset.import", {{"files", list({outside.child("a.json")})}}));
    JAGE_CHECK(!r.ok && r.value.find("clash") != nullptr && g.text("assets/a.json") == "{\"a\":1}");
    g.s.finish_background();
    g.s.frame_loop = g.s.watch_in_background = g.s.open_world_in_background = false;
    jage::jobs::stop();
}

// A rescan in a window reads, imports and writes on jobs: the command comes back before any of it, and its answer is filled between frames.
JAGE_TEST(asset_files, a_rescan_in_a_window_runs_beside_the_frames_and_answers_when_it_is_done) {
    Game g("rescan-beside", {{"assets/a.json", "{\"a\":1}"}});
    jage::jobs::start();
    g.s.frame_loop = g.s.open_world_in_background = true;
    g.write("assets/b.json", "{\"b\":1}");
    ed::CommandResult r = g.run("asset.scan");
    JAGE_CHECK(r.ok && r.later && r.value.find("scanning") != nullptr && g.id("b.json").empty());
    ed::CommandResult answer;
    const jage::test::HangDeadline wait(60);
    bool answered = false;
    while (!(answered = r.later != nullptr && r.later(g.s, answer)) && wait.open()) { g.s.tick(1.0f / 60.0f); g.s.poll_assets_in_background(); p::sleep_ns(1'000'000); }
    JAGE_CHECK(answered && answer.ok && answer.value.find("listed") != nullptr && answer.value.find("listed")->as_int() == 1 && !g.id("b.json").empty());
    JAGE_CHECK(g.text("assets.manifest.json").find("b.json") != std::string::npos);
    // a project closed while a scan reads answers it, and its job ends before the database goes
    r = g.run("asset.scan");
    JAGE_CHECK(r.ok && r.later);
    g.s.close_project();
    JAGE_CHECK(r.later != nullptr && r.later(g.s, answer) && !answer.ok);
    g.s.frame_loop = g.s.open_world_in_background = false;
    jage::jobs::stop();
}

// A pass left open where no watcher runs: a rescan goes on with it, then makes its own walk and answers.
JAGE_TEST(asset_files, a_rescan_goes_on_with_an_open_pass_that_no_watcher_ends) {
    Game g("rescan-open-pass", {{"assets/a.json", "{\"a\":1}"}});
    jage::jobs::start();
    g.s.frame_loop = g.s.open_world_in_background = true;
    for (int i = 0; i < 40; ++i) g.write("assets/new" + std::to_string(i) + ".json", "{\"i\":" + std::to_string(i) + "}");
    {
        const auto hold = g.s.asset_lock();
        (void)g.s.assets()->poll(g.s.assets()->walker()(), false, 0);
    }
    JAGE_CHECK(g.s.assets()->pass_open());
    const ed::CommandResult r = g.run("asset.scan");
    ed::CommandResult answer;
    const jage::test::HangDeadline wait(60);
    bool answered = false;
    while (!(answered = r.later != nullptr && r.later(g.s, answer)) && wait.open()) { g.s.tick(1.0f / 60.0f); p::sleep_ns(1'000'000); }
    JAGE_CHECK(answered && answer.ok && !g.id("new0.json").empty() && !g.id("new39.json").empty());
    g.s.frame_loop = g.s.open_world_in_background = false;
    jage::jobs::stop();
}

// A merge of two renames leaves two files with one id: one gets a new id, the chosen documents go with it, and one undo brings all of it back.
JAGE_TEST(asset_files, one_of_two_files_with_one_id_gets_a_new_id_and_the_chosen_documents_follow) {
    Game g("af-new-id", {{"assets/ui/a.json", "{\"a\":1}"}, {"assets/ui/b.json", "{\"b\":1}"}, {"assets/looks/one.json", "{}"}, {"assets/looks/two.json", "{}"}});
    const std::string shared = g.id("ui/a.json"), second = g.id("ui/b.json");
    JAGE_CHECK(shared.size() == 16 && second.size() == 16 && shared != second);
    g.write("assets/looks/one.json", "{\n  \"uses\": \"" + shared + "\"\n}\n");
    g.write("assets/looks/two.json", "{\n  \"" + shared + "\": [\"asset:" + shared + "\", 1]\n}\n");
    std::string error;
    const ed::CommandResult made = g.run("entity.create", {{"name", j::Value("Hud")}});
    JAGE_CHECK(made.ok && g.run("component.add", {{"id", *made.value.find("created")}, {"type", j::Value("MeshRenderer")}, {"value", j::Value(j::Object{{"material", j::Value(shared)}})}}).ok && g.s.save_scene(*g.s.active(), error));
    JAGE_CHECK(g.run("asset.scan").ok);
    JAGE_CHECK(!g.run("asset.new_id", {{"path", j::Value("ui/b.json")}}).ok);  // it shares its id with nobody
    std::string manifest = g.text("assets.manifest.json");
    const std::size_t at = manifest.find(second);
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    g.merge_manifest(manifest.replace(at, 16, shared));
    (void)g.s.run("asset.scan", j::Value(j::Object{}));
    JAGE_CHECK(g.id("ui/a.json") == shared && g.id("ui/b.json") == shared);
    const Tree before = g.tree();
    // who has one id, and who names it; neither call changes a file
    const ed::CommandResult listed = g.run("asset.new_id");
    JAGE_CHECK(listed.ok && listed.value.find("shared")->as_array().size() == 1);
    const ed::CommandResult looked = g.run("asset.new_id", {{"path", j::Value("ui/b.json")}, {"look", j::Value(true)}});
    std::vector<std::string> documents;
    if (looked.ok) for (const j::Value& d : looked.value.find("documents")->as_array()) {
        documents.push_back(d.find("document")->as_string());
        JAGE_CHECK(!d.find("moved")->as_bool() && d.find("uses")->as_array().size() == 1 && d.find("uses")->as_array()[0].as_string() == "ui/a.json");
    }
    JAGE_CHECK((documents == std::vector<std::string>{"assets/looks/one.json", "assets/looks/two.json", "scenes/main"}) && g.tree() == before);
    JAGE_CHECK(!g.run("asset.new_id", {{"path", j::Value("ui/b.json")}, {"documents", list({"assets/ui"})}}).ok && g.tree() == before);
    const ed::CommandResult given = g.run("asset.new_id", {{"path", j::Value("ui/b.json")}, {"documents", list({"assets/looks/two.json", "scenes/main"})}});
    JAGE_CHECK(given.ok);
    if (!given.ok) return;
    const std::string fresh = given.value.find("id")->as_string();
    JAGE_CHECK(fresh.size() == 16 && fresh != shared && g.id("ui/a.json") == shared && g.id("ui/b.json") == fresh);
    const auto material = [&] { return g.s.active()->doc->find_name("Hud")->components.at("MeshRenderer").find("material")->as_string(); };
    std::string scene;
    for (const auto& [path, text] : g.tree()) if (path.starts_with("scenes/main/")) scene += text;
    JAGE_CHECK(material() == fresh && !g.s.active()->dirty && scene.find(fresh) != std::string::npos && scene.find(shared) == std::string::npos);
    JAGE_CHECK(g.text("assets/looks/one.json").find(shared) != std::string::npos && g.text("assets/looks/two.json") == "{\n  \"" + fresh + "\": [\"asset:" + fresh + "\", 1]\n}\n");
    // new assets keep their ids again
    g.write("assets/ui/c.json", "{}");
    JAGE_CHECK(g.run("asset.scan").ok && g.text("assets.manifest.json").find("ui/c.json") != std::string::npos);
    JAGE_CHECK(p::remove_file(g.at("assets/ui/c.json")));
    // undone, both have the one id again and nothing else stays
    JAGE_CHECK(g.run("edit.undo").ok && material() == shared && !g.s.active()->dirty && g.id("ui/a.json") == shared && g.id("ui/b.json") == shared);
    Tree undone = g.tree();
    const auto without = [](Tree t) { t.erase("assets.manifest.json"); return t; };
    JAGE_CHECK(without(undone) == without(before) && undone.at("assets.manifest.json").find(fresh) == std::string::npos);
    JAGE_CHECK(g.run("edit.redo").ok && material() == fresh && g.id("ui/b.json") == fresh && g.id("ui/a.json") == shared);
}

// A picture's sprite has an id of its own: it goes with the file, and what named the sprite only this file has still finds it.
JAGE_TEST(asset_files, a_new_id_takes_the_sprite_along_and_its_undo_brings_every_byte_back) {
    const jage::jobs::ScopedStart pool;
    Game g("af-new-id-sprite");
    jage::assets::Image img;
    img.width = img.height = 4;
    img.pixels.assign(64, 255);
    JAGE_CHECK(p::create_directories(g.at("assets")) && p::write_file(g.at("assets/left.png"), jage::assets::encode_png(img)));
    img.pixels.assign(64, 128);
    JAGE_CHECK(p::write_file(g.at("assets/right.png"), jage::assets::encode_png(img)) && g.run("asset.scan").ok);
    const std::string shared = g.id("left.png"), second = g.id("right.png");
    for (const std::string& id : {shared, second}) JAGE_CHECK(g.s.assets()->set_entry_settings(jage::assets::AssetId::parse(id), j::Value(j::Object{{"sprite_mode", j::Value("single")}})));
    JAGE_CHECK(g.run("asset.scan").ok);
    const auto sprite = [](const std::string& id, const char* name) { return jage::assets::AssetId::sub(jage::assets::AssetId::parse(id), jage::assets::sprite_subasset_name(name)).str(); };
    std::string manifest = g.text("assets.manifest.json");
    for (const auto& [from, to] : {std::pair(second, shared), std::pair(sprite(second, "right"), sprite(shared, "right"))}) {
        const std::size_t at = manifest.find(from);
        JAGE_CHECK(at != std::string::npos);
        if (at == std::string::npos) return;
        manifest.replace(at, 16, to);
    }
    g.merge_manifest(manifest);
    g.write("assets/hud.json", "{\n  \"icon\": \"" + sprite(shared, "right") + "\"\n}\n");
    (void)g.s.run("asset.scan", j::Value(j::Object{}));
    const Tree before = g.tree();
    // the document names the sprite only the second file has: that is what it means, moved or not
    const ed::CommandResult looked = g.run("asset.new_id", {{"path", j::Value("right.png")}, {"look", j::Value(true)}});
    JAGE_CHECK(looked.ok && looked.value.find("documents")->as_array().size() == 1 && looked.value.find("documents")->as_array()[0].find("uses")->as_array()[0].as_string() == "right.png");
    const ed::CommandResult given = g.run("asset.new_id", {{"path", j::Value("right.png")}});
    JAGE_CHECK(given.ok);
    if (!given.ok) return;
    const std::string fresh = given.value.find("id")->as_string();
    const auto reached = [&](const std::string& id) { return g.s.assets()->resolve_id(jage::assets::AssetId::parse(id)).str(); };
    std::printf("    %s reaches %s\n", sprite(shared, "right").c_str(), reached(sprite(shared, "right")).c_str());
    JAGE_CHECK(g.id("right.png") == fresh && g.s.assets()->find_subasset_owner(jage::assets::AssetId::parse(sprite(fresh, "right"))) != nullptr && reached(sprite(shared, "right")) == sprite(fresh, "right"));
    JAGE_CHECK(g.id("left.png") == shared && g.s.assets()->find_subasset_owner(jage::assets::AssetId::parse(sprite(shared, "left"))) != nullptr);
    JAGE_CHECK(g.run("edit.undo").ok && g.id("right.png") == shared && g.tree() == before);
}

namespace {
// A desktop whose chooser is the test's and is closed at once: what it was asked.
struct Chooser {
    static inline std::string endings;
    static inline bool several = false;
    static inline int asked = 0;
    bool batch = p::batch_mode();
    p::backend::FileDialogHooks before = p::backend::file_dialog_hooks();
    Chooser() {
        asked = 0;
        p::backend::set_file_dialog_hooks({[](p::FileDialogKind, const p::FileDialogDesc& desc, std::vector<std::string>&) {
                                               ++asked;
                                               several = desc.multiple;
                                               endings.clear();
                                               for (const p::FileFilter& f : desc.filters) endings += "," + std::string(f.extensions) + ",";
                                               return p::FileDialogState::Cancelled;
                                           },
                                           [](std::vector<std::string>&) { return p::FileDialogState::Cancelled; }, []() noexcept {}});
        p::set_batch_mode(false);
        p::set_native_dialogs(true);
    }
    ~Chooser() {
        p::backend::set_file_dialog_hooks(before);
        p::set_native_dialogs(jage::test::windows_allowed());
        p::set_batch_mode(batch);
    }
    Chooser(const Chooser&) = delete;
    Chooser& operator=(const Chooser&) = delete;
};
void click(jage::ui::Element& root, std::string_view id) {
    jage::ui::Element* e = root.find(id);
    JAGE_CHECK(e != nullptr && e->on_click);
    if (e != nullptr && e->on_click) e->on_click(*e);
}
}

// Bug: only a model had a button and a menu entry, a picture or a sound could be dragged in or copied alone
JAGE_TEST(asset_files, the_project_window_imports_every_kind_by_a_button_and_a_menu_entry) {
    const jage::test::TempDir outside("af-pick-outside");
    const auto put = [&](const char* name, const char* text) { return p::write_text(outside.child(name), text); };
    JAGE_CHECK(put("Board.obj", "mtllib Board.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl m\nf 1 2 3\n") && put("Board.mtl", "newmtl m\nmap_Kd face.png\n") && put("face.png", "the face") && put("hum.ogg", "a sound"));
    Game g("af-pick", {{"assets/props/keep.txt", "kept"}});
    ed::AssetView view = ed::asset_view(g.s);
    view.folder = "props";
    ed::store_asset_view(g.s, view);
    std::unique_ptr<ed::Panel> panel = ed::make_panel("assets");
    const auto from_the_bar = [&] {
        for (const char* id : {"assets-create", "assets-import-files"}) {
            jage::ui::Document doc;
            panel->build(g.s, doc.root());
            click(doc.root(), id);
        }
    };
    const Tree before = g.tree();
    {
        const Chooser desktop;
        from_the_bar();  // Cancel
    }
    JAGE_CHECK(Chooser::asked == 1 && Chooser::several && g.tree() == before);
    for (const char* ending : {",fbx,", ",glb,", ",obj,", ",png,", ",jpg,", ",wav,", ",ogg,", ",mp3,"}) JAGE_CHECK(Chooser::endings.find(ending) != std::string::npos);
    p::queue_dialog_answer(p::DialogAnswer{true, {outside.child("face.png"), outside.child("hum.ogg"), outside.child("Board.mtl"), outside.child("Board.obj")}, p::MessageResult::Ok});
    from_the_bar();
    JAGE_CHECK(g.text("assets/props/hum.ogg") == "a sound" && g.text("assets/props/Board/face.png") == "the face" && g.has("assets/props/Board/Board.obj"));
    JAGE_CHECK(!g.has("assets/props/face.png") && !g.has("assets/props/Board.mtl"));
    // a taken name asks as a dragged file does
    g.write("assets/props/hum.ogg", "another sound");
    p::queue_dialog_answer(p::DialogAnswer{true, {outside.child("hum.ogg")}, p::MessageResult::Ok});
    p::queue_dialog_answer(p::DialogAnswer{true, {}, p::MessageResult::Cancel});
    ed::import_files_dialog(g.s);  // the menu entry of Tools and the palette
    JAGE_CHECK(p::dialog_answers_pending() == 0 && p::last_dialog().kind == "message" && g.text("assets/props/hum.ogg") == "another sound");
    const ed::CommandAsk* ask = ed::command_ask("asset.import");
    JAGE_CHECK(ask != nullptr && ask->kind == ed::AskKind::Files);
}
