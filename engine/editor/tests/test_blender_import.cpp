// The Asset Browser's model import through the file picker and its Open in Blender through blender.open (manual 10, "Blender bridge").
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <utility>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "held_flush.hpp"
#include "jage/assets/assets.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/blender.hpp"
#include "jage/editor/entity_menu.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

struct EnvVar {
    EnvVar(std::string name, const std::string& value) : name_(std::move(name)) { had_ = p::get_env(name_, before_); JAGE_CHECK(p::set_env(name_, value)); }
    ~EnvVar() { if (had_) (void)p::set_env(name_, before_); else (void)p::unset_env(name_); }
    EnvVar(const EnvVar&) = delete;
    EnvVar& operator=(const EnvVar&) = delete;
    std::string name_, before_;
    bool had_ = false;
};

std::string fixture(const char* name) { return p::join(p::join(JAGE_REPO_ROOT, "engine/assets/tests/fixtures/model"), name); }

void click(jage::ui::Element& root, std::string_view id) {
    jage::ui::Element* e = root.find(id);
    JAGE_CHECK(e != nullptr && e->on_click);
    if (e != nullptr && e->on_click) e->on_click(*e);
}

// a standard install's executable below an entry of an install root
std::string install_layout(const std::string& root, const std::string& entry) {
#if defined(__APPLE__)
    const std::string exe = p::join(p::join(root, entry + ".app"), "Contents/MacOS/Blender");
#elif defined(_WIN32)
    const std::string exe = p::join(p::join(root, entry), "blender.exe");
#else
    const std::string exe = p::join(p::join(root, entry), "blender");
#endif
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(exe))) && p::write_text(exe, "stand-in"));
    return exe;
}

}  // namespace

// Blender is found where its installer puts it although the PATH of a GUI launch does not name it; the newest version wins
JAGE_TEST(commands, blender_is_found_in_its_standard_install_when_the_path_does_not_name_it) {
    const jage::test::TempDir dir("blender-installs");
    const std::string roots_dir = p::join(dir.path(), "Applications"), empty = p::join(dir.path(), "empty-bin");
    JAGE_CHECK(p::create_directories(roots_dir) && p::create_directories(empty));
    const EnvVar path("PATH", empty), env("JAGE_BLENDER", "");
    const std::vector<std::string> roots = {p::join(dir.path(), "missing"), roots_dir};
    JAGE_CHECK(ed::find_blender("", roots).empty());
    (void)install_layout(roots_dir, "Blender 4.9");
    const std::string newest = install_layout(roots_dir, "Blender 4.10");
    JAGE_CHECK(ed::find_blender("", roots) == newest);
    const std::string standard = install_layout(roots_dir, "Blender");
    JAGE_CHECK(ed::find_blender("", roots) == standard);
    JAGE_CHECK(ed::find_blender(p::join(dir.path(), "nowhere/blender"), roots).empty());
    const std::vector<std::string> system = ed::blender_install_roots();
#if defined(__APPLE__)
    JAGE_CHECK(!system.empty() && system.front() == "/Applications");
#elif defined(_WIN32)
    JAGE_CHECK(!system.empty() && system.back() == "C:/Program Files/Blender Foundation");
#else
    JAGE_CHECK(!system.empty() && system.front() == "/opt");
#endif
}

// Import Model in the Asset Browser copies the picked FBX with its texture into assets/models and places it; Open in Blender
// then starts a detached Blender with the JAGE Bridge, so the click returns before Blender does
JAGE_TEST(panels, the_asset_browser_imports_a_picked_model_and_opens_it_in_a_detached_blender) {
    const jage::test::TempDir dir("asset-browser-blender");
    const std::string root = p::join(dir.path(), "project"), calls = p::join(dir.path(), "blender-calls.txt");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "demo", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr || s.assets() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    std::unique_ptr<ed::Panel> panel = ed::make_panel("assets");
    std::unique_ptr<jage::ui::Document> doc;
    const auto rebuild = [&]() -> jage::ui::Element& {
        doc = std::make_unique<jage::ui::Document>();
        panel->build(s, doc->root());
        panel->dirty = false;
        return doc->root();
    };
    const std::size_t before = s.active()->doc->entity_count();
    p::clear_dialog_answers();
    p::queue_dialog_answer(p::DialogAnswer{true, {fixture("scene.fbx")}, p::MessageResult::Ok});
    click(rebuild(), "assets-create");  // the + menu
    click(rebuild(), "assets-import-model");
    JAGE_CHECK(p::dialog_answers_pending() == 0 && p::last_dialog().kind == "open");
    JAGE_CHECK(p::exists(p::join(root, "assets/models/scene/scene.fbx")) && p::exists(p::join(root, "assets/models/scene/scene.fbm/crate_albedo.png")));
    JAGE_CHECK(s.active()->doc->entity_count() == before + 7 && s.asset_selection == "models/scene/scene.fbx");
    // a cancelled picker imports nothing; the command itself never opens a picker
    const std::size_t imported = s.active()->doc->entity_count();
    p::queue_dialog_answer(p::DialogAnswer{false, {}, p::MessageResult::Cancel});
    click(rebuild(), "assets-create");
    click(rebuild(), "assets-import-model");
    JAGE_CHECK(p::dialog_answers_pending() == 0 && s.active()->doc->entity_count() == imported);
    p::queue_dialog_answer(p::DialogAnswer{true, {fixture("scene.fbx")}, p::MessageResult::Ok});
    JAGE_CHECK(!s.run("model.import").ok && p::dialog_answers_pending() == 1);
    p::clear_dialog_answers();
    // Open in Blender on the selected model: the stand-in writes its arguments a second after it started
    {
        const EnvVar blender("JAGE_BLENDER", JAGE_STANDIN_BLENDER), log("JAGE_STANDIN_BLENDER_CALLS", calls);
        click(rebuild(), "assets-open-blender");
        JAGE_CHECK(!p::exists(calls));  // the click did not wait for Blender
        std::string text;
        const jage::test::HangDeadline wait(60);
        while (wait.open() && text.find("open_exchange") == std::string::npos) { p::sleep_ns(100'000'000); (void)p::read_text(calls, text); }
        JAGE_CHECK(text.find("--python-expr") != std::string::npos && text.find("jage_bridge") != std::string::npos && text.find("open_exchange") != std::string::npos);
        const auto rec = s.assets()->find_path("models/scene/scene.fbx");
        JAGE_CHECK(rec != nullptr && p::exists(p::join(root, ".jage/blender/" + (rec != nullptr ? rec->id.str() : std::string()) + "/model.glb")));
    }
    // the CLI twins: model.import of a glTF with its buffer and texture, and blender.open without a Blender names where it looked
    p::ProcessResult res;
    const std::string gltf = "file=" + fixture("scene.gltf");
    const std::string_view import[] = {"edit", "model.import", "--project", root, "--scene", "main", gltf, "place=false"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, import, res) && res.stdout_text.find("\"path\": \"models/scene/scene.gltf\"") != std::string::npos);
    JAGE_CHECK(p::exists(p::join(root, "assets/models/scene/scene.bin")));
    const std::string empty = p::join(dir.path(), "empty-bin");
    JAGE_CHECK(p::create_directories(empty));
    const EnvVar path("PATH", empty), env("JAGE_BLENDER", "");
    if (!ed::find_blender("", ed::blender_install_roots()).empty()) { std::printf("    a Blender is installed here: the missing-Blender refusal is not checked\n"); return; }
    const std::string_view open[] = {"edit", "blender.open", "--project", root, "path=models/scene/scene.fbx"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, open, res, 1));
    const std::string said = res.stdout_text + res.stderr_text;
    JAGE_CHECK(said.find("no Blender found in JAGE_BLENDER, the PATH") != std::string::npos && said.find(ed::blender_install_roots().front()) != std::string::npos);
}

// An OBJ dropped into the Project window (asset.import) brings the material library it names and the textures that library names
JAGE_TEST(commands, an_obj_dropped_into_the_project_window_brings_its_material_library_and_textures) {
    const jage::test::TempDir dir("obj-import");
    const std::string root = p::join(dir.path(), "project"), source = p::join(dir.path(), "pack");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "demo", error) && p::create_directories(source));
    for (const char* f : {"crate.obj", "crate.mtl", "crate_albedo.png"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(fixture(f), bytes) && p::write_file(p::join(source, f), bytes));
    }
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    const ed::CommandResult r = s.run("asset.import", j::Value(j::Object{{"files", j::Value(j::Array{j::Value(p::join(source, "crate.obj"))})}}));
    JAGE_CHECK(r.ok && s.asset_selection == "crate/crate.obj");
    for (const char* f : {"crate.obj", "crate.mtl", "crate_albedo.png"}) JAGE_CHECK(p::exists(p::join(root, std::string("assets/crate/") + f)));
    s.assets()->scan();
    const auto rec = s.assets()->find_path("crate/crate.obj");
    JAGE_CHECK(rec != nullptr && rec->imported && rec->kind == jage::assets::Kind::Model && rec->subassets.size() == 4);
}

// model.import reads only the model's own folder tree: an absolute or '..' texture reference is named and never copied
JAGE_TEST(commands, model_import_copies_nothing_from_outside_the_models_folder) {
    const jage::test::TempDir dir("model-import-refs");
    const std::string root = p::join(dir.path(), "project"), outside = p::join(dir.path(), "secret.png"), source = p::join(dir.path(), "pack");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "demo", error) && p::create_directories(source));
    std::vector<std::uint8_t> png;
    JAGE_CHECK(p::read_file(fixture("crate_albedo.png"), png) && p::write_file(outside, png));
    // a glTF whose image climbs out through '..' and an ASCII FBX whose only texture path is absolute
    std::string gltf, fbx;
    JAGE_CHECK(p::read_text(fixture("scene.gltf"), gltf) && p::read_text(fixture("scene_ascii.fbx"), fbx));
    const std::size_t uri = gltf.find("\"uri\":\"crate_albedo.png\"");
    JAGE_CHECK(uri != std::string::npos);
    if (uri != std::string::npos) gltf.replace(uri, 24, "\"uri\":\"../secret.png\"");
    for (std::size_t at = 0; (at = fbx.find("RelativeFilename: \"scene.fbm/crate_albedo.png\"", at)) != std::string::npos;) fbx.replace(at, 46, "RelativeFilename: \"" + outside + "\"");
    for (const char* key : {"FileName: \"", "Filename: \""})
        for (std::size_t at = 0; (at = fbx.find(key, at)) != std::string::npos; at += 10) {
            const std::size_t end = fbx.find('"', at + std::string_view(key).size());
            if (fbx.compare(at + std::string_view(key).size(), 1, "/") == 0) fbx.replace(at + std::string_view(key).size(), end - at - std::string_view(key).size(), outside);
        }
    std::vector<std::uint8_t> bin;
    JAGE_CHECK(p::read_file(fixture("scene.bin"), bin) && p::write_file(p::join(source, "scene.bin"), bin));
    JAGE_CHECK(p::write_text(p::join(source, "climb.gltf"), gltf) && p::write_text(p::join(source, "rooted.fbx"), fbx));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    for (const char* model : {"climb.gltf", "rooted.fbx"}) {
        const ed::CommandResult r = s.run("model.import", j::Value(j::Object{{"file", j::Value(p::join(source, model))}, {"place", j::Value(false)}}));
        const j::Value* refused = r.value.find("refused");
        JAGE_CHECK(r.ok && refused != nullptr && refused->as_array().size() == 1);
        if (refused != nullptr && !refused->as_array().empty()) std::printf("    %s refused %s\n", model, refused->as_array()[0].as_string().c_str());
    }
    bool leaked = false;
    const auto walk = [&](const auto& self, const std::string& d) -> void {
        std::vector<p::FileInfo> entries;
        if (!p::list_directory(d, entries)) return;
        for (const p::FileInfo& e : entries) { if (e.directory) self(self, p::join(d, e.name)); else leaked = leaked || e.name == "secret.png"; }
    };
    walk(walk, p::join(root, "assets"));
    JAGE_CHECK(!leaked && p::exists(p::join(root, "assets/models/climb/scene.bin")));
}

// An import never writes over other content: the Asset Browser asks (replace, copy, keep), the command and its twins refuse unless overwrite or rename says so
JAGE_TEST(commands, model_import_asks_before_it_replaces_an_edited_texture) {
    const jage::test::TempDir dir("model-import-clash");
    const std::string root = p::join(dir.path(), "project"), pack = p::join(dir.path(), "Bäume Wald");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "demo", error) && p::create_directories(pack));
    std::vector<std::uint8_t> bytes;
    for (const auto& [from, to] : {std::pair<const char*, const char*>{"scene.fbx", "Eiche 2.fbx"}, {"crate_albedo.png", "crate_albedo.png"}}) JAGE_CHECK(p::read_file(fixture(from), bytes) && p::write_file(p::join(pack, to), bytes));
    const std::string model = p::join(pack, "Eiche 2.fbx");
    const std::string painted = p::join(root, "assets/models/Eiche 2/scene.fbm/crate_albedo.png");
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    const auto import = [&](std::initializer_list<std::pair<const char*, j::Value>> extra) {
        j::Object o{{"file", j::Value(model)}, {"place", j::Value(false)}};
        for (const auto& [k, v] : extra) o.emplace_back(k, v);
        return s.run("model.import", j::Value(std::move(o)));
    };
    JAGE_CHECK(import({}).ok && p::exists(painted) && p::exists(p::join(root, "assets/models/Eiche 2/Eiche 2.fbx")));
    JAGE_CHECK(p::write_text(painted, "the artist's painted texture"));
    // the same model again: the command refuses and names the file without asking anything
    p::clear_dialog_answers();
    p::queue_dialog_answer(p::DialogAnswer{true, {}, p::MessageResult::Yes});
    const ed::CommandResult refused = import({});
    const j::Value* clash = refused.value.find("clash");
    JAGE_CHECK(!refused.ok && refused.error.find("Eiche 2/scene.fbm/crate_albedo.png") != std::string::npos && refused.error.find("overwrite=true") != std::string::npos);
    JAGE_CHECK(clash != nullptr && clash->as_array().size() == 1 && p::dialog_answers_pending() == 1);
    p::clear_dialog_answers();
    // the Asset Browser asks: kept on Cancel, copied on No, replaced on Yes
    std::unique_ptr<ed::Panel> panel = ed::make_panel("assets");
    const auto import_in_browser = [&](p::MessageResult answer) {
        p::queue_dialog_answer(p::DialogAnswer{true, {model}, p::MessageResult::Ok});
        p::queue_dialog_answer(p::DialogAnswer{true, {}, answer});
        for (const char* id : {"assets-create", "assets-import-model"}) {
            jage::ui::Document doc;
            panel->build(s, doc.root());
            click(doc.root(), id);
        }
        JAGE_CHECK(p::dialog_answers_pending() == 0 && p::last_dialog().kind == "message");
    };
    std::string text;
    import_in_browser(p::MessageResult::Cancel);
    JAGE_CHECK(p::read_text(painted, text) && text == "the artist's painted texture" && !p::exists(p::join(root, "assets/models/Eiche 2 2")));
    import_in_browser(p::MessageResult::No);
    JAGE_CHECK(s.asset_selection == "models/Eiche 2 2/Eiche 2.fbx" && p::read_text(painted, text) && text == "the artist's painted texture");
    JAGE_CHECK(import({{"rename", j::Value(true)}}).value.find("path")->as_string() == "models/Eiche 2 2/Eiche 2.fbx");  // the copy of the same content
    import_in_browser(p::MessageResult::Yes);
    JAGE_CHECK(p::read_text(painted, text) && text != "the artist's painted texture" && s.asset_selection == "models/Eiche 2/Eiche 2.fbx");
    JAGE_CHECK(import({{"overwrite", j::Value(true)}}).ok);
    // the CLI twin refuses the clash by name
    JAGE_CHECK(p::write_text(painted, "painted again"));
    p::ProcessResult res;
    const std::string file = "file=" + model;
    const std::string_view cli[] = {"edit", "model.import", "--project", root, file, "place=false"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli, res, 1) && (res.stdout_text + res.stderr_text).find("rename=true") != std::string::npos);
    JAGE_CHECK(p::read_text(painted, text) && text == "painted again");
}

namespace {
// A project with a scene, open as a window has it; `ground.json` is on the disk and in no database, so a scan of everything would list it.
struct Window {
    jage::test::TempDir dir;
    std::string root;
    ed::Session s;
    explicit Window(const char* tag) : dir(tag), root(p::join(dir.path(), "project")) {
        std::string error;
        s.autosave_enabled = false;
        JAGE_CHECK(jage::scene::Project::create(root, "demo", error) && s.open_project(root, error) && s.open_scene("main", error) != nullptr && s.run("asset.scan").ok);
        JAGE_CHECK(p::write_text(p::join(root, "assets/ground.json"), "{}"));
        jage::jobs::start();
        s.frame_loop = s.watch_in_background = s.open_world_in_background = true;
    }
    ~Window() {
        s.close_project();
        s.finish_background();
        s.frame_loop = s.watch_in_background = s.open_world_in_background = false;
        jage::jobs::stop();
    }
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;
    ed::CommandResult import(const char* file, j::Object args = {}) {
        args.emplace_back("file", j::Value(fixture(file)));
        return s.run("model.import", j::Value(std::move(args)));
    }
    // frames until `over`; `meanwhile` runs before each
    bool frames(const std::function<bool()>& over, const std::function<void()>& meanwhile = {}) {
        const jage::test::HangDeadline wait(120);
        while (!over()) {
            if (!wait.open()) return false;
            if (meanwhile) meanwhile();
            s.tick(1.0f / 60.0f);
            p::sleep_ns(1'000'000);
        }
        return true;
    }
    // client: its answers are polled as its commands run, as the channel does
    ed::CommandResult answer(const ed::CommandResult& r, const std::function<void()>& meanwhile = {}, bool client = false) {
        ed::CommandResult out;
        const auto poll = [&] {
            std::optional<ed::Session::Unattended> nobody;
            if (client) nobody.emplace(s);
            return r.later(s, out);
        };
        JAGE_CHECK(r.later != nullptr && frames(poll, meanwhile));
        if (!out.ok) std::printf("    %s\n", out.error.substr(0, 300).c_str());
        return out;
    }
    [[nodiscard]] bool has(const char* path) const { return p::exists(p::join(root, path)); }
    [[nodiscard]] bool listed(const char* path) { return s.assets()->find_path(path) != nullptr; }
    [[nodiscard]] std::size_t entities() { return s.active()->doc->roots().size(); }
};
}  // namespace

// An import in a window comes back before it has read the file, takes in only its own files and is one step to undo
JAGE_TEST(commands, model_import_in_a_window_runs_beside_the_frames_and_looks_at_its_own_files) {
    Window w("model-import-window");
    const std::size_t before = w.entities();
    for (const bool client : {false, true}) {  // a client's call is answered at the end of the same work
        ed::CommandResult r;
        {
            std::optional<ed::Session::Unattended> nobody;
            if (client) nobody.emplace(w.s);
            r = w.import("scene.fbx");
        }
        JAGE_CHECK(r.ok && r.later && w.entities() == before && !w.listed("models/scene/scene.fbx"));
        const ed::CommandResult made = w.answer(r, {}, client);
        JAGE_CHECK(made.ok && made.value.find("placed") != nullptr && made.value.find("path")->as_string() == "models/scene/scene.fbx" && w.s.asset_selection == "models/scene/scene.fbx");
        JAGE_CHECK(w.entities() == before + 1 && w.listed("models/scene/scene.fbx") && w.s.assets()->find_path("models/scene/scene.fbx")->imported);
        JAGE_CHECK(!w.listed("ground.json"));
        JAGE_CHECK(w.s.active()->undo->undo_count() == 1);  // copies and placement
        JAGE_CHECK(w.s.undo().ok && w.frames([&] { return w.s.files_running().empty(); }));
        JAGE_CHECK(w.entities() == before && !w.has("assets/models/scene/scene.fbx") && !w.listed("models/scene/scene.fbx"));
    }
}

// The end of a file step and the way back flush nothing on the window's thread, in a scene and in a world, whose joined step lies in two parts
JAGE_TEST(commands, an_import_and_its_undo_flush_nothing_on_the_windows_thread) {
    struct Flushes {
        std::thread::id caller = std::this_thread::get_id();
        std::atomic<std::size_t> all{0}, by_caller{0};
        Flushes() {
            p::detail::set_flush_pause([](void* user, std::string_view path) {
                if (path.find("recovery") == std::string_view::npos || path.find("kept") == std::string_view::npos) return;
                Flushes& me = *static_cast<Flushes*>(user);
                ++(std::this_thread::get_id() == me.caller ? me.by_caller : me.all);
            }, this);
        }
        ~Flushes() { p::detail::set_flush_pause(nullptr, nullptr); }
    };
    for (const bool world : {false, true}) {
        Window w(world ? "import-flush-world" : "import-flush");
        if (world) (void)w.s.begin_world_editing("main");
        const std::size_t before = w.entities();
        Flushes flushes;
        JAGE_CHECK(w.answer(w.import("scene.fbx")).ok && w.entities() == before + 1 && flushes.all != 0 && flushes.by_caller == 0);
        for (const bool redo : {false, true, false}) {
            const std::size_t at = flushes.all;
            const jage::scene::Result r = redo ? w.s.redo() : w.s.undo();
            JAGE_CHECK(r.ok && r.running && w.frames([&] { return w.s.files_running().empty(); }));
            JAGE_CHECK(w.entities() == before + (redo ? 1 : 0) && w.has("assets/models/scene/scene.fbx") == redo && w.listed("models/scene/scene.fbx") == redo);
            JAGE_CHECK(flushes.all > at && flushes.by_caller == 0);
        }
    }
}

// Bug: an undo that came while the import its redo had queued still ran left the file listed, for the pass over named files looks once
JAGE_TEST(commands, an_undo_beside_the_import_of_its_redo_takes_the_file_from_the_list) {
    using jage::editor::test::HeldImport;
    Window w("import-undo-beside");
    constexpr const char* kModel = "models/scene/scene.fbx";
    const std::size_t before = w.entities();
    const auto turned = [&](bool redo) {
        const jage::scene::Result r = redo ? w.s.redo() : w.s.undo();
        return r.ok && w.frames([&] { return w.s.files_running().empty(); }) && w.entities() == before + (redo ? 1 : 0) && w.has("assets/models/scene/scene.fbx") == redo && w.listed(kModel) == redo;
    };
    JAGE_CHECK(w.answer(w.import("scene.fbx")).ok && turned(false));
    const HeldImport held;
    JAGE_CHECK(turned(true) && w.frames([] { return HeldImport::there.load(); }) && w.s.assets()->find_path(kModel)->in_flight);
    JAGE_CHECK(turned(false));
    // the file comes back beside the import of the one that went: it gets its own
    JAGE_CHECK(turned(true));
    HeldImport::go = true;
    JAGE_CHECK(w.frames([&] { (void)w.s.assets()->poll_on(jage::assets::Database::kNoEnd); return w.s.assets()->in_flight() == 0; }));
    const auto back = w.s.assets()->find_path(kModel);
    JAGE_CHECK(back != nullptr && back->imported && !back->in_flight && back->error.empty());
}

// Bug: a step asked on its job whether a person waits for it, so a client served meanwhile left the window's list without what the step brought
JAGE_TEST(commands, a_file_step_brings_its_list_whoever_is_served_while_its_files_change) {
    using jage::editor::test::HeldSave;
    Window w("step-brings-list");
    JAGE_CHECK(p::create_directories(p::join(w.root, "assets/to")) && p::write_text(p::join(w.root, "assets/a.json"), "{}"));
    w.s.assets()->scan();
    (void)ed::asset_index(w.s);
    const auto brings = [&](const char* command, j::Object args, const char* path) {
        const HeldSave held("beside 0");
        const ed::CommandResult r = w.s.run(command, j::Value(std::move(args)));
        if (!r.ok || !r.later || !w.frames([] { return HeldSave::there.load(); })) return false;
        {
            const ed::Session::Unattended client(w.s);
            HeldSave::go = true;
            w.s.finish_background();
        }
        const bool shown = ed::asset_index_shown(w.s).item(path) != ed::AssetIndex::kNone;
        return w.answer(r).ok && w.listed(path) && shown;
    };
    JAGE_CHECK(brings("asset.duplicate", {{"path", j::Value("a.json")}}, "a 2.json"));
    JAGE_CHECK(brings("asset.move", {{"path", j::Value("a.json")}, {"to", j::Value("to")}}, "to/a.json"));
}

// Bug: a step beside the frame said that it runs and never what it did, so New Folder read the name of a folder nobody had told it yet
JAGE_TEST(commands, new_folder_in_the_project_window_is_named_once_its_step_has_ended) {
    Window w("new-folder-window");
    const std::unique_ptr<ed::Panel> panel = ed::make_panel("assets");
    for (const char* id : {"assets-create", "assets-new-folder"}) {
        jage::ui::Document doc;
        panel->build(w.s, doc.root());
        click(doc.root(), id);
    }
    std::string named;
    const bool shown = w.frames([&] {
        jage::ui::Document doc;
        doc.set_size(1200, 900);
        panel->build(w.s, doc.root());
        (void)doc.update();
        const jage::ui::Element* const field = doc.root().find("assets-rename");
        if (field != nullptr) named = field->text();
        return field != nullptr;
    });
    JAGE_CHECK(shown && named == "New Folder" && w.has("assets/New Folder"));
}

// Bug: a command that waited for the files of an undo said that it runs, and Create Child read the id of an object nobody had made yet
JAGE_TEST(commands, create_child_is_named_once_the_undo_of_a_file_step_lets_it_be_made) {
    using jage::editor::test::HeldSave;
    Window w("create-child-waits");
    JAGE_CHECK(w.s.run("entity.create", j::Value(j::Object{{"name", j::Value("Parent")}})).ok);
    jage::scene::LocalId made;
    ed::EntityMenu menu;
    menu.id = w.s.primary();
    w.s.assets()->scan();
    JAGE_CHECK(w.answer(w.s.run("asset.duplicate", j::Value(j::Object{{"path", j::Value("ground.json")}}))).ok);
    menu.created = [&](jage::scene::LocalId id, bool child) { if (child) made = id; };
    const std::vector<jage::ui::MenuItem> items = ed::entity_menu_items(w.s, menu);
    const auto create = std::ranges::find(items, "create", [](const jage::ui::MenuItem& m) { return m.name; });
    JAGE_CHECK(menu.id.valid() && create != items.end());
    if (create == items.end()) return;
    {
        const HeldSave held("journal");
        JAGE_CHECK(w.s.undo().ok && w.frames([] { return HeldSave::there.load(); }));
        create->run();
        JAGE_CHECK(!made.valid());
    }
    JAGE_CHECK(w.frames([&] { return made.valid(); }) && w.s.active()->doc->find(made) != nullptr);
}

// What came between stays: an edit keeps its own step, and a model goes into no scene but the one it was imported for
JAGE_TEST(commands, model_import_in_a_window_leaves_what_the_person_did_meanwhile) {
    Window w("model-import-meanwhile");
    const std::size_t before = w.entities();
    bool edited = false;
    const ed::CommandResult made = w.answer(w.import("scene.gltf"), [&] {
        if (edited || !w.s.files_running().empty() || !w.has("assets/models/scene/scene.gltf")) return;
        edited = w.s.run("entity.create", j::Value(j::Object{{"name", j::Value("Between")}})).ok;
    });
    JAGE_CHECK(edited && made.ok && w.entities() == before + 2);
    JAGE_CHECK(w.s.undo().ok && w.entities() == before + 1 && w.has("assets/models/scene/scene.gltf"));
    std::string error;
    JAGE_CHECK(w.s.create_scene("other", false, error) != nullptr);
    w.s.set_active("main");
    const ed::CommandResult elsewhere = w.answer(w.import("scene.fbx"), [&] { w.s.set_active("other"); });
    JAGE_CHECK(elsewhere.ok && elsewhere.value.find("placed") == nullptr && elsewhere.value.find("not_placed") != nullptr && w.listed("models/scene/scene.fbx"));
    // a project closed meanwhile answers the import
    const ed::CommandResult open = w.import("scene.glb");
    JAGE_CHECK(open.ok && open.later);
    w.s.close_project();
    ed::CommandResult closed;
    JAGE_CHECK(open.later != nullptr && open.later(w.s, closed) && !closed.ok);
}

// New import settings read their source on a job, and a client hears the answer once it is imported under them
JAGE_TEST(commands, new_import_settings_in_a_window_import_beside_the_frames) {
    Window w("settings-window");
    JAGE_CHECK(w.answer(w.import("scene.fbx", {{"place", j::Value(false)}})).ok);
    const auto before = w.s.assets()->find_path("models/scene/scene.fbx");
    const ed::CommandResult set = w.s.run("asset.settings.set", j::Value(j::Object{{"path", j::Value("models/scene/scene.fbx")}, {"field", j::Value("scale_factor")}, {"value", j::Value(2.0)}}));
    JAGE_CHECK(set.ok && set.later && w.s.assets()->find_path("models/scene/scene.fbx")->intermediate_dir == before->intermediate_dir);
    JAGE_CHECK(w.answer(set).ok);
    const auto after = w.s.assets()->find_path("models/scene/scene.fbx");
    JAGE_CHECK(after->imported && after->id == before->id && after->intermediate_dir != before->intermediate_dir && !w.listed("ground.json"));
}

// The Asset Browser's question comes between two frames, once the files are compared
JAGE_TEST(commands, model_import_in_a_window_asks_when_the_files_are_compared) {
    Window w("model-import-ask");
    const std::string painted = p::join(w.root, "assets/models/scene/crate_albedo.png");
    JAGE_CHECK(w.answer(w.import("scene.gltf", {{"place", j::Value(false)}})).ok && p::write_text(painted, "painted"));
    p::clear_dialog_answers();
    p::queue_dialog_answer(p::DialogAnswer{true, {fixture("scene.gltf")}, p::MessageResult::Ok});
    p::queue_dialog_answer(p::DialogAnswer{true, {}, p::MessageResult::No});
    ed::import_model_dialog(w.s);
    JAGE_CHECK(p::dialog_answers_pending() == 1);
    JAGE_CHECK(w.frames([&] { return w.listed("models/scene 2/scene.gltf"); }));
    std::string text;
    JAGE_CHECK(p::dialog_answers_pending() == 0 && p::read_text(painted, text) && text == "painted");
}
